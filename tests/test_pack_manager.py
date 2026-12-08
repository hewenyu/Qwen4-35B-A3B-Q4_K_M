from __future__ import annotations

import hashlib
import io
import json
from pathlib import Path
import urllib.request
import pytest

from qwen4_basalt.pack_manager import (
    BASALT_MAGIC,
    BASALT_VERSION,
    DEFAULT_GGUF_REPO,
    ENTRY_STRUCT,
    HEADER_BYTES,
    HEADER_STRUCT,
    MODELSCOPE_DEFAULT_GGUF_REPO,
    MODELSCOPE_DEFAULT_MMPROJ_FILE,
    PackBuildRequest,
    PackValidationError,
    build_pack,
    download_modelscope_file,
    inspect_basalt_pack,
    normalize_download_source,
    resolve_download_hub,
)


def _write_synthetic_pack(
    target: Path,
    sections: list[tuple[str, bytes]],
    *,
    magic: bytes = BASALT_MAGIC,
    version: int = BASALT_VERSION,
    declared_size_override: int | None = None,
) -> Path:
    offset = 2 << 20
    entries: list[tuple[str, int, int, bytes, bytes]] = []
    for name, payload in sections:
        digest = hashlib.sha256(payload).digest()
        entries.append((name, offset, len(payload), digest, payload))
        offset = ((offset + len(payload) + (2 << 20) - 1) // (2 << 20)) * (2 << 20)

    end_bytes = entries[-1][1] + entries[-1][2] if entries else HEADER_BYTES
    header_total = declared_size_override if declared_size_override is not None else end_bytes

    with target.open("wb") as handle:
        head = bytearray(HEADER_BYTES)
        HEADER_STRUCT.pack_into(head, 0, magic, version, len(entries), header_total, b"\0" * 40)
        for idx, (name, sec_off, sec_len, digest, _) in enumerate(entries):
            ENTRY_STRUCT.pack_into(
                head,
                HEADER_STRUCT.size + idx * ENTRY_STRUCT.size,
                name.encode("utf-8"),
                sec_off,
                sec_len,
                digest,
                b"\0" * 16,
            )
        handle.write(head)
        for _, sec_off, _, _, payload in entries:
            handle.seek(sec_off)
            handle.write(payload)
    return target


def test_inspect_basalt_pack_reads_valid_v2_pack(tmp_path: Path) -> None:
    meta = {
        "name": "Qwen4-35B-A3B",
        "gguf_kv": {"general.architecture": "qwen4exp"},
        "dflash2": {"layers": 4},
    }
    pack = _write_synthetic_pack(
        tmp_path / "Qwen4-35B-A3B-Q4_K_M.basalt",
        [
            ("gguf", b"quantized-weights"),
            ("vision/mmproj", b"mmproj-bf16"),
            ("dflash2/tensors", b"dflash2-q8"),
            ("meta", json.dumps(meta).encode("utf-8")),
        ],
    )

    info = inspect_basalt_pack(pack)
    assert info.version == 2
    assert info.architecture == "qwen4exp"
    assert info.model_name == "Qwen4-35B-A3B"
    assert info.has_vision is True
    assert info.has_dflash2 is True
    assert info.has_mtp is False
    assert "vision/mmproj" in info.section_names


def test_inspect_basalt_pack_rejects_bad_magic(tmp_path: Path) -> None:
    pack = _write_synthetic_pack(
        tmp_path / "bad.basalt",
        [("meta", b"{}")],
        magic=b"NOTBASLT",
    )
    with pytest.raises(PackValidationError, match="bad magic"):
        inspect_basalt_pack(pack)


def test_inspect_basalt_pack_rejects_truncated_file(tmp_path: Path) -> None:
    pack = _write_synthetic_pack(
        tmp_path / "truncated.basalt",
        [("meta", b'{"name":"x"}')],
        declared_size_override=999_999_999,
    )
    with pytest.raises(PackValidationError, match="truncated"):
        inspect_basalt_pack(pack)


def test_inspect_basalt_pack_rejects_corrupted_meta_hash(tmp_path: Path) -> None:
    pack = _write_synthetic_pack(
        tmp_path / "corrupt.basalt",
        [("meta", b'{"name":"Qwen4-35B-A3B"}')],
    )
    with pack.open("r+b") as handle:
        handle.seek(2 << 20)
        handle.write(b'{"name":"Tampered____"}')
    with pytest.raises(PackValidationError, match="SHA-256 integrity"):
        inspect_basalt_pack(pack)


class _FakeHttpResponse:
    def __init__(self, payload: bytes, status: int = 200) -> None:
        self._buf = io.BytesIO(payload)
        self.status = status

    def read(self, size: int = -1) -> bytes:
        return self._buf.read(size)

    def __enter__(self) -> "_FakeHttpResponse":
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self._buf.close()


def test_normalize_download_source_accepts_aliases_and_rejects_invalid() -> None:
    assert normalize_download_source(None) == "auto"
    assert normalize_download_source("AUTO") == "auto"
    assert normalize_download_source("hf") == "huggingface"
    assert normalize_download_source("HuggingFace") == "huggingface"
    assert normalize_download_source("ms") == "modelscope"
    assert normalize_download_source("ModelScope") == "modelscope"

    with pytest.raises(ValueError, match="Invalid BASALT_DOWNLOAD_SOURCE"):
        normalize_download_source("random_mirror")


def test_resolve_download_hub_routes_mainland_china_to_modelscope() -> None:
    def cn_fetcher(req: urllib.request.Request, timeout: float) -> bytes:
        url = req.full_url
        if "cloudflare.com/cdn-cgi/trace" in url:
            return b"fl=12f\nip=1.2.3.4\nloc=CN\n"
        if "modelscope.cn" in url:
            return b'{"Code":200}'
        raise TimeoutError("HF blocked by domestic egress")

    probe = resolve_download_hub("auto", env={}, http_fetcher=cn_fetcher)
    assert probe.hub == "modelscope"
    assert probe.country == "CN"

    defaults = PackBuildRequest(output_path=Path("/tmp/out.basalt")).resolve_for_hub(probe.hub)
    assert defaults.gguf_repo == MODELSCOPE_DEFAULT_GGUF_REPO
    assert defaults.mmproj_filename == MODELSCOPE_DEFAULT_MMPROJ_FILE


def test_resolve_download_hub_routes_domestic_idc_without_geoip_to_modelscope() -> None:
    def idc_fetcher(req: urllib.request.Request, timeout: float) -> bytes:
        if "modelscope.cn" in req.full_url:
            return b'{"Code":200}'
        raise OSError("network unreachable")

    probe = resolve_download_hub("auto", env={}, http_fetcher=idc_fetcher)
    assert probe.hub == "modelscope"
    assert "Hugging Face unreachable" in probe.reason


def test_resolve_download_hub_routes_overseas_to_huggingface() -> None:
    def us_fetcher(req: urllib.request.Request, timeout: float) -> bytes:
        url = req.full_url
        if "cloudflare.com/cdn-cgi/trace" in url:
            return b"loc=US\n"
        return b"{}"

    probe = resolve_download_hub("auto", env={}, http_fetcher=us_fetcher)
    assert probe.hub == "huggingface"
    assert probe.country == "US"
    defaults = PackBuildRequest(output_path=Path("/tmp/out.basalt")).resolve_for_hub(probe.hub)
    assert defaults.gguf_repo == DEFAULT_GGUF_REPO


def test_resolve_download_hub_uses_timezone_tiebreaker_when_geoip_unavailable() -> None:
    def both_reachable_no_geoip(req: urllib.request.Request, timeout: float) -> bytes:
        if "cloudflare.com" in req.full_url or "country.is" in req.full_url:
            raise TimeoutError("geoip blocked")
        return b"{}"

    probe_cn = resolve_download_hub(
        "auto",
        env={"TZ": "Asia/Shanghai"},
        http_fetcher=both_reachable_no_geoip,
    )
    assert probe_cn.hub == "modelscope"

    probe_global = resolve_download_hub(
        "auto",
        env={"TZ": "UTC"},
        http_fetcher=both_reachable_no_geoip,
    )
    assert probe_global.hub == "huggingface"


def test_download_modelscope_file_resumes_range_and_rejects_tampered_sha256(tmp_path: Path) -> None:
    content = b"GGUF\x03\x00\x00\x00-synthetic-modelscope-payload-bytes"
    expected_sha = hashlib.sha256(content).hexdigest()

    manifest_json = json.dumps(
        {
            "Data": {
                "Files": [
                    {"Path": "model.gguf", "Size": len(content), "Sha256": expected_sha, "Type": "blob"},
                    {"Path": "corrupt.gguf", "Size": len(content), "Sha256": "0" * 64, "Type": "blob"},
                ]
            }
        }
    ).encode("utf-8")

    part_file = tmp_path / "model.gguf.part"
    part_file.write_bytes(content[:12])
    observed_ranges: list[str | None] = []

    def fake_opener(req: urllib.request.Request, timeout: float) -> _FakeHttpResponse:
        if "/repo/files" in req.full_url:
            return _FakeHttpResponse(manifest_json, 200)
        range_hdr = req.get_header("Range")
        observed_ranges.append(range_hdr)
        if range_hdr == "bytes=12-":
            return _FakeHttpResponse(content[12:], 206)
        return _FakeHttpResponse(content, 200)

    out_path = download_modelscope_file(
        "zonqio/Qwen4-35B-A3B-Uncen-GGUF",
        "model.gguf",
        tmp_path,
        stream_opener=fake_opener,
    )
    assert out_path.read_bytes() == content
    assert observed_ranges == ["bytes=12-"]

    with pytest.raises(FileNotFoundError, match="not found in ModelScope"):
        download_modelscope_file(
            "zonqio/Qwen4-35B-A3B-Uncen-GGUF",
            "nonexistent.gguf",
            tmp_path,
            stream_opener=fake_opener,
        )

    with pytest.raises(PackValidationError, match="SHA-256 mismatch"):
        download_modelscope_file(
            "zonqio/Qwen4-35B-A3B-Uncen-GGUF",
            "corrupt.gguf",
            tmp_path,
            stream_opener=fake_opener,
        )


def test_build_pack_provisions_from_modelscope_when_region_is_cn(tmp_path: Path) -> None:
    gguf_bytes = b"GGUF-main"
    mmproj_bytes = b"GGUF-mmproj"
    cfg_bytes = b'{"architectures":["DFlash2"]}'
    st_bytes = b"safetensors-dflash2"

    def make_manifest(entries: list[tuple[str, bytes]]) -> bytes:
        return json.dumps(
            {
                "Data": {
                    "Files": [
                        {
                            "Path": name,
                            "Size": len(raw),
                            "Sha256": hashlib.sha256(raw).hexdigest(),
                            "Type": "blob",
                        }
                        for name, raw in entries
                    ]
                }
            }
        ).encode("utf-8")

    gguf_manifest = make_manifest(
        [
            ("Qwen4-35B-A3B-Q4_K_M.gguf", gguf_bytes),
            ("mmproj-Qwen4-35B-A3B-f16.gguf", mmproj_bytes),
        ]
    )
    dflash_manifest = make_manifest([("config.json", cfg_bytes), ("model.safetensors", st_bytes)])

    def fake_fetcher(req: urllib.request.Request, timeout: float) -> bytes:
        if "cloudflare.com/cdn-cgi/trace" in req.full_url:
            return b"loc=CN\n"
        return b"{}"

    def fake_opener(req: urllib.request.Request, timeout: float) -> _FakeHttpResponse:
        url = req.full_url
        if "/repo/files" in url and "zonqio/Qwen4-35B-A3B-Uncen-GGUF" in url:
            return _FakeHttpResponse(gguf_manifest, 200)
        if "/repo/files" in url and "RadixArk/Qwen4-35B-A3B-Dflash2" in url:
            return _FakeHttpResponse(dflash_manifest, 200)
        if url.endswith("/Qwen4-35B-A3B-Q4_K_M.gguf"):
            return _FakeHttpResponse(gguf_bytes, 200)
        if url.endswith("/mmproj-Qwen4-35B-A3B-f16.gguf"):
            return _FakeHttpResponse(mmproj_bytes, 200)
        if url.endswith("/config.json"):
            return _FakeHttpResponse(cfg_bytes, 200)
        if url.endswith("/model.safetensors"):
            return _FakeHttpResponse(st_bytes, 200)
        raise AssertionError(f"Unexpected URL {url}")

    basalt_root = tmp_path / "basalt"
    convert_py = basalt_root / "tools" / "convert" / "convert.py"
    convert_py.parent.mkdir(parents=True)
    convert_py.write_text(
        """
import argparse, hashlib, json, struct
from pathlib import Path

HEADER_BYTES = 64 << 10
HEADER_STRUCT = struct.Struct("<8sIIQ40s")
ENTRY_STRUCT = struct.Struct("<64sQQ32s16s")

ap = argparse.ArgumentParser()
ap.add_argument("--gguf")
ap.add_argument("--mmproj")
ap.add_argument("--name")
ap.add_argument("--out")
ap.add_argument("--force", action="store_true")
ap.add_argument("--compat-bf16", action="store_true")
ap.add_argument("--into")
ap.add_argument("--dflash2")
ap.add_argument("--undo-dir")
args = ap.parse_args()

def write_pack(target: Path, with_dflash: bool) -> None:
    sections = [
        ("gguf", b"weights"),
        ("vision/mmproj", b"mmproj"),
    ]
    if with_dflash:
        sections.append(("dflash2/data", b"dflash2"))
    meta = {"name": "Qwen4-35B-A3B", "gguf_kv": {"general.architecture": "qwen4exp"}, "dflash2": with_dflash}
    sections.append(("meta", json.dumps(meta).encode("utf-8")))
    offset = 2 << 20
    entries = []
    for name, payload in sections:
        entries.append((name, offset, len(payload), hashlib.sha256(payload).digest(), payload))
        offset += 2 << 20
    total = entries[-1][1] + entries[-1][2]
    with target.open("wb") as fh:
        head = bytearray(HEADER_BYTES)
        HEADER_STRUCT.pack_into(head, 0, b"BASALTMF", 2, len(entries), total, b"\\0" * 40)
        for i, (name, off, sz, dig, _) in enumerate(entries):
            ENTRY_STRUCT.pack_into(head, HEADER_STRUCT.size + i * ENTRY_STRUCT.size, name.encode(), off, sz, dig, b"\\0" * 16)
        fh.write(head)
        for _, off, _, _, payload in entries:
            fh.seek(off)
            fh.write(payload)

if args.out:
    assert Path(args.gguf).read_bytes() == b"GGUF-main"
    assert Path(args.mmproj).read_bytes() == b"GGUF-mmproj"
    write_pack(Path(args.out), with_dflash=False)
elif args.into:
    assert (Path(args.dflash2) / "model.safetensors").read_bytes() == b"safetensors-dflash2"
    write_pack(Path(args.into), with_dflash=True)
""".strip()
        + "\n",
        encoding="utf-8",
    )

    out_pack = tmp_path / "models" / "Qwen4-35B-A3B-Q4_K_M.basalt"
    info = build_pack(
        PackBuildRequest(
            output_path=out_pack,
            basalt_root=basalt_root,
            download_source="auto",
        ),
        env={},
        http_fetcher=fake_fetcher,
        stream_opener=fake_opener,
    )
    assert info.architecture == "qwen4exp"
    assert info.has_vision is True
    assert info.has_dflash2 is True
    assert not (tmp_path / "models" / ".staging").exists()
