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
if [[ "${DRIVER_CAPS}" != *"video"* ]]; then
    echo "[verify] FAIL: NVIDIA_DRIVER_CAPABILITIES must include 'video', got '${DRIVER_CAPS}'" >&2
    exit 1
fi
echo "[verify] PASS: ${DRIVER_CAPS}"

echo "[verify] running in-container linkage, FFmpeg, profile, and control-plane self-checks..."
docker run --rm --platform linux/amd64 --entrypoint /bin/sh "${IMAGE_TAG}" -euc '
    test -x /opt/basalt/bin/basalt
    test -x /opt/basalt/bin/basalt-vision
    test -x /opt/basalt/.venv/bin/qwen4-ctl
    test -f /opt/basalt/data/profiles/qwen4exp-40x256.prof
    test -d /usr/local/cuda/compat

    CHECK_LD="/usr/local/cuda/compat:/usr/local/cuda/lib64:/usr/local/cuda/targets/x86_64-linux/lib:${LD_LIBRARY_PATH:-}"
    if LD_LIBRARY_PATH="${CHECK_LD}" ldd /opt/basalt/bin/basalt | grep -q "not found"; then
        echo "Missing shared libraries for /opt/basalt/bin/basalt:" >&2
        LD_LIBRARY_PATH="${CHECK_LD}" ldd /opt/basalt/bin/basalt >&2
        exit 1
    fi

    /opt/basalt/.venv/bin/python -c "
import ctypes
for lib in (\"libavformat.so.60\", \"libavcodec.so.60\", \"libavutil.so.58\", \"libswscale.so.7\"):
    ctypes.CDLL(lib)
print(\"FFmpeg shared libraries loaded cleanly\")
"
    /opt/basalt/.venv/bin/qwen4-ctl render-config --preset l4-24g --include-profile >/tmp/l4.json
    /opt/basalt/.venv/bin/qwen4-ctl render-config --preset rtx4090-24g --include-profile >/tmp/4090.json
'

echo "[verify] ALL CHECKS PASSED for single-layer image ${IMAGE_TAG}"
