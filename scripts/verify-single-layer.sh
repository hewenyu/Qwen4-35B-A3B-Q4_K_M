#!/usr/bin/env bash
set -euo pipefail

IMAGE_TAG="${1:-qwen4-basalt:sm89}"

echo "[verify] inspecting layer count for ${IMAGE_TAG}..."
LAYER_COUNT="$(docker image inspect "${IMAGE_TAG}" --format '{{len .RootFS.Layers}}')"
if [[ "${LAYER_COUNT}" != "1" ]]; then
    echo "[verify] FAIL: expected exactly 1 RootFS layer, got ${LAYER_COUNT}" >&2
    exit 1
fi
echo "[verify] PASS: RootFS layer count = ${LAYER_COUNT}"

ARCH="$(docker image inspect "${IMAGE_TAG}" --format '{{.Architecture}}')"
if [[ "${ARCH}" != "amd64" ]]; then
    echo "[verify] FAIL: expected amd64 architecture, got ${ARCH}" >&2
    exit 1
fi
echo "[verify] PASS: architecture = ${ARCH}"

DRIVER_CAPS="$(docker image inspect "${IMAGE_TAG}" --format '{{range .Config.Env}}{{println .}}{{end}}' | grep '^NVIDIA_DRIVER_CAPABILITIES=' || true)"
if [[ "${DRIVER_CAPS}" != *"compute"* || "${DRIVER_CAPS}" != *"utility"* ]]; then
    echo "[verify] FAIL: NVIDIA_DRIVER_CAPABILITIES must include 'compute' and 'utility', got '${DRIVER_CAPS}'" >&2
    exit 1
fi
echo "[verify] PASS: ${DRIVER_CAPS}"

REQUIRE_CUDA="$(docker image inspect "${IMAGE_TAG}" --format '{{range .Config.Env}}{{println .}}{{end}}' | grep '^NVIDIA_REQUIRE_CUDA=' || true)"
if [[ "${REQUIRE_CUDA}" != "NVIDIA_REQUIRE_CUDA=cuda>=13.0" ]]; then
    echo "[verify] FAIL: expected NVIDIA_REQUIRE_CUDA=cuda>=13.0 for GeForce/Tesla R580+ forward compat, got '${REQUIRE_CUDA}'" >&2
    exit 1
fi
echo "[verify] PASS: ${REQUIRE_CUDA}"

echo "[verify] running in-container single-binary C++20 zero-Python linkage, FFmpeg, profile, and gateway self-checks..."
docker run --rm --platform linux/amd64 --entrypoint /bin/sh "${IMAGE_TAG}" -euc '
    test -x /opt/basalt/bin/qwen4-gateway
    BIN_COUNT="$(find /opt/basalt/bin -maxdepth 1 -type f | wc -l | tr -d " ")"
    if [ "${BIN_COUNT}" != "1" ]; then
        echo "FAIL: expected strictly 1 executable in /opt/basalt/bin, got ${BIN_COUNT}:" >&2
        ls -la /opt/basalt/bin >&2
        exit 1
    fi
    test -f /opt/basalt/data/profiles/qwen4exp-40x256.prof
    test -d /usr/local/cuda/compat

    if command -v python3 >/dev/null 2>&1 || test -d /opt/basalt/.venv || test -d /opt/basalt/serve; then
        echo "FAIL: Python runtime or serve/ artifacts must not be present in zero-Python runtime image" >&2
        exit 1
    fi

    CHECK_LD="/usr/local/cuda/compat:/usr/local/cuda/lib64:/usr/local/cuda/targets/x86_64-linux/lib:${LD_LIBRARY_PATH:-}"
    if LD_LIBRARY_PATH="${CHECK_LD}" ldd /opt/basalt/bin/qwen4-gateway | grep -q "not found"; then
        echo "Missing shared libraries for /opt/basalt/bin/qwen4-gateway:" >&2
        LD_LIBRARY_PATH="${CHECK_LD}" ldd /opt/basalt/bin/qwen4-gateway >&2
        exit 1
    fi

    for lib in libavformat.so.60 libavcodec.so.60 libavutil.so.58 libswscale.so.7; do
        if ! ldconfig -p | grep -q "${lib}"; then
            echo "Missing FFmpeg shared library: ${lib}" >&2
            exit 1
        fi
    done

    /opt/basalt/bin/qwen4-gateway render-args --preset l4-24g >/tmp/l4.json
    /opt/basalt/bin/qwen4-gateway render-args --preset rtx4090-24g >/tmp/4090.json
    LD_LIBRARY_PATH="${CHECK_LD}" /opt/basalt/bin/qwen4-gateway --basalt-worker --help >/dev/null
'

echo "[verify] ALL CHECKS PASSED for zero-Python single-layer image ${IMAGE_TAG}"
