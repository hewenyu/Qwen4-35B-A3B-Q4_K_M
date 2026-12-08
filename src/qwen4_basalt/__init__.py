"""Hardware-aware control plane for Qwen4-35B-A3B on Basalt-Ada (sm_89)."""

from qwen4_basalt.config_builder import RenderOptions, build_basalt_config
from qwen4_basalt.pack_manager import PackInspection, inspect_basalt_pack
from qwen4_basalt.presets import (
    PRESET_REGISTRY,
    HardwareInfo,
    HardwarePreset,
    detect_hardware,
    register_preset,
    select_preset,
)

__all__ = [
    "HardwareInfo",
    "HardwarePreset",
    "PRESET_REGISTRY",
    "PackInspection",
    "RenderOptions",
    "build_basalt_config",
    "detect_hardware",
    "inspect_basalt_pack",
    "register_preset",
    "select_preset",
]
__version__ = "0.1.0"
