from __future__ import annotations

import hashlib
import json
from pathlib import Path
import pytest

from qwen4_basalt.pack_manager import (
    BASALT_MAGIC,
    BASALT_VERSION,
    ENTRY_STRUCT,
    HEADER_BYTES,
    HEADER_STRUCT,
    PackValidationError,
    inspect_basalt_pack,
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
