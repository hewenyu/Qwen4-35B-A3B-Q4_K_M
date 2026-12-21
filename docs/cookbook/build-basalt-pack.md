# Verify and Package `Qwen4-35B-A3B-Q4_K_M.basalt`

`qwen4-gateway` reads `Qwen4-35B-A3B-Q4_K_M.basalt` (`37.36 GiB` `BASALTMF` v2 pack) directly—verifying its binary header, validating the `meta` SHA-256 digest, and loading `tokenizer/vocab.json` in memory without unpacking.

The pack bundles:

1. **Main MoE + `Q5_1` Engram weights**: `Qwen4-35B-A3B-Q4_K_M.gguf` (`34.88 GiB`)
2. **Vision + Video projector**: `mmproj-Qwen4-35B-A3B-BF16.gguf` (`871 MiB`)
3. **Lossless 8-step block-diffusion drafter**: `RadixArk/Qwen4-35B-A3B-Dflash2` (`515 MiB` `Q8_0` `dflash2/data`)

## Verify an existing `.basalt` pack with C++20 `qwen4-gateway`

Locally:

```sh
./build/qwen4-gateway inspect-pack ./models/Qwen4-35B-A3B-Q4_K_M.basalt
```

Or inside Docker:

```sh
docker compose run --rm qwen4 qwen4-gateway inspect-pack /models/Qwen4-35B-A3B-Q4_K_M.basalt
```

Expected fields in JSON output:

- `"version": 2`
- `"architecture": "qwen4exp"`
- `"has_vision": true`
- `"has_dflash2": true`
- `"has_tokenizer": true`

## Build an offline `all-in-one` single-layer Docker image

Once `./models/Qwen4-35B-A3B-Q4_K_M.basalt` is verified on disk, bake the pack into a single-layer offline image (`~39.5 GiB`, `RootFS.Layers == 1`):

```sh
make build-all-in-one
bash scripts/verify-single-layer.sh qwen4-basalt:sm89-all-in-one
```
