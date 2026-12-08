# Decision note: .agents/notes/implemented/architecture/2026-12-08-region-aware-dual-hub-auto-download.md
from __future__ import annotations

from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, replace
import fnmatch
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from typing import Callable, Mapping, Sequence
import urllib.error
import urllib.parse
import urllib.request

BASALT_MAGIC = b"BASALTMF"
BASALT_VERSION = 2
HEADER_BYTES = 64 << 10
HEADER_STRUCT = struct.Struct("<8sIIQ40s")
ENTRY_STRUCT = struct.Struct("<64sQQ32s16s")
MAX_SECTIONS = (HEADER_BYTES - HEADER_STRUCT.size) // ENTRY_STRUCT.size

DEFAULT_GGUF_REPO = "dealignai/Qwen4-35B-A3B-UNCENSORED-GGUF"
DEFAULT_GGUF_FILE = "Qwen4-35B-A3B-Q4_K_M.gguf"
DEFAULT_MMPROJ_FILE = "mmproj-Qwen4-35B-A3B-BF16.gguf"
DEFAULT_DFLASH2_REPO = "RadixArk/Qwen4-35B-A3B-Dflash2"
DEFAULT_MODEL_NAME = "Qwen4-35B-A3B"

MODELSCOPE_DEFAULT_GGUF_REPO = "zonqio/Qwen4-35B-A3B-Uncen-GGUF"
MODELSCOPE_DEFAULT_GGUF_FILE = "Qwen4-35B-A3B-Q4_K_M.gguf"
MODELSCOPE_DEFAULT_MMPROJ_FILE = "mmproj-Qwen4-35B-A3B-f16.gguf"
MODELSCOPE_DEFAULT_DFLASH2_REPO = "RadixArk/Qwen4-35B-A3B-Dflash2"

DEFAULT_HF_ENDPOINT = "https://huggingface.co"
DEFAULT_MODELSCOPE_ENDPOINT = "https://modelscope.cn"
USER_AGENT = "qwen4-basalt/0.2"

MAINLAND_CHINA_TIMEZONES = frozenset(
    {
        "Asia/Shanghai",
        "Asia/Chongqing",
        "Asia/Harbin",
        "Asia/Urumqi",
        "PRC",
    }
)


@dataclass(frozen=True)
class HubSourceDefaults:
    gguf_repo: str
    gguf_filename: str
    mmproj_filename: str
    dflash2_repo: str


HUB_SOURCE_DEFAULTS: dict[str, HubSourceDefaults] = {
    "huggingface": HubSourceDefaults(
        gguf_repo=DEFAULT_GGUF_REPO,
        gguf_filename=DEFAULT_GGUF_FILE,
        mmproj_filename=DEFAULT_MMPROJ_FILE,
        dflash2_repo=DEFAULT_DFLASH2_REPO,
    ),
    "modelscope": HubSourceDefaults(
        gguf_repo=MODELSCOPE_DEFAULT_GGUF_REPO,
        gguf_filename=MODELSCOPE_DEFAULT_GGUF_FILE,
        mmproj_filename=MODELSCOPE_DEFAULT_MMPROJ_FILE,
        dflash2_repo=MODELSCOPE_DEFAULT_DFLASH2_REPO,
    ),
}

HttpFetcher = Callable[[urllib.request.Request, float], bytes]
StreamOpener = Callable[[urllib.request.Request, float], object]


class PackValidationError(ValueError):
    """Raised when a .basalt model pack is missing, truncated, or malformed."""


@dataclass(frozen=True)
class SectionRecord:
    name: str
    offset: int
    size: int
    sha256_hex: str


@dataclass(frozen=True)
class PackInspection:
    path: Path
    version: int
    file_bytes: int
    architecture: str
    model_name: str
    sections: tuple[SectionRecord, ...]
    has_vision: bool
    has_dflash2: bool
    has_mtp: bool

    @property
    def section_names(self) -> tuple[str, ...]:
        return tuple(section.name for section in self.sections)


@dataclass(frozen=True)
class RegionProbeResult:
    hub: str
    reason: str
    country: str | None = None
    hf_latency_ms: float | None = None
    ms_latency_ms: float | None = None


@dataclass(frozen=True)
class ModelScopeFileEntry:
    path: str
    size: int
    sha256_hex: str


def normalize_download_source(raw: str | None) -> str:
    value = (raw or "auto").strip().lower()
    if value in {"", "auto"}:
        return "auto"
    if value in {"huggingface", "hf"}:
        return "huggingface"
    if value in {"modelscope", "ms"}:
        return "modelscope"
    raise ValueError(
        f"Invalid BASALT_DOWNLOAD_SOURCE={raw!r}; expected one of: auto, huggingface, modelscope"
    )


def _default_http_fetcher(req: urllib.request.Request, timeout: float) -> bytes:
    with urllib.request.urlopen(req, timeout=timeout) as response:
        return response.read(65536)


def _default_stream_opener(req: urllib.request.Request, timeout: float) -> object:
    return urllib.request.urlopen(req, timeout=timeout)


def _has_mainland_china_locale_hint(env: Mapping[str, str]) -> bool:
    tz = env.get("TZ", "").strip()
    if tz in MAINLAND_CHINA_TIMEZONES:
        return True
    for key in ("LC_ALL", "LC_CTYPE", "LANG"):
        locale_val = env.get(key, "").strip().lower()
        if locale_val.startswith("zh_cn"):
            return True
    return False


def _probe_country_code(fetcher: HttpFetcher, timeout: float) -> str | None:
    cf_req = urllib.request.Request(
        "https://www.cloudflare.com/cdn-cgi/trace",
        headers={"User-Agent": USER_AGENT},
    )
    try:
        trace_text = fetcher(cf_req, timeout).decode("utf-8", errors="replace")
        for line in trace_text.splitlines():
            if line.startswith("loc="):
                code = line.partition("=")[2].strip().upper()
                if len(code) == 2 and code.isalpha():
                    return code
    except Exception:
        pass

    country_req = urllib.request.Request(
        "https://api.country.is/",
        headers={"User-Agent": USER_AGENT, "Accept": "application/json"},
    )
    try:
        payload = json.loads(fetcher(country_req, timeout).decode("utf-8", errors="replace"))
        code = str(payload.get("country") or "").strip().upper()
        if len(code) == 2 and code.isalpha():
            return code
    except Exception:
        pass
    return None


def _probe_latency_ms(url: str, fetcher: HttpFetcher, timeout: float) -> float | None:
    req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
    t0 = time.perf_counter()
    try:
        fetcher(req, timeout)
    except Exception:
        return None
    return (time.perf_counter() - t0) * 1000.0


def resolve_download_hub(
    download_source: str = "auto",
    *,
    env: Mapping[str, str] | None = None,
    http_fetcher: HttpFetcher | None = None,
    probe_timeout: float = 2.5,
) -> RegionProbeResult:
    normalized = normalize_download_source(download_source)
    if normalized != "auto":
        return RegionProbeResult(hub=normalized, reason=f"explicit ({normalized})")

    source_env = os.environ if env is None else env
    fetcher = _default_http_fetcher if http_fetcher is None else http_fetcher

    hf_endpoint = (source_env.get("HF_ENDPOINT") or DEFAULT_HF_ENDPOINT).strip().rstrip("/")
    ms_endpoint = (source_env.get("MODELSCOPE_ENDPOINT") or DEFAULT_MODELSCOPE_ENDPOINT).strip().rstrip("/")
    hf_probe_url = f"{hf_endpoint}/api/models/{DEFAULT_DFLASH2_REPO}"
    ms_probe_url = f"{ms_endpoint}/api/v1/models/{MODELSCOPE_DEFAULT_DFLASH2_REPO}"

    with ThreadPoolExecutor(max_workers=3) as pool:
        country_future = pool.submit(_probe_country_code, fetcher, probe_timeout)
        hf_future = pool.submit(_probe_latency_ms, hf_probe_url, fetcher, probe_timeout)
        ms_future = pool.submit(_probe_latency_ms, ms_probe_url, fetcher, probe_timeout)
        country = country_future.result()
        hf_ms = hf_future.result()
        ms_ms = ms_future.result()

    cn_locale = _has_mainland_china_locale_hint(source_env)

    if country == "CN" and ms_ms is not None:
        return RegionProbeResult("modelscope", "GeoIP country=CN", country, hf_ms, ms_ms)
    if hf_ms is None and ms_ms is not None:
        return RegionProbeResult(
            "modelscope",
            "Hugging Face unreachable, ModelScope reachable",
            country,
            hf_ms,
            ms_ms,
        )
    if ms_ms is None and hf_ms is not None:
        return RegionProbeResult(
            "huggingface",
            "ModelScope unreachable, Hugging Face reachable",
            country,
            hf_ms,
            ms_ms,
        )
    if country is not None and country != "CN" and hf_ms is not None:
        return RegionProbeResult("huggingface", f"GeoIP country={country}", country, hf_ms, ms_ms)
    if hf_ms is not None and ms_ms is not None:
        if cn_locale:
            return RegionProbeResult(
                "modelscope",
                "CN locale/timezone hint with ModelScope reachable",
                country,
                hf_ms,
                ms_ms,
            )
        if ms_ms + 50.0 < hf_ms * 0.5:
            return RegionProbeResult(
                "modelscope",
                f"ModelScope lower latency ({ms_ms:.0f}ms vs {hf_ms:.0f}ms)",
                country,
                hf_ms,
                ms_ms,
            )
        return RegionProbeResult(
            "huggingface",
            f"Hugging Face reachable ({hf_ms:.0f}ms)",
            country,
            hf_ms,
            ms_ms,
        )

    if country == "CN" or cn_locale:
        return RegionProbeResult("modelscope", "offline fallback (CN region/locale)", country, hf_ms, ms_ms)
    return RegionProbeResult("huggingface", "offline fallback (default)", country, hf_ms, ms_ms)


def inspect_basalt_pack(path: Path, verify_meta_hash: bool = True) -> PackInspection:
    if not path.is_file():
        raise PackValidationError(f"Missing .basalt model file: {path}")

    actual_size = path.stat().st_size
    if actual_size < HEADER_BYTES:
        raise PackValidationError(
            f"Truncated .basalt header in {path}: {actual_size} bytes < {HEADER_BYTES} bytes"
        )

    with path.open("rb") as handle:
        header_buf = handle.read(HEADER_BYTES)
        magic, version, section_count, recorded_bytes, _ = HEADER_STRUCT.unpack_from(header_buf, 0)
        if magic != BASALT_MAGIC:
            raise PackValidationError(f"{path} is not a BASALTMF model pack (bad magic {magic!r})")
        if version != BASALT_VERSION:
            raise PackValidationError(
                f"{path} has BASALTMF version {version}; Basalt-Ada requires version {BASALT_VERSION}"
            )
        if section_count > MAX_SECTIONS:
            raise PackValidationError(
                f"{path} declares {section_count} sections, exceeding limit {MAX_SECTIONS}"
            )
        if actual_size < recorded_bytes:
            raise PackValidationError(
                f"{path} is truncated: on-disk size {actual_size} < header size {recorded_bytes}"
            )

        records: list[SectionRecord] = []
        meta_entry: tuple[int, int, bytes] | None = None
        for idx in range(section_count):
            raw_name, offset, size, digest, _ = ENTRY_STRUCT.unpack_from(
                header_buf,
                HEADER_STRUCT.size + idx * ENTRY_STRUCT.size,
            )
            name = raw_name.rstrip(b"\0").decode("utf-8", errors="strict")
            if offset + size > recorded_bytes:
                raise PackValidationError(
                    f"{path} section {name!r} exceeds file bounds ({offset + size} > {recorded_bytes})"
                )
            records.append(
                SectionRecord(
                    name=name,
                    offset=offset,
                    size=size,
                    sha256_hex=digest.hex(),
                )
            )
            if name == "meta":
                meta_entry = (offset, size, digest)

        if meta_entry is None:
            raise PackValidationError(f"{path} is missing required 'meta' section")

        meta_offset, meta_size, meta_digest = meta_entry
        handle.seek(meta_offset)
        meta_bytes = handle.read(meta_size)

    if verify_meta_hash and hashlib.sha256(meta_bytes).digest() != meta_digest:
        raise PackValidationError(f"{path} 'meta' section failed SHA-256 integrity check")

    try:
        meta_obj = json.loads(meta_bytes.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise PackValidationError(f"{path} 'meta' section is not valid UTF-8 JSON: {exc}") from exc

    gguf_kv = meta_obj.get("gguf_kv") or {}
    architecture = str(gguf_kv.get("general.architecture") or meta_obj.get("architecture") or "unknown")
    model_name = str(meta_obj.get("name") or gguf_kv.get("general.name") or path.stem)

    names = {record.name for record in records}
    has_vision = any(name.startswith("vision") for name in names)
    has_dflash2 = any("dflash" in name for name in names) or bool(meta_obj.get("dflash2"))
    has_mtp = any(name.startswith("mtp") for name in names)

    return PackInspection(
        path=path,
        version=version,
        file_bytes=recorded_bytes,
        architecture=architecture,
        model_name=model_name,
        sections=tuple(records),
        has_vision=has_vision,
        has_dflash2=has_dflash2,
        has_mtp=has_mtp,
    )


@dataclass(frozen=True)
class PackBuildRequest:
    output_path: Path
    basalt_root: Path = Path("/opt/basalt")
    download_source: str = "auto"
    gguf_repo: str | None = None
    gguf_filename: str | None = None
    mmproj_filename: str | None = None
    dflash2_repo: str | None = None
    model_name: str = DEFAULT_MODEL_NAME
    staging_dir: Path | None = None
    keep_sources: bool = False
    compat_bf16: bool = True
    hf_token: str | None = None
    ms_token: str | None = None

    def has_custom_artifacts(self) -> bool:
        return any(
            bool((field or "").strip())
            for field in (self.gguf_repo, self.gguf_filename, self.mmproj_filename, self.dflash2_repo)
        )

    def resolve_for_hub(self, hub: str) -> HubSourceDefaults:
        defaults = HUB_SOURCE_DEFAULTS[hub]
        return HubSourceDefaults(
            gguf_repo=(self.gguf_repo or "").strip() or defaults.gguf_repo,
            gguf_filename=(self.gguf_filename or "").strip() or defaults.gguf_filename,
            mmproj_filename=(self.mmproj_filename or "").strip() or defaults.mmproj_filename,
            dflash2_repo=(self.dflash2_repo or "").strip() or defaults.dflash2_repo,
        )


def download_pack_from_url(url: str, output_path: Path) -> PackInspection:
    output_path.parent.mkdir(parents=True, exist_ok=True)
    part_path = output_path.with_suffix(output_path.suffix + ".part")
    with urllib.request.urlopen(url) as response, part_path.open("wb") as target:
        shutil.copyfileobj(response, target, length=16 << 20)
    inspect_basalt_pack(part_path)
    part_path.replace(output_path)
    return inspect_basalt_pack(output_path)


def _fetch_modelscope_manifest(
    repo_id: str,
    *,
    endpoint: str = DEFAULT_MODELSCOPE_ENDPOINT,
    revision: str = "master",
    token: str | None = None,
    stream_opener: StreamOpener | None = None,
) -> dict[str, ModelScopeFileEntry]:
    opener = _default_stream_opener if stream_opener is None else stream_opener
    base = endpoint.rstrip("/")
    encoded_rev = urllib.parse.quote(revision, safe="")
    url = f"{base}/api/v1/models/{repo_id}/repo/files?Revision={encoded_rev}&Recursive=true"
    headers = {"User-Agent": USER_AGENT, "Accept": "application/json"}
    if token:
        headers["Authorization"] = f"Bearer {token}"

    req = urllib.request.Request(url, headers=headers)
    with opener(req, 30.0) as response:
        payload = json.loads(response.read().decode("utf-8"))

    raw_files = ((payload.get("Data") or {}).get("Files")) or []
    manifest: dict[str, ModelScopeFileEntry] = {}
    for item in raw_files:
        if item.get("Type") == "tree":
            continue
        rel_path = str(item.get("Path") or item.get("Name") or "").strip("/")
        if not rel_path:
            continue
        manifest[rel_path] = ModelScopeFileEntry(
            path=rel_path,
            size=int(item.get("Size") or 0),
            sha256_hex=str(item.get("Sha256") or "").strip().lower(),
        )
    if not manifest:
        raise RuntimeError(f"ModelScope repository {repo_id!r} returned an empty file manifest")
    return manifest


def _hash_file_sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        while True:
            chunk = handle.read(16 << 20)
            if not chunk:
                break
            digest.update(chunk)
    return digest.hexdigest()


def download_modelscope_file(
    repo_id: str,
    filename: str,
    local_dir: Path,
    *,
    endpoint: str = DEFAULT_MODELSCOPE_ENDPOINT,
    revision: str = "master",
    token: str | None = None,
    manifest: Mapping[str, ModelScopeFileEntry] | None = None,
    stream_opener: StreamOpener | None = None,
) -> Path:
    opener = _default_stream_opener if stream_opener is None else stream_opener
    files = (
        _fetch_modelscope_manifest(
            repo_id,
            endpoint=endpoint,
            revision=revision,
            token=token,
            stream_opener=opener,
        )
        if manifest is None
        else manifest
    )
    normalized_name = filename.strip("/")
    entry = files.get(normalized_name)
    if entry is None:
        raise FileNotFoundError(
            f"File {normalized_name!r} not found in ModelScope repo {repo_id!r} "
            f"(available: {', '.join(sorted(files)[:12])})"
        )

    target_path = local_dir / normalized_name
    target_path.parent.mkdir(parents=True, exist_ok=True)
    digest_marker = target_path.with_name(target_path.name + ".sha256")

    if target_path.is_file() and (entry.size == 0 or target_path.stat().st_size == entry.size):
        if not entry.sha256_hex:
            return target_path
        if digest_marker.is_file() and digest_marker.read_text(encoding="utf-8").strip() == entry.sha256_hex:
            return target_path
        if _hash_file_sha256(target_path) == entry.sha256_hex:
            digest_marker.write_text(entry.sha256_hex + "\n", encoding="utf-8")
            return target_path

    part_path = target_path.with_name(target_path.name + ".part")
    existing_bytes = part_path.stat().st_size if part_path.is_file() else 0
    if entry.size and existing_bytes > entry.size:
        part_path.unlink()
        existing_bytes = 0

    base = endpoint.rstrip("/")
    quoted_file = "/".join(urllib.parse.quote(seg, safe="") for seg in normalized_name.split("/"))
    quoted_rev = urllib.parse.quote(revision, safe="")
    download_url = f"{base}/models/{repo_id}/resolve/{quoted_rev}/{quoted_file}"

    headers = {"User-Agent": USER_AGENT}
    if token:
        headers["Authorization"] = f"Bearer {token}"
    if existing_bytes > 0:
        headers["Range"] = f"bytes={existing_bytes}-"

    req = urllib.request.Request(download_url, headers=headers)
    with opener(req, 120.0) as response:
        status = getattr(response, "status", 200)
        resuming = existing_bytes > 0 and status == 206
        digest = hashlib.sha256()
        written = 0

        if resuming:
            with part_path.open("rb") as prev:
                while True:
                    block = prev.read(16 << 20)
                    if not block:
                        break
                    digest.update(block)
            written = existing_bytes
            mode = "ab"
        else:
            mode = "wb"

        next_report = max(2 << 30, entry.size // 10) if entry.size else (2 << 30)
        with part_path.open(mode) as out_handle:
            while True:
                chunk = response.read(16 << 20)
                if not chunk:
                    break
                out_handle.write(chunk)
                digest.update(chunk)
                written += len(chunk)
                if entry.size >= (256 << 20) and written >= next_report:
                    pct = (written * 100.0 / entry.size) if entry.size else 0.0
                    print(
                        f"[qwen4-ctl] ModelScope {normalized_name}: "
                        f"{written / (1024**3):.2f} / {entry.size / (1024**3):.2f} GiB ({pct:.1f}%)",
                        flush=True,
                    )
                    next_report += max(2 << 30, entry.size // 10)

    if entry.size and written != entry.size:
        raise PackValidationError(
            f"Incomplete ModelScope download for {repo_id}/{normalized_name}: "
            f"got {written} bytes, expected {entry.size} bytes"
        )
    actual_sha = digest.hexdigest()
    if entry.sha256_hex and actual_sha != entry.sha256_hex:
        part_path.unlink(missing_ok=True)
        raise PackValidationError(
            f"ModelScope SHA-256 mismatch for {repo_id}/{normalized_name}: "
            f"got {actual_sha}, expected {entry.sha256_hex}"
        )

    part_path.replace(target_path)
    if entry.sha256_hex:
        digest_marker.write_text(entry.sha256_hex + "\n", encoding="utf-8")
    return target_path


def snapshot_modelscope_repo(
    repo_id: str,
    local_dir: Path,
    *,
    allow_patterns: Sequence[str] = ("*",),
    endpoint: str = DEFAULT_MODELSCOPE_ENDPOINT,
    revision: str = "master",
    token: str | None = None,
    stream_opener: StreamOpener | None = None,
) -> Path:
    opener = _default_stream_opener if stream_opener is None else stream_opener
    manifest = _fetch_modelscope_manifest(
        repo_id,
        endpoint=endpoint,
        revision=revision,
        token=token,
        stream_opener=opener,
    )
    selected = [
        rel_path
        for rel_path in sorted(manifest)
        if any(
            fnmatch.fnmatch(rel_path, pattern) or fnmatch.fnmatch(Path(rel_path).name, pattern)
            for pattern in allow_patterns
        )
    ]
    if not selected:
        raise FileNotFoundError(
            f"No files matched {list(allow_patterns)!r} in ModelScope repository {repo_id!r}"
        )
    local_dir.mkdir(parents=True, exist_ok=True)
    for rel_path in selected:
        download_modelscope_file(
            repo_id,
            rel_path,
            local_dir,
            endpoint=endpoint,
            revision=revision,
            token=token,
            manifest=manifest,
            stream_opener=opener,
        )
    return local_dir


def _download_sources_from_hub(
    hub: str,
    artifacts: HubSourceDefaults,
    staging_root: Path,
    *,
    request: PackBuildRequest,
    env: Mapping[str, str],
    stream_opener: StreamOpener | None = None,
) -> tuple[Path, Path, Path]:
    dflash2_patterns = ["config.json", "*.safetensors", "LICENSE", "README.md"]
    if hub == "modelscope":
        ms_endpoint = (env.get("MODELSCOPE_ENDPOINT") or DEFAULT_MODELSCOPE_ENDPOINT).strip()
        gguf_dir = staging_root / "gguf"
        manifest = _fetch_modelscope_manifest(
            artifacts.gguf_repo,
            endpoint=ms_endpoint,
            token=request.ms_token,
            stream_opener=stream_opener,
        )
        gguf_path = download_modelscope_file(
            artifacts.gguf_repo,
            artifacts.gguf_filename,
            gguf_dir,
            endpoint=ms_endpoint,
            token=request.ms_token,
            manifest=manifest,
            stream_opener=stream_opener,
        )
        mmproj_path = download_modelscope_file(
            artifacts.gguf_repo,
            artifacts.mmproj_filename,
            gguf_dir,
            endpoint=ms_endpoint,
            token=request.ms_token,
            manifest=manifest,
            stream_opener=stream_opener,
        )
        dflash2_dir = snapshot_modelscope_repo(
            artifacts.dflash2_repo,
            staging_root / "dflash2",
            allow_patterns=dflash2_patterns,
            endpoint=ms_endpoint,
            token=request.ms_token,
            stream_opener=stream_opener,
        )
        return gguf_path, mmproj_path, dflash2_dir

    try:
        from huggingface_hub import hf_hub_download, snapshot_download
    except ImportError as exc:
        raise RuntimeError(
            "huggingface_hub is required to download and build .basalt model packs from Hugging Face; "
            "install qwen4-basalt[download]"
        ) from exc

    os.environ.setdefault("HF_XET_HIGH_PERFORMANCE", "1")
    gguf_path = Path(
        hf_hub_download(
            repo_id=artifacts.gguf_repo,
            filename=artifacts.gguf_filename,
            local_dir=str(staging_root / "gguf"),
            token=request.hf_token,
        )
    )
    mmproj_path = Path(
        hf_hub_download(
            repo_id=artifacts.gguf_repo,
            filename=artifacts.mmproj_filename,
            local_dir=str(staging_root / "gguf"),
            token=request.hf_token,
        )
    )
    dflash2_dir = Path(
        snapshot_download(
            repo_id=artifacts.dflash2_repo,
            local_dir=str(staging_root / "dflash2"),
            allow_patterns=dflash2_patterns,
            token=request.hf_token,
        )
    )
    return gguf_path, mmproj_path, dflash2_dir


def build_pack(
    request: PackBuildRequest,
    *,
    env: Mapping[str, str] | None = None,
    http_fetcher: HttpFetcher | None = None,
    stream_opener: StreamOpener | None = None,
) -> PackInspection:
    source_env = os.environ if env is None else env
    probe = resolve_download_hub(
        request.download_source,
        env=source_env,
        http_fetcher=http_fetcher,
    )

    output_path = request.output_path.resolve()
    output_path.parent.mkdir(parents=True, exist_ok=True)
    staging_root = (
        request.staging_dir.resolve()
        if request.staging_dir is not None
        else output_path.parent / ".staging"
    )
    staging_root.mkdir(parents=True, exist_ok=True)

    selected_hub = probe.hub
    artifacts = request.resolve_for_hub(selected_hub)
    print(
        f"[qwen4-ctl] download source={selected_hub} ({probe.reason}): "
        f"{artifacts.gguf_repo} ({artifacts.gguf_filename} + {artifacts.mmproj_filename}) "
        f"+ {artifacts.dflash2_repo}",
        flush=True,
    )

    try:
        gguf_path, mmproj_path, dflash2_dir = _download_sources_from_hub(
            selected_hub,
            artifacts,
            staging_root,
            request=request,
            env=source_env,
            stream_opener=stream_opener,
        )
    except Exception as primary_exc:
        normalized_mode = normalize_download_source(request.download_source)
        alternate_hub = "huggingface" if selected_hub == "modelscope" else "modelscope"
        can_fallback = (
            normalized_mode == "auto"
            and not request.has_custom_artifacts()
            and (
                (alternate_hub == "huggingface" and probe.hf_latency_ms is not None)
                or (alternate_hub == "modelscope" and probe.ms_latency_ms is not None)
            )
        )
        if not can_fallback:
            raise
        alt_artifacts = request.resolve_for_hub(alternate_hub)
        print(
            f"[qwen4-ctl] primary download from {selected_hub} failed ({primary_exc}); "
            f"falling back to {alternate_hub} ({alt_artifacts.gguf_repo})",
            flush=True,
        )
        gguf_path, mmproj_path, dflash2_dir = _download_sources_from_hub(
            alternate_hub,
            alt_artifacts,
            staging_root,
            request=request,
            env=source_env,
            stream_opener=stream_opener,
        )

    venv_python = request.basalt_root / ".venv" / "bin" / "python"
    python_bin = venv_python if venv_python.is_file() else Path(sys.executable or "python3")
    convert_script = request.basalt_root / "tools" / "convert" / "convert.py"
    if not convert_script.is_file():
        raise FileNotFoundError(f"Basalt converter not found at {convert_script}")

    temp_pack = output_path.with_suffix(".building.basalt")
    convert_cmd = [
        str(python_bin),
        str(convert_script),
        "--gguf",
        str(gguf_path),
        "--mmproj",
        str(mmproj_path),
        "--name",
        request.model_name,
        "--out",
        str(temp_pack),
        "--force",
    ]
    if request.compat_bf16:
        convert_cmd.append("--compat-bf16")

    subprocess.run(convert_cmd, check=True)

    with tempfile.TemporaryDirectory(dir=str(staging_root), prefix="dflash2-undo-") as undo_root:
        undo_dir = Path(undo_root) / "state"
        attach_cmd = [
            str(python_bin),
            str(convert_script),
            "--into",
            str(temp_pack),
            "--dflash2",
            str(dflash2_dir),
            "--undo-dir",
            str(undo_dir),
        ]
        subprocess.run(attach_cmd, check=True)

    inspect_basalt_pack(temp_pack)
    temp_pack.replace(output_path)

    if not request.keep_sources and request.staging_dir is None:
        shutil.rmtree(staging_root, ignore_errors=True)

    return inspect_basalt_pack(output_path)


def build_pack_from_huggingface(request: PackBuildRequest) -> PackInspection:
    return build_pack(replace(request, download_source="huggingface"))
