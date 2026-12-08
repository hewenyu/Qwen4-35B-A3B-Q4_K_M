from __future__ import annotations

from dataclasses import dataclass, field
import os
from pathlib import Path
from typing import Any, Mapping

from qwen4_basalt.presets import HardwareInfo, HardwarePreset, select_preset

VALID_KV_MODES = frozenset({"fp16", "int8", "q4_0", "k8v4"})
VALID_VISION_MODES = frozenset({"off", "dynamic", "cpu"})
VALID_GPU_MODES = frozenset({"peer", "split"})
VALID_REASONING_EFFORTS = frozenset({"none", "low", "medium", "high", "xhigh", "max"})


def _parse_bool(raw: str, name: str) -> bool:
    val = raw.strip().lower()
    if val in {"1", "true", "yes", "on"}:
        return True
    if val in {"0", "false", "no", "off"}:
        return False
    raise ValueError(f"Invalid boolean for {name}: {raw!r}")


def _parse_int(raw: str, name: str, minimum: int = 0) -> int:
    try:
        value = int(raw.strip())
    except ValueError as exc:
        raise ValueError(f"Invalid integer for {name}: {raw!r}") from exc
    if value < minimum:
        raise ValueError(f"{name} must be >= {minimum}, got {value}")
    return value


def _parse_float(raw: str, name: str, minimum: float = 0.0, maximum: float = 1.0) -> float:
    try:
        value = float(raw.strip())
    except ValueError as exc:
        raise ValueError(f"Invalid float for {name}: {raw!r}") from exc
    if not (minimum <= value <= maximum):
        raise ValueError(f"{name} must be between {minimum} and {maximum}, got {value}")
    return value


@dataclass(frozen=True)
class RenderOptions:
    preset_name: str = "auto"
    model_path: str = "/models/Qwen4-35B-A3B-Q4_K_M.basalt"
    alias: str = "Qwen4-35B-A3B"
    port: int = 18080
    gpu: str = "0"
    gpu_mode: str | None = None
    gpu_share: str | None = None
    max_context: int | None = None
    kv_mode: str | None = None
    vram_reserve_mib: int | None = None
    ram_reserve_mib: int | None = None
    prefill_cpu_share: float | None = None
    spec_window: int | None = None
    vision_mode: str | None = None
    video_max_tokens: int = 8192
    fit_max_tokens: bool = True
    parallel: int = 1
    conversation_cache_mib: int | None = None
    conversation_cache_disk_mib: int | None = None
    expert_profile_path: str | None = "/data/profiles/qwen4exp-40x256.prof"
    save_expert_profile: bool = True
    lazy_load: bool | None = None
    idle_unload_seconds: int | None = None
    idle_sleep_seconds: int = 0
    reasoning_effort: str | None = None
    allowed_hosts: tuple[str, ...] = ("*",)
    cors_origins: tuple[str, ...] = field(default_factory=tuple)

    @classmethod
    def from_env(cls, env: Mapping[str, str] | None = None) -> RenderOptions:
        source = os.environ if env is None else env

        def opt_int(key: str, minimum: int = 0) -> int | None:
            raw = source.get(key, "").strip()
            return _parse_int(raw, key, minimum=minimum) if raw else None

        def opt_bool(key: str) -> bool | None:
            raw = source.get(key, "").strip()
            return _parse_bool(raw, key) if raw else None

        prefill_raw = source.get("BASALT_PREFILL_CPU_SHARE", "").strip()
        prefill_val = (
            _parse_float(prefill_raw, "BASALT_PREFILL_CPU_SHARE", 0.0, 1.0)
            if prefill_raw
            else None
        )

        allowed_raw = source.get("BASALT_ALLOWED_HOSTS", "*").strip()
        allowed_hosts = tuple(h.strip() for h in allowed_raw.split(",") if h.strip()) or ("*",)

        cors_raw = source.get("BASALT_CORS_ORIGINS", "").strip()
        cors_origins = tuple(o.strip() for o in cors_raw.split(",") if o.strip())

        profile_raw = source.get("BASALT_EXPERT_PROFILE", "/data/profiles/qwen4exp-40x256.prof").strip()
        profile_path = None if profile_raw.lower() in {"off", "none", ""} else profile_raw

        save_profile_raw = source.get("BASALT_EXPERT_PROFILE_SAVE", "true").strip()
        save_profile = _parse_bool(save_profile_raw, "BASALT_EXPERT_PROFILE_SAVE")

        port_raw = source.get("BASALT_PORT", "18080").strip()
        video_tokens_raw = source.get("BASALT_VIDEO_MAX_TOKENS", "8192").strip()
        parallel_raw = source.get("BASALT_PARALLEL", "1").strip()
        fit_raw = source.get("BASALT_FIT_MAX_TOKENS", "true").strip()
        idle_sleep_raw = source.get("BASALT_IDLE_SLEEP", "0").strip()

        return cls(
            preset_name=source.get("BASALT_PRESET", "auto").strip() or "auto",
            model_path=source.get("BASALT_MODEL_PATH", "/models/Qwen4-35B-A3B-Q4_K_M.basalt").strip(),
            alias=source.get("BASALT_MODEL_ALIAS", "Qwen4-35B-A3B").strip() or "Qwen4-35B-A3B",
            port=_parse_int(port_raw, "BASALT_PORT", minimum=1),
            gpu=source.get("BASALT_GPU", "0").strip() or "0",
            gpu_mode=source.get("BASALT_GPU_MODE", "").strip() or None,
            gpu_share=source.get("BASALT_GPU_SHARE", "").strip() or None,
            max_context=opt_int("BASALT_MAX_CONTEXT", minimum=512),
            kv_mode=source.get("BASALT_KV", "").strip() or None,
            vram_reserve_mib=opt_int("BASALT_VRAM_RESERVE_MIB", minimum=128),
            ram_reserve_mib=opt_int("BASALT_RAM_RESERVE_MIB", minimum=0),
            prefill_cpu_share=prefill_val,
            spec_window=opt_int("BASALT_SPEC", minimum=0),
            vision_mode=source.get("BASALT_VISION", "").strip() or None,
            video_max_tokens=_parse_int(video_tokens_raw, "BASALT_VIDEO_MAX_TOKENS", minimum=64),
            fit_max_tokens=_parse_bool(fit_raw, "BASALT_FIT_MAX_TOKENS"),
            parallel=_parse_int(parallel_raw, "BASALT_PARALLEL", minimum=1),
            conversation_cache_mib=opt_int("BASALT_CONVERSATION_CACHE_MIB", minimum=0),
            conversation_cache_disk_mib=opt_int("BASALT_CONVERSATION_CACHE_DISK_MIB", minimum=0),
            expert_profile_path=profile_path,
            save_expert_profile=save_profile,
            lazy_load=opt_bool("BASALT_LAZY"),
            idle_unload_seconds=opt_int("BASALT_IDLE_UNLOAD", minimum=0),
            idle_sleep_seconds=_parse_int(idle_sleep_raw, "BASALT_IDLE_SLEEP", minimum=0),
            reasoning_effort=source.get("BASALT_REASONING_EFFORT", "").strip() or None,
            allowed_hosts=allowed_hosts,
            cors_origins=cors_origins,
        )


def _validate_vision_mode(vision: str) -> str:
    lowered = vision.strip().lower()
    if lowered in VALID_VISION_MODES or lowered.isdigit():
        return lowered
    raise ValueError(
        f"Invalid vision mode {vision!r}; expected one of {sorted(VALID_VISION_MODES)} or a GPU index"
    )


def build_basalt_config(
    options: RenderOptions,
    hardware: HardwareInfo | None = None,
) -> tuple[HardwarePreset, dict[str, Any]]:
    preset = select_preset(options.preset_name, hardware)

    kv_mode = (options.kv_mode or preset.kv_mode).lower()
    if kv_mode not in VALID_KV_MODES:
        raise ValueError(f"Invalid kv mode {kv_mode!r}; expected one of {sorted(VALID_KV_MODES)}")

    if options.parallel > 8:
        raise ValueError(f"qwen4exp supports at most 8 parallel slots, got {options.parallel}")
    if options.parallel > 1 and kv_mode != "int8":
        raise ValueError(
            f"qwen4exp requires BASALT_KV=int8 when BASALT_PARALLEL > 1 (got kv={kv_mode!r}, parallel={options.parallel})"
        )

    vision_mode = _validate_vision_mode(options.vision_mode or preset.vision_mode)
    if not (64 <= options.video_max_tokens <= 65536):
        raise ValueError(
            f"video-max-tokens must be between 64 and 65536, got {options.video_max_tokens}"
        )

    multi_gpu = "," in options.gpu or options.gpu.strip().lower() == "all"
    if multi_gpu and not options.gpu_mode:
        raise ValueError("BASALT_GPU_MODE ('peer' or 'split') is required when multiple GPUs are selected")
    if not multi_gpu and options.gpu_mode:
        raise ValueError("BASALT_GPU_MODE cannot be set when only a single GPU is selected")
    if options.gpu_mode and options.gpu_mode not in VALID_GPU_MODES:
        raise ValueError(
            f"Invalid gpu-mode {options.gpu_mode!r}; expected one of {sorted(VALID_GPU_MODES)}"
        )

    if options.reasoning_effort and options.reasoning_effort not in VALID_REASONING_EFFORTS:
        raise ValueError(
            f"Invalid reasoning-effort {options.reasoning_effort!r}; expected one of {sorted(VALID_REASONING_EFFORTS)}"
        )

    idle_unload = (
        options.idle_unload_seconds
        if options.idle_unload_seconds is not None
        else preset.idle_unload_seconds
    )
    if idle_unload > 0 and options.idle_sleep_seconds > 0:
        raise ValueError("BASALT_IDLE_UNLOAD and BASALT_IDLE_SLEEP cannot both be non-zero")

    model_entry: dict[str, Any] = {
        "model": options.model_path,
        "alias": options.alias,
        "gpu": options.gpu,
        "vision": vision_mode,
        "video-max-tokens": options.video_max_tokens,
        "fit-max-tokens": options.fit_max_tokens,
    }
    if options.gpu_mode:
        model_entry["gpu-mode"] = options.gpu_mode
    if options.gpu_share:
        model_entry["gpu-share"] = options.gpu_share
    if options.parallel > 1:
        model_entry["parallel"] = options.parallel
    if idle_unload > 0:
        model_entry["idle-unload"] = idle_unload
    if options.idle_sleep_seconds > 0:
        model_entry["idle-sleep"] = options.idle_sleep_seconds
    if options.reasoning_effort:
        model_entry["reasoning-effort"] = options.reasoning_effort

    max_context = options.max_context if options.max_context is not None else preset.max_context
    vram_reserve = (
        options.vram_reserve_mib
        if options.vram_reserve_mib is not None
        else preset.vram_reserve_mib
    )
    prefill_cpu_share = (
        options.prefill_cpu_share
        if options.prefill_cpu_share is not None
        else preset.prefill_cpu_share
    )
    spec_window = options.spec_window if options.spec_window is not None else preset.spec_window
    conv_ram = (
        options.conversation_cache_mib
        if options.conversation_cache_mib is not None
        else preset.conversation_cache_mib
    )
    conv_disk = (
        options.conversation_cache_disk_mib
        if options.conversation_cache_disk_mib is not None
        else preset.conversation_cache_disk_mib
    )

    engine_block: dict[str, Any] = {
        "max-context": max_context,
        "kv": kv_mode,
        "spec": spec_window,
        "prefill-cpu-share": prefill_cpu_share,
        "vram-reserve-mib": vram_reserve,
        "conversation-cache-mib": conv_ram,
        "conversation-cache-disk-mib": conv_disk,
    }
    if options.ram_reserve_mib is not None:
        engine_block["ram-reserve-mib"] = options.ram_reserve_mib
    if options.expert_profile_path:
        if Path(options.expert_profile_path).is_file():
            engine_block["expert-profile"] = options.expert_profile_path
        if options.save_expert_profile:
            engine_block["expert-profile-save"] = options.expert_profile_path

    lazy_load = options.lazy_load if options.lazy_load is not None else preset.lazy_load
    server_block: dict[str, Any] = {
        "port": options.port,
        "allowed-host": list(options.allowed_hosts),
    }
    if lazy_load:
        server_block["lazy"] = True
    if options.cors_origins:
        server_block["cors-origin"] = list(options.cors_origins)

    config = {
        "version": 2,
        "models": [model_entry],
        "engine": engine_block,
        "server": server_block,
    }
    return preset, config
