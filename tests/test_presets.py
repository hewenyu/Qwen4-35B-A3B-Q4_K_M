from __future__ import annotations

from pathlib import Path
import pytest

from qwen4_basalt.presets import (
    HardwareInfo,
    HardwarePreset,
    detect_hardware,
    read_system_ram_mib,
    register_preset,
    select_preset,
)


def test_select_preset_auto_detects_nvidia_l4() -> None:
    hw = HardwareInfo(gpu_name="NVIDIA L4", vram_mib=23034, system_ram_mib=53248)
    preset = select_preset("auto", hw)
    assert preset.name == "l4-24g"
    assert preset.kv_mode == "k8v4"
    assert preset.max_context == 262144
    assert preset.prefill_cpu_share == 0.0
    assert preset.spec_window == 8


def test_select_preset_auto_detects_rtx_4090() -> None:
    hw = HardwareInfo(gpu_name="NVIDIA GeForce RTX 4090", vram_mib=24564, system_ram_mib=65536)
    preset = select_preset("auto", hw)
    assert preset.name == "rtx4090-24g"
    assert preset.vram_reserve_mib == 700
    assert preset.lazy_load is False


def test_select_preset_auto_detects_rtx_4080_16gb() -> None:
    hw = HardwareInfo(gpu_name="NVIDIA GeForce RTX 4080", vram_mib=16376, system_ram_mib=32768)
    preset = select_preset("auto", hw)
    assert preset.name == "rtx4080-16g"
    assert preset.lazy_load is True
    assert preset.idle_unload_seconds == 1800


def test_select_preset_auto_detects_rtx_4060_ti_16gb() -> None:
    hw = HardwareInfo(gpu_name="NVIDIA GeForce RTX 4060 Ti", vram_mib=16380, system_ram_mib=31978)
    preset = select_preset("auto", hw)
    assert preset.name == "rtx4080-16g"
    assert preset.max_context == 262144
    assert preset.lazy_load is True


def test_select_preset_auto_detects_12gb_card() -> None:
    hw = HardwareInfo(gpu_name="NVIDIA GeForce RTX 4070 SUPER", vram_mib=12282, system_ram_mib=32768)
    preset = select_preset("auto", hw)
    assert preset.name == "rtx4070-12g"


def test_select_preset_auto_detects_48gb_card() -> None:
    hw = HardwareInfo(gpu_name="NVIDIA L40S", vram_mib=46068, system_ram_mib=131072)
    preset = select_preset("auto", hw)
    assert preset.name == "l40s-48g"
    assert preset.max_context == 262144


def test_select_preset_rejects_unknown_name() -> None:
    with pytest.raises(ValueError, match="Unknown preset"):
        select_preset("nonexistent-gpu")


def test_register_preset_extends_registry_seam() -> None:
    custom = HardwarePreset(
        name="custom-ada-test",
        description="Custom test preset",
        min_vram_mib=20000,
        max_context=131072,
        kv_mode="k8v4",
        vram_reserve_mib=650,
        prefill_cpu_share=0.0,
        spec_window=8,
        conversation_cache_mib=2048,
        conversation_cache_disk_mib=8192,
    )
    register_preset(custom)
    assert select_preset("custom-ada-test").max_context == 131072


def test_detect_hardware_parses_nvidia_smi_and_meminfo(tmp_path: Path) -> None:
    meminfo = tmp_path / "meminfo"
    meminfo.write_text("MemTotal:       32896512 kB\nMemFree:        16000000 kB\n", encoding="utf-8")

    hw = detect_hardware(
        query_runner=lambda: "NVIDIA L4, 23034\n",
        meminfo_path=meminfo,
    )
    assert hw is not None
    assert hw.gpu_name == "NVIDIA L4"
    assert hw.vram_mib == 23034
    assert hw.system_ram_mib == 32896512 // 1024
    assert hw.gpu_count == 1
    assert read_system_ram_mib(meminfo) == 32896512 // 1024
