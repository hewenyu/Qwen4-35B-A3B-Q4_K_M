from __future__ import annotations

from pathlib import Path
import pytest

from qwen4_basalt.config_builder import RenderOptions, build_basalt_config
from qwen4_basalt.presets import HardwareInfo


def test_build_basalt_config_matches_rtx4080_reference_tuning(tmp_path: Path) -> None:
    prof = tmp_path / "qwen4exp-40x256.prof"
    prof.write_bytes(b"profile-bytes")

    options = RenderOptions.from_env(
        {
            "BASALT_PRESET": "rtx4080-16g",
            "BASALT_EXPERT_PROFILE": str(prof),
            "BASALT_PORT": "18080",
        }
    )
    preset, config = build_basalt_config(options)

    assert preset.name == "rtx4080-16g"
    assert config["version"] == 2
    assert config["models"][0]["model"] == "/models/Qwen4-35B-A3B-Q4_K_M.basalt"
    assert config["models"][0]["alias"] == "Qwen4-35B-A3B"
    assert config["models"][0]["vision"] == "dynamic"
    assert config["models"][0]["gpu"] == "0"
    assert config["models"][0]["idle-unload"] == 1800
    assert config["server"]["lazy"] is True
    assert config["server"]["port"] == 18080
    assert config["engine"]["kv"] == "k8v4"
    assert config["engine"]["max-context"] == 262144
    assert config["engine"]["spec"] == 8
    assert config["engine"]["prefill-cpu-share"] == 0.0
    assert config["engine"]["vram-reserve-mib"] == 700
    assert config["engine"]["conversation-cache-mib"] == 2048
    assert config["engine"]["conversation-cache-disk-mib"] == 16384
    assert config["engine"]["expert-profile"] == str(prof)
    assert config["engine"]["expert-profile-save"] == str(prof)


def test_build_basalt_config_auto_l4_headless_defaults() -> None:
    hw = HardwareInfo(gpu_name="NVIDIA L4", vram_mib=23034, system_ram_mib=53248)
    options = RenderOptions.from_env({"BASALT_EXPERT_PROFILE": "off"})
    preset, config = build_basalt_config(options, hw)

    assert preset.name == "l4-24g"
    assert "lazy" not in config["server"]
    assert "idle-unload" not in config["models"][0]
    assert config["engine"]["vram-reserve-mib"] == 600
    assert "expert-profile" not in config["engine"]


def test_build_basalt_config_rejects_parallel_above_1_without_int8() -> None:
    options = RenderOptions.from_env({"BASALT_PARALLEL": "2", "BASALT_KV": "k8v4"})
    with pytest.raises(ValueError, match="requires BASALT_KV=int8"):
        build_basalt_config(options)


def test_build_basalt_config_allows_parallel_with_int8() -> None:
    options = RenderOptions.from_env({"BASALT_PARALLEL": "4", "BASALT_KV": "int8"})
    _, config = build_basalt_config(options)
    assert config["models"][0]["parallel"] == 4
    assert config["engine"]["kv"] == "int8"


def test_build_basalt_config_enforces_multi_gpu_mode() -> None:
    bad = RenderOptions.from_env({"BASALT_GPU": "0,1"})
    with pytest.raises(ValueError, match="BASALT_GPU_MODE"):
        build_basalt_config(bad)

    good = RenderOptions.from_env({"BASALT_GPU": "0,1", "BASALT_GPU_MODE": "peer"})
    _, config = build_basalt_config(good)
    assert config["models"][0]["gpu"] == "0,1"
    assert config["models"][0]["gpu-mode"] == "peer"


def test_build_basalt_config_rejects_conflicting_idle_policies() -> None:
    options = RenderOptions.from_env(
        {
            "BASALT_IDLE_UNLOAD": "600",
            "BASALT_IDLE_SLEEP": "600",
        }
    )
    with pytest.raises(ValueError, match="cannot both be non-zero"):
        build_basalt_config(options)
