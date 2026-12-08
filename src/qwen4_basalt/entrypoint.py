from __future__ import annotations

import json
import os
from pathlib import Path
import shutil
import sys
from typing import Mapping, Sequence

from qwen4_basalt.config_builder import RenderOptions, _parse_bool, build_basalt_config
from qwen4_basalt.pack_manager import (
    DEFAULT_DFLASH2_REPO,
    DEFAULT_GGUF_FILE,
    DEFAULT_GGUF_REPO,
    DEFAULT_MMPROJ_FILE,
    PackBuildRequest,
    PackInspection,
    build_pack_from_huggingface,
    download_pack_from_url,
    inspect_basalt_pack,
)
from qwen4_basalt.presets import detect_hardware


def seed_expert_profile(
    target_profile: Path,
    bundled_profile: Path = Path("/opt/basalt/data/profiles/qwen4exp-40x256.prof"),
) -> bool:
    if target_profile.is_file():
        return False
    if not bundled_profile.is_file():
        return False
    target_profile.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(bundled_profile, target_profile)
    return True


def ensure_model_pack(
    model_path: Path,
    env: Mapping[str, str],
    basalt_root: Path = Path("/opt/basalt"),
) -> PackInspection:
    if model_path.is_file():
        return inspect_basalt_pack(model_path)

    pack_url = env.get("BASALT_PACK_URL", "").strip()
    if pack_url:
        print(f"[qwen4-ctl] downloading prebuilt .basalt pack from {pack_url} -> {model_path}", flush=True)
        return download_pack_from_url(pack_url, model_path)

    auto_download_raw = env.get("BASALT_AUTO_DOWNLOAD", "false").strip()
    auto_download = _parse_bool(auto_download_raw, "BASALT_AUTO_DOWNLOAD") if auto_download_raw else False
    if auto_download:
        request = PackBuildRequest(
            output_path=model_path,
            basalt_root=basalt_root,
            gguf_repo=env.get("BASALT_GGUF_REPO", DEFAULT_GGUF_REPO).strip() or DEFAULT_GGUF_REPO,
            gguf_filename=env.get("BASALT_GGUF_FILE", DEFAULT_GGUF_FILE).strip() or DEFAULT_GGUF_FILE,
            mmproj_filename=env.get("BASALT_MMPROJ_FILE", DEFAULT_MMPROJ_FILE).strip() or DEFAULT_MMPROJ_FILE,
            dflash2_repo=env.get("BASALT_DFLASH2_REPO", DEFAULT_DFLASH2_REPO).strip() or DEFAULT_DFLASH2_REPO,
            model_name=env.get("BASALT_MODEL_ALIAS", "Qwen4-35B-A3B").strip() or "Qwen4-35B-A3B",
            keep_sources=_parse_bool(env.get("BASALT_KEEP_SOURCES", "false"), "BASALT_KEEP_SOURCES"),
            hf_token=env.get("HF_TOKEN", "").strip() or None,
        )
        print(
            f"[qwen4-ctl] BASALT_AUTO_DOWNLOAD=true: building {model_path} from "
            f"{request.gguf_repo} ({request.gguf_filename} + {request.mmproj_filename}) + {request.dflash2_repo}",
            flush=True,
        )
        return build_pack_from_huggingface(request)

    raise FileNotFoundError(
        f"Model pack not found at {model_path}.\n"
        "Provide the pack using one of these methods:\n"
        "  1. Mount your models directory containing Qwen4-35B-A3B-Q4_K_M.basalt to /models\n"
        "  2. Run with -e BASALT_AUTO_DOWNLOAD=true to download and pack from Hugging Face automatically\n"
        "  3. Run `docker compose run --rm qwen4 qwen4-ctl build-pack` once before starting the server\n"
        "  4. Set -e BASALT_PACK_URL=https://.../Qwen4-35B-A3B-Q4_K_M.basalt"
    )


def prepare_api_key_args(
    env: Mapping[str, str],
    secret_dir: Path = Path("/tmp"),
) -> list[str]:
    explicit_file = env.get("BASALT_API_KEY_FILE", "").strip()
    if explicit_file:
        return ["--api-key-file", explicit_file]

    raw_key = env.get("BASALT_API_KEY", "").strip()
    if not raw_key:
        return []

    secret_dir.mkdir(parents=True, exist_ok=True)
    key_file = secret_dir / ".basalt_api_key"
    fd = os.open(str(key_file), os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as handle:
        handle.write(raw_key + "\n")
    return ["--api-key-file", str(key_file)]


def prepare_runtime(
    env: Mapping[str, str] | None = None,
    *,
    basalt_root: Path = Path("/opt/basalt"),
    config_path: Path = Path("/data/basalt_config.json"),
    extra_args: Sequence[str] = (),
) -> list[str]:
    source = os.environ if env is None else env
    options = RenderOptions.from_env(source)

    if options.expert_profile_path:
        seeded = seed_expert_profile(
            Path(options.expert_profile_path),
            basalt_root / "data" / "profiles" / "qwen4exp-40x256.prof",
        )
        if seeded:
            print(
                f"[qwen4-ctl] seeded calibrated hot-expert profile -> {options.expert_profile_path}",
                flush=True,
            )

    inspection = ensure_model_pack(Path(options.model_path), source, basalt_root=basalt_root)
    gib = inspection.file_bytes / (1024**3)
    print(
        f"[qwen4-ctl] verified pack {inspection.path.name} ({gib:.2f} GiB, arch={inspection.architecture}, "
        f"vision={inspection.has_vision}, dflash2={inspection.has_dflash2})",
        flush=True,
    )

    hardware = detect_hardware()
    use_existing = _parse_bool(
        source.get("BASALT_USE_EXISTING_CONFIG", "false"),
        "BASALT_USE_EXISTING_CONFIG",
    )
    if use_existing and config_path.is_file():
        print(f"[qwen4-ctl] keeping existing configuration at {config_path}", flush=True)
    else:
        preset, config = build_basalt_config(options, hardware)
        config_path.parent.mkdir(parents=True, exist_ok=True)
        config_path.write_text(json.dumps(config, indent=2) + "\n", encoding="utf-8")
        hw_desc = (
            f"{hardware.gpu_name} ({hardware.vram_mib} MiB VRAM, {hardware.system_ram_mib} MiB RAM)"
            if hardware is not None
            else "unprobed host"
        )
        print(
            f"[qwen4-ctl] hardware={hw_desc} -> preset={preset.name} "
            f"(ctx={config['engine']['max-context']}, kv={config['engine']['kv']}, "
            f"spec={config['engine']['spec']}, port={config['server']['port']})",
            flush=True,
        )

    host = source.get("BASALT_HOST", "0.0.0.0").strip() or "0.0.0.0"
    basalt_bin = basalt_root / "bin" / "basalt"
    argv = [
        str(basalt_bin),
        "serve",
        "--config",
        str(config_path),
        "--host",
        host,
        *prepare_api_key_args(source),
        *extra_args,
    ]
    return argv


def run_entrypoint(extra_args: Sequence[str] = ()) -> int:
    try:
        argv = prepare_runtime(extra_args=extra_args)
    except Exception as exc:
        print(f"[qwen4-ctl] startup check failed: {exc}", file=sys.stderr, flush=True)
        return 1
    os.execv(argv[0], argv)
    return 0
