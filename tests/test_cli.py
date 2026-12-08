from __future__ import annotations

import json
from pathlib import Path
import pytest

from qwen4_basalt.cli import main
from qwen4_basalt.entrypoint import ensure_model_pack, prepare_api_key_args, prepare_runtime, seed_expert_profile
from tests.test_pack_manager import _write_synthetic_pack


def test_cli_render_config_writes_valid_json(tmp_path: Path) -> None:
    out_file = tmp_path / "basalt_config.json"
    rc = main(
        [
            "render-config",
            "--preset",
            "rtx4090-24g",
            "--port",
            "18080",
            "--include-profile",
            "--out",
            str(out_file),
        ]
    )
    assert rc == 0
    parsed = json.loads(out_file.read_text(encoding="utf-8"))
    assert parsed["version"] == 2
    assert parsed["engine"]["kv"] == "k8v4"
    assert parsed["engine"]["expert-profile"] == "/data/profiles/qwen4exp-40x256.prof"


def test_cli_inspect_pack_returns_zero_for_valid_pack(tmp_path: Path, capsys) -> None:
    pack = _write_synthetic_pack(
        tmp_path / "test.basalt",
        [
            ("vision/mmproj", b"mmproj"),
            ("dflash2/weights", b"dflash2"),
            ("meta", json.dumps({"name": "Qwen4-35B-A3B", "gguf_kv": {"general.architecture": "qwen4exp"}}).encode()),
        ],
    )
    rc = main(["inspect-pack", str(pack)])
    assert rc == 0
    captured = json.loads(capsys.readouterr().out)
    assert captured["architecture"] == "qwen4exp"
    assert captured["has_vision"] is True
    assert captured["has_dflash2"] is True


def test_prepare_runtime_seeds_profile_and_builds_exec_argv(tmp_path: Path) -> None:
    basalt_root = tmp_path / "opt_basalt"
    bundled_prof = basalt_root / "data" / "profiles" / "qwen4exp-40x256.prof"
    bundled_prof.parent.mkdir(parents=True)
    bundled_prof.write_bytes(b"hot-experts-40x256")
    (basalt_root / "bin").mkdir(parents=True)
    (basalt_root / "bin" / "basalt").write_text("#!/bin/sh\n", encoding="utf-8")

    pack = _write_synthetic_pack(
        tmp_path / "Qwen4-35B-A3B-Q4_K_M.basalt",
        [("meta", json.dumps({"name": "Qwen4-35B-A3B", "gguf_kv": {"general.architecture": "qwen4exp"}}).encode())],
    )
    target_prof = tmp_path / "data" / "profiles" / "qwen4exp-40x256.prof"
    config_file = tmp_path / "data" / "basalt_config.json"

    argv = prepare_runtime(
        {
            "BASALT_PRESET": "l4-24g",
            "BASALT_MODEL_PATH": str(pack),
            "BASALT_EXPERT_PROFILE": str(target_prof),
        },
        basalt_root=basalt_root,
        config_path=config_file,
        extra_args=["--request-lines"],
    )

    assert target_prof.read_bytes() == b"hot-experts-40x256"
    assert seed_expert_profile(target_prof, bundled_prof) is False
    assert config_file.is_file()
    assert argv[0] == str(basalt_root / "bin" / "basalt")
    assert "--config" in argv
    assert argv[-1] == "--request-lines"


def test_prepare_api_key_args_hides_key_in_0600_file(tmp_path: Path) -> None:
    args = prepare_api_key_args({"BASALT_API_KEY": "sk-test-secret"}, secret_dir=tmp_path)
    assert args[0] == "--api-key-file"
    key_path = Path(args[1])
    assert key_path.read_text(encoding="utf-8").strip() == "sk-test-secret"
    assert (key_path.stat().st_mode & 0o777) == 0o600


def test_cli_unload_posts_to_v1_unload(monkeypatch) -> None:
    called: list[tuple[str, str]] = []

    def fake_http_json(url: str, *, method: str = "GET", payload=None, headers=None, timeout: float = 30.0):
        called.append((method, url))
        return 200, {"status": "unloaded", "loaded": False}

    monkeypatch.setattr("qwen4_basalt.cli._http_json", fake_http_json)
    rc = main(["unload", "--url", "http://127.0.0.1:18080/"])
    assert rc == 0
    assert called == [("POST", "http://127.0.0.1:18080/v1/unload")]


def test_ensure_model_pack_rejects_invalid_download_source(tmp_path: Path) -> None:
    with pytest.raises(ValueError, match="Invalid BASALT_DOWNLOAD_SOURCE"):
        ensure_model_pack(
            tmp_path / "missing.basalt",
            {"BASALT_AUTO_DOWNLOAD": "true", "BASALT_DOWNLOAD_SOURCE": "unknown-mirror"},
        )

