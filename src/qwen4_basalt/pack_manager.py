from __future__ import annotations

from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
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
    gguf_repo: str = DEFAULT_GGUF_REPO
    gguf_filename: str = DEFAULT_GGUF_FILE
    mmproj_filename: str = DEFAULT_MMPROJ_FILE
    dflash2_repo: str = DEFAULT_DFLASH2_REPO
    model_name: str = DEFAULT_MODEL_NAME
    staging_dir: Path | None = None
    keep_sources: bool = False
    compat_bf16: bool = True
    hf_token: str | None = None


def download_pack_from_url(url: str, output_path: Path) -> PackInspection:
    output_path.parent.mkdir(parents=True, exist_ok=True)
    part_path = output_path.with_suffix(output_path.suffix + ".part")
    with urllib.request.urlopen(url) as response, part_path.open("wb") as target:
        shutil.copyfileobj(response, target, length=16 << 20)
    inspection = inspect_basalt_pack(part_path)
    part_path.replace(output_path)
    return inspect_basalt_pack(output_path)


def build_pack_from_huggingface(request: PackBuildRequest) -> PackInspection:
    try:
        from huggingface_hub import hf_hub_download, snapshot_download
    except ImportError as exc:
        raise RuntimeError(
            "huggingface_hub is required to download and build .basalt model packs; "
            "install qwen4-basalt[download]"
        ) from exc

    os.environ.setdefault("HF_XET_HIGH_PERFORMANCE", "1")
    output_path = request.output_path.resolve()
    output_path.parent.mkdir(parents=True, exist_ok=True)

    staging_root = (
        request.staging_dir.resolve()
        if request.staging_dir is not None
        else output_path.parent / ".staging"
    )
    staging_root.mkdir(parents=True, exist_ok=True)

    gguf_path = Path(
        hf_hub_download(
            repo_id=request.gguf_repo,
            filename=request.gguf_filename,
            local_dir=str(staging_root / "gguf"),
            token=request.hf_token,
        )
    )
    mmproj_path = Path(
        hf_hub_download(
            repo_id=request.gguf_repo,
            filename=request.mmproj_filename,
            local_dir=str(staging_root / "gguf"),
            token=request.hf_token,
        )
    )
    dflash2_dir = Path(
        snapshot_download(
            repo_id=request.dflash2_repo,
            local_dir=str(staging_root / "dflash2"),
            allow_patterns=["config.json", "*.safetensors", "LICENSE", "README.md"],
            token=request.hf_token,
        )
    )

    python_bin = request.basalt_root / ".venv" / "bin" / "python"
    if not python_bin.is_file():
        python_bin = Path("python3")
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

    inspection = inspect_basalt_pack(temp_pack)
    temp_pack.replace(output_path)

    if not request.keep_sources and request.staging_dir is None:
        shutil.rmtree(staging_root, ignore_errors=True)

    return inspect_basalt_pack(output_path)
