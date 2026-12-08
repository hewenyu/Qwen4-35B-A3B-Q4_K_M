# Build and Verify `Qwen4-35B-A3B-Q4_K_M.basalt`

This guide builds the `.basalt` v2 model pack combining:

1. **Main MoE + Engram weights**:
   - Global (`huggingface`): `dealignai/Qwen4-35B-A3B-UNCENSORED-GGUF` (`Qwen4-35B-A3B-Q4_K_M.gguf`, `34.88 GiB`)
   - Mainland China (`modelscope`): `zonqio/Qwen4-35B-A3B-Uncen-GGUF` (`Qwen4-35B-A3B-Q4_K_M.gguf`, `33.60 GiB`)
2. **Vision + Video projector**: `mmproj-Qwen4-35B-A3B-BF16.gguf` (`0.84 GiB`, Hugging Face) or `mmproj-Qwen4-35B-A3B-f16.gguf` (`0.84 GiB`, ModelScope)
3. **Lossless 8-step block-diffusion drafter**: `RadixArk/Qwen4-35B-A3B-Dflash2` (`model.safetensors`, packed as `515 MiB` `Q8_0` `dflash2` section on both hubs)

## Option A: Build inside Docker with one command

```sh
docker compose run --rm qwen4 qwen4-ctl build-pack \
  --source auto \
  --out /models/Qwen4-35B-A3B-Q4_K_M.basalt
```

`--source auto` (or `BASALT_DOWNLOAD_SOURCE=auto`) automatically detects Mainland China (`modelscope`) versus global regions (`huggingface` with `HF_XET_HIGH_PERFORMANCE=1`), streams conversion into `/models/Qwen4-35B-A3B-Q4_K_M.basalt`, attaches `DFlash2` in place, validates the `BASALTMF` v2 header and `meta` SHA-256 digest, and removes temporary staging files. Pass `--source modelscope` or `--source huggingface` to force a specific hub.

## Option B: Auto-build on first container boot

Set `BASALT_AUTO_DOWNLOAD=true` in `.env` (or `docker run -e BASALT_AUTO_DOWNLOAD=true ...`). When `/models/Qwen4-35B-A3B-Q4_K_M.basalt` is absent, `qwen4-ctl entrypoint` probes region and hub reachability (`BASALT_DOWNLOAD_SOURCE=auto` by default), downloads from ModelScope in Mainland China or Hugging Face globally, and starts `basalt serve`.

## Option C: Build an offline `all-in-one` single-layer Docker image

Once `./models/Qwen4-35B-A3B-Q4_K_M.basalt` exists on disk, you can bake the pack directly into a self-contained single-layer image (`~39.5 GiB`, 1 RootFS layer) for offline distribution across multiple RTX 4090 or L4 hosts:

```sh
make build-all-in-one
bash scripts/verify-single-layer.sh qwen4-basalt:sm89-all-in-one
```

## Verify an existing `.basalt` file

```sh
docker compose run --rm qwen4 qwen4-ctl inspect-pack /models/Qwen4-35B-A3B-Q4_K_M.basalt
```

Expected fields in the JSON output:

- `"version": 2`
- `"architecture": "qwen4exp"`
- `"has_vision": true`
- `"has_dflash2": true`
