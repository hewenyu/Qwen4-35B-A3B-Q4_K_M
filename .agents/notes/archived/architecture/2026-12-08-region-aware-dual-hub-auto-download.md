# Agent Note: Region-aware ModelScope and Hugging Face dual-hub provisioning without extra SDK bloat

Status: implemented
Archived: 2026-12-21

## Problem

When `BASALT_AUTO_DOWNLOAD=true` is enabled on hosts inside Mainland China (domestic IDC clouds such as AutoDL, Alibaba Cloud, Tencent Cloud, or home broadband without international egress), direct connections to `huggingface.co` frequently time out or reset, whereas overseas hosts reach Hugging Face's Xet CDN at gigabit speeds and experience high cross-border latency to `modelscope.cn`. At the same time, `dealignai/Qwen4-35B-A3B-UNCENSORED-GGUF` is published on Hugging Face (`Qwen4-35B-A3B-Q4_K_M.gguf` + `mmproj-Qwen4-35B-A3B-BF16.gguf`) but absent from ModelScope, where the uncensored `qwen4exp` counterpart lives at `zonqio/Qwen4-35B-A3B-Uncen-GGUF` (`Qwen4-35B-A3B-Q4_K_M.gguf` + `mmproj-Qwen4-35B-A3B-f16.gguf`) alongside `RadixArk/Qwen4-35B-A3B-Dflash2`. Installing the `modelscope` Python SDK inside the container would add hundreds of megabytes of transitive dependencies to the `1.52 GiB` single-layer image.

## Decision

Add `BASALT_DOWNLOAD_SOURCE` (`auto` default, `huggingface`, or `modelscope`) to `qwen4_basalt.pack_manager`, `qwen4-ctl entrypoint`, and `qwen4-ctl build-pack --source`:

1. **Concurrent region and reachability probe (`resolve_download_hub`)**: In `auto` mode, run three bounded (`2.5 s`) concurrent probes: GeoIP country lookup (`cloudflare.com/cdn-cgi/trace` with `api.country.is` fallback), Hugging Face API reachability, and ModelScope API reachability, using container `TZ`/`LANG` (`Asia/Shanghai`, `zh_CN`) only as a tie-breaker when GeoIP is unreachable. Route `country == "CN"` (when ModelScope is reachable) or Hugging-Face-unreachable domestic networks to `modelscope`, and non-`CN` reachable networks to `huggingface`, with automatic cross-hub fallback if the primary hub fails before conversion and no custom repository overrides were pinned.
2. **Per-hub verified default artifacts (`HUB_SOURCE_DEFAULTS`)**: Default `huggingface` to `dealignai/Qwen4-35B-A3B-UNCENSORED-GGUF` (`Qwen4-35B-A3B-Q4_K_M.gguf` + `mmproj-Qwen4-35B-A3B-BF16.gguf`) + `RadixArk/Qwen4-35B-A3B-Dflash2`, and default `modelscope` to `zonqio/Qwen4-35B-A3B-Uncen-GGUF` (`Qwen4-35B-A3B-Q4_K_M.gguf` + `mmproj-Qwen4-35B-A3B-f16.gguf`) + `RadixArk/Qwen4-35B-A3B-Dflash2`, while honoring explicit `BASALT_GGUF_REPO`, `BASALT_GGUF_FILE`, `BASALT_MMPROJ_FILE`, and `BASALT_DFLASH2_REPO` overrides.
3. **Zero-dependency ModelScope HTTP Range + SHA-256 downloader**: Query ModelScope's `/api/v1/models/<repo>/repo/files` JSON manifest and stream files directly from `/models/<repo>/resolve/master/<path>` using Python `urllib.request` with `HTTP 206` `.part` resume, optional `MODELSCOPE_API_TOKEN` bearer authentication, and mandatory byte-length plus SHA-256 integrity verification.

## Alternatives considered

- **Bundling the `modelscope` Python package in `/opt/basalt/.venv`**: Pulls large transitive dependencies (`datasets`, `oss2`, `addict`, `simplejson`, framework shims) into the single-layer image when two REST endpoints (`repo/files` + `resolve/master`) suffice with full `HTTP 206` resume and SHA-256 verification.
- **Assuming identical repository IDs across Hugging Face and ModelScope**: Fails with `HTTP 404` in Mainland China because `dealignai/Qwen4-35B-A3B-UNCENSORED-GGUF` is not mirrored under `dealignai/` on ModelScope.
- **Detecting region solely from `TZ` or `LANG` environment variables**: Fails inside Docker containers (`FROM scratch`), where `TZ` and `LANG` default to unset/UTC even on physical servers located in Beijing, Shanghai, or Hangzhou.

## Consequences

`BASALT_AUTO_DOWNLOAD=true` and `qwen4-ctl build-pack` provision `.basalt` packs seamlessly in both Mainland China (via ModelScope) and global regions (via Hugging Face Xet) without manual mirror configuration and with zero increase in single-layer Docker image size (`1.52 GiB` uncompressed / `796.6 MiB` compressed).
