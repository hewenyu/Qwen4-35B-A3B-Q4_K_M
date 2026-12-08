from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
import subprocess
from typing import Callable


@dataclass(frozen=True)
class HardwareInfo:
    gpu_name: str
    vram_mib: int
    system_ram_mib: int
    gpu_count: int = 1


@dataclass(frozen=True)
class HardwarePreset:
    name: str
    description: str
    min_vram_mib: int
    max_context: int
    kv_mode: str
    vram_reserve_mib: int
    prefill_cpu_share: float
    spec_window: int
    conversation_cache_mib: int
    conversation_cache_disk_mib: int
    vision_mode: str = "dynamic"
    lazy_load: bool = False
    idle_unload_seconds: int = 0


PRESET_REGISTRY: dict[str, HardwarePreset] = {}


def register_preset(preset: HardwarePreset) -> HardwarePreset:
    PRESET_REGISTRY[preset.name] = preset
    return preset


register_preset(
    HardwarePreset(
        name="l4-24g",
        description="NVIDIA L4 24 GB headless server preset (Ada sm_89)",
        min_vram_mib=21500,
        max_context=262144,
        kv_mode="k8v4",
        vram_reserve_mib=600,
        prefill_cpu_share=0.0,
        spec_window=8,
        conversation_cache_mib=2048,
        conversation_cache_disk_mib=16384,
        vision_mode="dynamic",
        lazy_load=False,
        idle_unload_seconds=0,
    )
)

register_preset(
    HardwarePreset(
        name="rtx4090-24g",
        description="NVIDIA GeForce RTX 4090 24 GB preset (Ada sm_89)",
        min_vram_mib=22000,
        max_context=262144,
        kv_mode="k8v4",
        vram_reserve_mib=700,
        prefill_cpu_share=0.0,
        spec_window=8,
        conversation_cache_mib=2048,
        conversation_cache_disk_mib=16384,
        vision_mode="dynamic",
        lazy_load=False,
        idle_unload_seconds=0,
    )
)

register_preset(
    HardwarePreset(
        name="rtx4080-16g",
        description="NVIDIA GeForce RTX 4080 / 4070 Ti SUPER / 4060 Ti 16 GB preset (Ada sm_89)",
        min_vram_mib=15000,
        max_context=262144,
        kv_mode="k8v4",
        vram_reserve_mib=700,
        prefill_cpu_share=0.0,
        spec_window=8,
        conversation_cache_mib=2048,
        conversation_cache_disk_mib=16384,
        vision_mode="dynamic",
        lazy_load=True,
        idle_unload_seconds=1800,
    )
)

register_preset(
    HardwarePreset(
        name="rtx4070-12g",
        description="NVIDIA GeForce RTX 4070 / 4070 SUPER 12 GB preset (Ada sm_89)",
        min_vram_mib=11000,
        max_context=262144,
        kv_mode="k8v4",
        vram_reserve_mib=500,
        prefill_cpu_share=0.0,
        spec_window=8,
        conversation_cache_mib=1024,
        conversation_cache_disk_mib=16384,
        vision_mode="dynamic",
        lazy_load=True,
        idle_unload_seconds=1800,
    )
)

register_preset(
    HardwarePreset(
        name="l40s-48g",
        description="NVIDIA L40 / L40S / RTX 6000 Ada 48 GB preset (Ada sm_89)",
        min_vram_mib=44000,
        max_context=262144,
        kv_mode="k8v4",
        vram_reserve_mib=700,
        prefill_cpu_share=0.0,
        spec_window=8,
        conversation_cache_mib=4096,
        conversation_cache_disk_mib=32768,
        vision_mode="dynamic",
        lazy_load=False,
        idle_unload_seconds=0,
    )
)


def read_system_ram_mib(meminfo_path: Path = Path("/proc/meminfo")) -> int:
    if not meminfo_path.is_file():
        return 32768
    for line in meminfo_path.read_text(encoding="utf-8").splitlines():
        if line.startswith("MemTotal:"):
            parts = line.split()
            if len(parts) >= 2 and parts[1].isdigit():
                return int(parts[1]) // 1024
    return 32768


def detect_hardware(
    query_runner: Callable[[], str] | None = None,
    meminfo_path: Path = Path("/proc/meminfo"),
) -> HardwareInfo | None:
    if query_runner is None:
        def default_runner() -> str:
            completed = subprocess.run(
                [
                    "nvidia-smi",
                    "--query-gpu=name,memory.total",
                    "--format=csv,noheader,nounits",
                ],
                capture_output=True,
                text=True,
                check=True,
                timeout=10,
            )
            return completed.stdout

        runner = default_runner
    else:
        runner = query_runner

    try:
        raw_output = runner().strip()
    except (OSError, subprocess.SubprocessError):
        return None

    lines = [line.strip() for line in raw_output.splitlines() if line.strip()]
    if not lines:
        return None

    first_parts = [part.strip() for part in lines[0].split(",", maxsplit=1)]
    if len(first_parts) != 2:
        return None
    gpu_name, vram_text = first_parts
    try:
        vram_mib = int(float(vram_text))
    except ValueError:
        return None

    return HardwareInfo(
        gpu_name=gpu_name,
        vram_mib=vram_mib,
        system_ram_mib=read_system_ram_mib(meminfo_path),
        gpu_count=len(lines),
    )


def select_preset(preset_name: str, hardware: HardwareInfo | None = None) -> HardwarePreset:
    normalized = preset_name.strip().lower()
    if normalized != "auto":
        if normalized not in PRESET_REGISTRY:
            valid = ", ".join(["auto", *sorted(PRESET_REGISTRY)])
            raise ValueError(f"Unknown preset {preset_name!r}; expected one of: {valid}")
        return PRESET_REGISTRY[normalized]

    if hardware is None:
        return PRESET_REGISTRY["rtx4090-24g"]

    upper_name = hardware.gpu_name.upper()
    if "L40" in upper_name or "6000 ADA" in upper_name or hardware.vram_mib >= 44000:
        return PRESET_REGISTRY["l40s-48g"]
    if "NVIDIA L4" in upper_name or upper_name.endswith(" L4"):
        return PRESET_REGISTRY["l4-24g"]
    if "4090" in upper_name or hardware.vram_mib >= 22000:
        return PRESET_REGISTRY["rtx4090-24g"]
    if hardware.vram_mib >= 15000:
        return PRESET_REGISTRY["rtx4080-16g"]
    return PRESET_REGISTRY["rtx4070-12g"]
