from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import sys
import time
from typing import Any, Sequence
import urllib.error
import urllib.request

from qwen4_basalt.config_builder import RenderOptions, build_basalt_config
from qwen4_basalt.entrypoint import run_entrypoint
from qwen4_basalt.pack_manager import (
    DEFAULT_MODEL_NAME,
    PackBuildRequest,
    PackValidationError,
    build_pack,
    inspect_basalt_pack,
    normalize_download_source,
)
from qwen4_basalt.presets import PRESET_REGISTRY, detect_hardware


def _http_json(
    url: str,
    *,
    method: str = "GET",
    payload: dict[str, Any] | None = None,
    headers: dict[str, str] | None = None,
    timeout: float = 120.0,
) -> tuple[int, Any]:
    req_headers = {"Accept": "application/json"}
    if headers:
        req_headers.update(headers)
    body = None
    if payload is not None:
        body = json.dumps(payload).encode("utf-8")
        req_headers["Content-Type"] = "application/json"

    req = urllib.request.Request(url, data=body, headers=req_headers, method=method)
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        raw = resp.read().decode("utf-8")
        return resp.status, json.loads(raw) if raw.strip() else {}


def _cmd_render_config(args: argparse.Namespace) -> int:
    options = RenderOptions.from_env()
    if args.preset:
        options = RenderOptions(**{**options.__dict__, "preset_name": args.preset})
    if args.model_path:
        options = RenderOptions(**{**options.__dict__, "model_path": args.model_path})
    if args.port:
        options = RenderOptions(**{**options.__dict__, "port": args.port})
    if args.profile_path is not None:
        prof = None if args.profile_path.lower() in {"off", "none", ""} else args.profile_path
        options = RenderOptions(**{**options.__dict__, "expert_profile_path": prof})

    hw = detect_hardware() if options.preset_name == "auto" else None
    _, config = build_basalt_config(options, hw)
    if args.include_profile and options.expert_profile_path:
        config["engine"]["expert-profile"] = options.expert_profile_path

    rendered = json.dumps(config, indent=2) + "\n"
    if args.out:
        out_path = Path(args.out)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(rendered, encoding="utf-8")
    else:
        sys.stdout.write(rendered)
    return 0


def _cmd_inspect_pack(args: argparse.Namespace) -> int:
    try:
        info = inspect_basalt_pack(Path(args.pack), verify_meta_hash=not args.skip_hash)
    except PackValidationError as exc:
        print(f"INVALID: {exc}", file=sys.stderr)
        return 1

    summary = {
        "path": str(info.path),
        "version": info.version,
        "size_gib": round(info.file_bytes / (1024**3), 3),
        "architecture": info.architecture,
        "model_name": info.model_name,
        "has_vision": info.has_vision,
        "has_dflash2": info.has_dflash2,
        "has_mtp": info.has_mtp,
        "sections": [
            {"name": s.name, "offset": s.offset, "size_mib": round(s.size / (1024**2), 2)}
            for s in info.sections
        ],
    }
    print(json.dumps(summary, indent=2))
    return 0


def _cmd_build_pack(args: argparse.Namespace) -> int:
    source = normalize_download_source(
        args.source if args.source is not None else os.environ.get("BASALT_DOWNLOAD_SOURCE", "auto")
    )
    req = PackBuildRequest(
        output_path=Path(args.out),
        basalt_root=Path(args.basalt_root),
        download_source=source,
        gguf_repo=args.gguf_repo,
        gguf_filename=args.gguf_file,
        mmproj_filename=args.mmproj_file,
        dflash2_repo=args.dflash2_repo,
        model_name=args.name,
        staging_dir=Path(args.staging_dir) if args.staging_dir else None,
        keep_sources=args.keep_sources,
        compat_bf16=not args.no_compat_bf16,
        hf_token=os.environ.get("HF_TOKEN", "").strip() or None,
        ms_token=os.environ.get("MODELSCOPE_API_TOKEN", "").strip() or None,
    )
    info = build_pack(req)
    print(
        f"Built {info.path} ({info.file_bytes / (1024**3):.2f} GiB, "
        f"sections={len(info.sections)}, vision={info.has_vision}, dflash2={info.has_dflash2})"
    )
    return 0


def _cmd_smoke_test(args: argparse.Namespace) -> int:
    base = args.url.rstrip("/")
    headers: dict[str, str] = {}
    if args.api_key:
        headers["Authorization"] = f"Bearer {args.api_key}"
        headers["x-api-key"] = args.api_key

    try:
        status, health = _http_json(f"{base}/health", headers=headers, timeout=15.0)
        print(f"[1/4] GET /health -> {status}: {json.dumps(health)}")

        status, models = _http_json(f"{base}/v1/models", headers=headers, timeout=15.0)
        model_ids = [m.get("id") for m in models.get("data", [])]
        model_id = model_ids[0] if model_ids else "Qwen4-35B-A3B"
        print(f"[2/4] GET /v1/models -> {status}: models={model_ids}")

        t0 = time.monotonic()
        status, chat = _http_json(
            f"{base}/v1/chat/completions",
            method="POST",
            headers=headers,
            timeout=args.timeout,
            payload={
                "model": model_id,
                "messages": [{"role": "user", "content": "Reply with the exact word READY."}],
                "max_tokens": 32,
                "temperature": 0.0,
            },
        )
        dt_openai = time.monotonic() - t0
        reply_text = chat["choices"][0]["message"]["content"].strip()
        print(f"[3/4] POST /v1/chat/completions -> {status} ({dt_openai:.2f}s): {reply_text!r}")

        t1 = time.monotonic()
        status, anth = _http_json(
            f"{base}/v1/messages",
            method="POST",
            headers={**headers, "anthropic-version": "2023-06-01"},
            timeout=args.timeout,
            payload={
                "model": model_id,
                "max_tokens": 32,
                "messages": [{"role": "user", "content": "Compute 19 * 23 and answer with the number only."}],
            },
        )
        dt_anth = time.monotonic() - t1
        blocks = [b.get("text", "") for b in anth.get("content", []) if b.get("type") == "text"]
        print(f"[4/4] POST /v1/messages -> {status} ({dt_anth:.2f}s): {' '.join(blocks).strip()!r}")
    except (urllib.error.URLError, KeyError, ValueError) as exc:
        print(f"Smoke test failed: {exc}", file=sys.stderr)
        return 1
    return 0


def _cmd_unload(args: argparse.Namespace) -> int:
    base = args.url.rstrip("/")
    headers: dict[str, str] = {}
    if args.api_key:
        headers["Authorization"] = f"Bearer {args.api_key}"
    try:
        status, body = _http_json(f"{base}/v1/unload", method="POST", payload={}, headers=headers, timeout=30.0)
        print(f"POST /v1/unload -> {status}: {json.dumps(body)}")
        return 0
    except urllib.error.URLError as exc:
        print(f"Unload failed: {exc}", file=sys.stderr)
        return 1


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="qwen4-ctl",
        description="Hardware-aware configuration, .basalt pack manager, and Docker launcher for Qwen4-35B-A3B",
    )
    sub = parser.add_subparsers(dest="command", required=True)

    render_p = sub.add_parser("render-config", help="Render a Basalt v2 configuration JSON")
    render_p.add_argument("--preset", choices=["auto", *sorted(PRESET_REGISTRY)], help="Hardware preset override")
    render_p.add_argument("--model-path", help="Override .basalt model file path")
    render_p.add_argument("--port", type=int, help="Override HTTP listen port")
    render_p.add_argument("--profile-path", help="Override expert profile path ('off' to disable)")
    render_p.add_argument("--include-profile", action="store_true", help="Always emit expert-profile even before seeding")
    render_p.add_argument("--out", help="Output JSON file path (stdout if omitted)")
    render_p.set_defaults(func=_cmd_render_config)

    inspect_p = sub.add_parser("inspect-pack", help="Validate and inspect a .basalt v2 model file")
    inspect_p.add_argument("pack", help="Path to .basalt file")
    inspect_p.add_argument("--skip-hash", action="store_true", help="Skip SHA-256 check on meta section")
    inspect_p.set_defaults(func=_cmd_inspect_pack)

    build_p = sub.add_parser("build-pack", help="Download GGUF + mmproj + DFlash2 and build .basalt pack")
    build_p.add_argument("--out", default="/models/Qwen4-35B-A3B-Q4_K_M.basalt", help="Destination .basalt path")
    build_p.add_argument("--basalt-root", default="/opt/basalt", help="Basalt-Ada installation root")
    build_p.add_argument(
        "--source",
        choices=["auto", "huggingface", "modelscope", "hf", "ms"],
        default=None,
        help="Model hub source (auto detects Mainland China -> ModelScope vs global -> Hugging Face)",
    )
    build_p.add_argument("--gguf-repo", default=None)
    build_p.add_argument("--gguf-file", default=None)
    build_p.add_argument("--mmproj-file", default=None)
    build_p.add_argument("--dflash2-repo", default=None)
    build_p.add_argument("--name", default=DEFAULT_MODEL_NAME)
    build_p.add_argument("--staging-dir", help="Optional persistent download directory")
    build_p.add_argument("--keep-sources", action="store_true", help="Keep downloaded GGUF and DFlash2 staging files")
    build_p.add_argument("--no-compat-bf16", action="store_true", help="Disable --compat-bf16 rounding")
    build_p.set_defaults(func=_cmd_build_pack)

    smoke_p = sub.add_parser("smoke-test", help="Verify OpenAI and Anthropic endpoints on a running server")
    smoke_p.add_argument("--url", default="http://127.0.0.1:18080")
    smoke_p.add_argument("--api-key", default="")
    smoke_p.add_argument("--timeout", type=float, default=180.0)
    smoke_p.set_defaults(func=_cmd_smoke_test)

    unload_p = sub.add_parser("unload", help="Unload model from GPU VRAM (POST /v1/unload)")
    unload_p.add_argument("--url", default="http://127.0.0.1:18080")
    unload_p.add_argument("--api-key", default="")
    unload_p.set_defaults(func=_cmd_unload)

    ep_p = sub.add_parser("entrypoint", help="Run container preflight and exec basalt serve")
    ep_p.add_argument("extra_args", nargs=argparse.REMAINDER, help="Extra arguments forwarded to basalt serve")

    return parser


def main(argv: Sequence[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.command == "entrypoint":
        extra = list(args.extra_args)
        if extra and extra[0] == "--":
            extra = extra[1:]
        return run_entrypoint(extra)
    return int(args.func(args))


if __name__ == "__main__":
    raise SystemExit(main())
