#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
if [[ -f "${REPO_ROOT}/.env" ]]; then
    set -a
    # shellcheck disable=SC1091
    source "${REPO_ROOT}/.env"
    set +a
fi

COLAB_BIN="${COLAB_BIN:-colab}"
COLAB_DATA_DIR="${COLAB_DATA_DIR:-${REPO_ROOT}/data/colab}"
COLAB_STATE_FILE="${COLAB_STATE_FILE:-${COLAB_DATA_DIR}/sessions.json}"
COLAB_ENDPOINTS_DIR="${COLAB_DATA_DIR}/endpoints"
POOL_STATE_FILE="${QWEN4_POOL_FILE:-${COLAB_DATA_DIR}/pool.json}"
KEYS_FILE="${QWEN4_KEYS_FILE:-${COLAB_DATA_DIR}/keys.json}"
NODE_KEY_FILE="${COLAB_NODE_KEY_FILE:-${COLAB_DATA_DIR}/node_api_key.txt}"
GATEWAY_BIN="${QWEN4_GATEWAY_BIN:-${REPO_ROOT}/build/qwen4-gateway}"

COLAB_SESSION="${COLAB_SESSION:-qwen4-l4-1}"
COLAB_GPU="${COLAB_GPU:-L4}"
COLAB_MAX_ASSIGN_ATTEMPTS="${COLAB_MAX_ASSIGN_ATTEMPTS:-12}"
COLAB_MOUNT_DRIVE="${COLAB_MOUNT_DRIVE:-true}"
COLAB_DRIVE_MOUNTPOINT="/content/drive"
COLAB_DRIVE_DIR="${COLAB_DRIVE_DIR:-/content/drive/MyDrive/Qwen4-35B-A3B-Q4_K_M}"

GHCR_REPO="${QWEN4_GHCR_REPO:-hewenyu/qwen4-35b-a3b-q4_k_m}"
GHCR_TAG="${QWEN4_GHCR_TAG:-sm89}"
BASALT_PORT="${BASALT_PORT:-18080}"
BASALT_MAX_CONTEXT="${BASALT_MAX_CONTEXT:-262144}"
BASALT_PARALLEL="${BASALT_PARALLEL:-1}"
BASALT_KV="${BASALT_KV:-}"
BASALT_REASONING_EFFORT="${BASALT_REASONING_EFFORT:-}"
BASALT_PACK_URL="${BASALT_PACK_URL:-}"
CF_TUNNEL_TOKEN="${CF_TUNNEL_TOKEN:-}"
CF_PUBLIC_URL="${CF_PUBLIC_URL:-}"

mkdir -p "${COLAB_DATA_DIR}" "${COLAB_ENDPOINTS_DIR}"
chmod 700 "${COLAB_DATA_DIR}"

require_tool() {
    if ! command -v "$1" >/dev/null 2>&1; then
        echo "[colab-cpp] ERROR: required tool '$1' not found in PATH." >&2
        exit 1
    fi
}

ensure_local_gateway() {
    if [[ ! -x "${GATEWAY_BIN}" ]]; then
        echo "[colab-cpp] Building local C++20 qwen4-gateway binary..."
        cmake -S "${REPO_ROOT}" -B "${REPO_ROOT}/build" -DCMAKE_BUILD_TYPE=Release >/dev/null
        cmake --build "${REPO_ROOT}/build" -j4 >/dev/null
    fi
}

colab_cmd() {
    if [[ -n "${COLAB_AUTH:-}" ]]; then
        "${COLAB_BIN}" --auth "${COLAB_AUTH}" --config "${COLAB_STATE_FILE}" "$@"
    else
        "${COLAB_BIN}" --config "${COLAB_STATE_FILE}" "$@"
    fi
}

colab_run_bash() {
    local session="$1"
    local bash_script_path="$2"
    local timeout_s="${3:-1800}"
    local b64
    b64="$(base64 < "${bash_script_path}" | tr -d '\r\n')"
    printf 'import base64,subprocess,sys\nopen("/tmp/qwen4_vm.sh","wb").write(base64.b64decode("%s"))\np=subprocess.Popen(["bash","/tmp/qwen4_vm.sh"],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True)\nfor line in p.stdout:\n  print(line,end="",flush=True)\nrc=p.wait()\nif rc!=0: sys.exit(rc)\n' "${b64}" \
        | colab_cmd exec -s "${session}" --timeout "${timeout_s}"
}

resolve_node_api_key() {
    local cli_key="${1:-}"
    if [[ -n "${cli_key}" ]]; then
        printf '%s\n' "${cli_key}" > "${NODE_KEY_FILE}"
        chmod 600 "${NODE_KEY_FILE}"
        printf '%s' "${cli_key}"
        return
    fi
    if [[ -n "${BASALT_API_KEY:-}" ]]; then
        printf '%s\n' "${BASALT_API_KEY}" > "${NODE_KEY_FILE}"
        chmod 600 "${NODE_KEY_FILE}"
        printf '%s' "${BASALT_API_KEY}"
        return
    fi
    if [[ -s "${NODE_KEY_FILE}" ]]; then
        local saved
        saved="$(head -n 1 "${NODE_KEY_FILE}" | tr -d '\r\n[:space:]')"
        if [[ -n "${saved}" ]]; then
            chmod 600 "${NODE_KEY_FILE}"
            printf '%s' "${saved}"
            return
        fi
    fi
    local generated="sk-ant-qwen4-$(openssl rand -hex 20)"
    printf '%s\n' "${generated}" > "${NODE_KEY_FILE}"
    chmod 600 "${NODE_KEY_FILE}"
    printf '%s' "${generated}"
}

ensure_colab_session() {
    local session="$1"
    require_tool "${COLAB_BIN}"

    if colab_cmd status -s "${session}" >/dev/null 2>&1; then
        if printf 'print("SESSION_OK")\n' | colab_cmd exec -s "${session}" --timeout 45 2>/dev/null | grep -q "SESSION_OK"; then
            echo "[colab-cpp] Reusing live Colab L4 session '${session}'"
            return
        fi
        echo "[colab-cpp] Kernel stale; restarting kernel on '${session}'..."
        colab_cmd restart-kernel -s "${session}" >/dev/null 2>&1 || true
        sleep 3
        if printf 'print("SESSION_OK")\n' | colab_cmd exec -s "${session}" --timeout 45 2>/dev/null | grep -q "SESSION_OK"; then
            return
        fi
        colab_cmd stop -s "${session}" >/dev/null 2>&1 || true
    fi

    local attempt=1
    while [[ "${attempt}" -le "${COLAB_MAX_ASSIGN_ATTEMPTS}" ]]; do
        echo "[colab-cpp] Provisioning Google Colab ${COLAB_GPU} session '${session}' (attempt ${attempt}/${COLAB_MAX_ASSIGN_ATTEMPTS})..."
        if COLAB_CLI_ASSIGN_RETRIES=0 colab_cmd new -s "${session}" --gpu "${COLAB_GPU}"; then
            sleep 2
            return
        fi
        if [[ "${attempt}" -lt "${COLAB_MAX_ASSIGN_ATTEMPTS}" ]]; then
            echo "[colab-cpp] Colab ${COLAB_GPU} pool busy; hopping zone in 4s..."
            sleep 4
        fi
        attempt=$((attempt + 1))
    done

    echo "[colab-cpp] ERROR: Colab ${COLAB_GPU} unavailable after ${COLAB_MAX_ASSIGN_ATTEMPTS} attempts." >&2
    exit 1
}

ensure_drive_mounted() {
    local session="$1"
    local want_drive="$2"
    if [[ "${want_drive}" != "true" ]]; then
        return
    fi
    if printf 'import os; print("DRIVE_OK" if os.path.isdir("%s/MyDrive") else "DRIVE_NO")\n' "${COLAB_DRIVE_MOUNTPOINT}" \
        | colab_cmd exec -s "${session}" --timeout 30 2>/dev/null | grep -q "DRIVE_OK"; then
        echo "[colab-cpp] Google Drive already mounted on '${session}'"
        return
    fi
    echo "[colab-cpp] Mounting Google Drive on '${session}'..."
    local d_attempt=1
    while [[ "${d_attempt}" -le 3 ]]; do
        if colab_cmd drivemount -s "${session}" "${COLAB_DRIVE_MOUNTPOINT}"; then
            sleep 2
            if printf 'import os; print("DRIVE_OK" if os.path.isdir("%s/MyDrive") else "DRIVE_NO")\n' "${COLAB_DRIVE_MOUNTPOINT}" \
                | colab_cmd exec -s "${session}" --timeout 30 2>/dev/null | grep -q "DRIVE_OK"; then
                return
            fi
        fi
        colab_cmd restart-kernel -s "${session}" >/dev/null 2>&1 || true
        sleep 3
        d_attempt=$((d_attempt + 1))
    done
    echo "[colab-cpp] WARNING: Google Drive mount skipped or requires interactive consent; continuing with local VM SSD." >&2
}

register_pool_backend() {
    local session="$1"
    local public_url="$2"
    local api_key="$3"
    local max_inflight="$4"
    require_tool jq

    local tmp
    tmp="$(mktemp)"
    if [[ -s "${POOL_STATE_FILE}" ]]; then
        jq --arg id "${session}" --arg url "${public_url}" --arg key "${api_key}" --argjson cap "${max_inflight}" '
            .version = 1
            | .backends = ((.backends // []) | map(select(.id != $id)) + [{
                id: $id,
                base_url: $url,
                api_key: $key,
                max_inflight: $cap,
                weight: 1
            }])
        ' "${POOL_STATE_FILE}" > "${tmp}"
    else
        jq -n --arg id "${session}" --arg url "${public_url}" --arg key "${api_key}" --argjson cap "${max_inflight}" '{
            version: 1,
            backends: [{
                id: $id,
                base_url: $url,
                api_key: $key,
                max_inflight: $cap,
                weight: 1
            }]
        }' > "${tmp}"
    fi
    chmod 600 "${tmp}"
    mv "${tmp}" "${POOL_STATE_FILE}"
}

hot_update_local_pool() {
    local pool_url="$1"
    local admin_key="$2"
    local session="$3"
    local public_url="$4"
    local api_key="$5"
    local max_inflight="$6"
    if [[ -z "${pool_url}" ]]; then
        return
    fi
    local payload
    payload="$(jq -n --arg id "${session}" --arg url "${public_url}" --arg key "${api_key}" --argjson cap "${max_inflight}" \
        '{id: $id, base_url: $url, api_key: $key, max_inflight: $cap, weight: 1}')"
    curl -fsS -m 5 -X POST "${pool_url%/}/v1/admin/backends" \
        -H "Content-Type: application/json" \
        -H "x-api-key: ${admin_key}" \
        -d "${payload}" >/dev/null 2>&1 || true
}

deploy_cpp_node() {
    local session="$1"
    local api_key="$2"
    local parallel="$3"
    local kv_mode="$4"
    local tunnel_token="$5"
    local public_url_override="$6"
    local use_drive="$7"
    local drive_dir="$8"
    local build_engine="${9:-false}"
    local pool_notify_url="${10:-}"

    require_tool jq
    local cpp_tar_b64
    cpp_tar_b64="$(COPYFILE_DISABLE=1 tar -czf - -C "${REPO_ROOT}" CMakeLists.txt cpp engine/include engine/src/program/tokenizer | base64 | tr -d '\r\n')"

    if [[ "${build_engine}" == "true" ]]; then
        echo "[colab-cpp] Uploading full vendored C++/CUDA engine/ source to '${session}'..."
        local eng_tar
        eng_tar="$(mktemp "${TMPDIR:-/tmp}/qwen4-engine.XXXXXX.tar.gz")"
        COPYFILE_DISABLE=1 tar -czf "${eng_tar}" -C "${REPO_ROOT}" engine
        colab_cmd upload -s "${session}" "${eng_tar}" /tmp/qwen4-engine.tar.gz
        rm -f "${eng_tar}"
    fi

    local vm_script
    vm_script="$(mktemp "${TMPDIR:-/tmp}/qwen4-vm-boot.XXXXXX.sh")"
    trap 'rm -f "${vm_script}"' RETURN

    cat > "${vm_script}" <<EOF
#!/usr/bin/env bash
set -euo pipefail

SESSION_NAME="${session}"
GHCR_REPO="${GHCR_REPO}"
GHCR_TAG="${GHCR_TAG}"
PORT="${BASALT_PORT}"
MAX_CONTEXT="${BASALT_MAX_CONTEXT}"
PARALLEL="${parallel}"
KV_MODE="${kv_mode}"
REASONING_EFFORT="${BASALT_REASONING_EFFORT}"
PACK_URL="${BASALT_PACK_URL}"
API_KEY="${api_key}"
CF_TOKEN="${tunnel_token}"
PUBLIC_URL_OVERRIDE="${public_url_override}"
USE_DRIVE="${use_drive}"
DRIVE_ROOT="${drive_dir}"
BUILD_ENGINE="${build_engine}"

MODELS_DIR="/content/models"
DATA_DIR="/content/data"
LOG_DIR="\${DATA_DIR}/logs"
MODEL_PACK="\${MODELS_DIR}/Qwen4-35B-A3B-Q4_K_M.basalt"
PROFILE_PATH="\${DATA_DIR}/profiles/qwen4exp-40x256.prof"
KEY_PATH="\${DATA_DIR}/.basalt_api_key"
GW_PID_FILE="\${DATA_DIR}/qwen4-gateway.pid"
CF_PID_FILE="\${DATA_DIR}/cloudflared.pid"
GW_LOG="\${LOG_DIR}/qwen4-gateway.log"
CF_LOG="\${LOG_DIR}/cloudflared.log"

mkdir -p "\${MODELS_DIR}" "\${DATA_DIR}/profiles" "\${DATA_DIR}/conversations" "\${LOG_DIR}"
GPU_INFO="\$(nvidia-smi --query-gpu=name,memory.total,driver_version --format=csv,noheader)"
echo "[vm:\${SESSION_NAME}] GPU detected: \${GPU_INFO}"

# 1. Extract CUDA 13.5 compat libs + prebuilt C++/CUDA bin/basalt from single-layer GHCR image
if [[ ! -d /usr/local/cuda-13.5 || ! -x /opt/basalt/bin/basalt ]]; then
    echo "[vm:\${SESSION_NAME}] Extracting single-layer runtime from ghcr.io/\${GHCR_REPO}:\${GHCR_TAG}..."
    TOKEN="\$(curl -fsSL "https://ghcr.io/token?scope=repository:\${GHCR_REPO}:pull" | jq -r '.token')"
    MANIFEST="\$(curl -fsSL -H "Authorization: Bearer \${TOKEN}" \
        -H "Accept: application/vnd.oci.image.manifest.v1+json, application/vnd.docker.distribution.manifest.v2+json" \
        "https://ghcr.io/v2/\${GHCR_REPO}/manifests/\${GHCR_TAG}")"
    DIGEST="\$(printf '%s' "\${MANIFEST}" | jq -r '.layers[0].digest')"
    curl -fsSL -H "Authorization: Bearer \${TOKEN}" \
        "https://ghcr.io/v2/\${GHCR_REPO}/blobs/\${DIGEST}" \
        | tar -xzf - -C / opt/basalt/bin opt/basalt/data/profiles usr/local/cuda-13.5
    ln -sfn /usr/local/cuda-13.5 /usr/local/cuda
    printf '/usr/local/cuda-13.5/compat\n/usr/local/cuda-13.5/targets/x86_64-linux/lib\n' > /etc/ld.so.conf.d/00-basalt-cuda135.conf
    ldconfig
fi

# 1b. Optional full from-source CUDA sm_89 compilation of vendored engine/
if [[ "\${BUILD_ENGINE}" == "true" && -f /tmp/qwen4-engine.tar.gz ]]; then
    echo "[vm:\${SESSION_NAME}] Compiling vendored C++/CUDA engine/ (sm_89, qwen4exp) from source..."
    rm -rf /tmp/qwen4-engine-src && mkdir -p /tmp/qwen4-engine-src
    tar -xzf /tmp/qwen4-engine.tar.gz -C /tmp/qwen4-engine-src
    if ! command -v ninja >/dev/null 2>&1 || ! command -v cmake >/dev/null 2>&1; then
        DEBIAN_FRONTEND=noninteractive apt-get update -qq
        DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends cmake ninja-build >/dev/null
    fi
    cmake -S /tmp/qwen4-engine-src/engine -B /tmp/qwen4-engine-build -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_CUDA_ARCHITECTURES=89 \
        -DBASALT_MODELS=qwen4exp \
        -DBUILD_TESTING=OFF
    cmake --build /tmp/qwen4-engine-build -j"\$(nproc)"
    cp -f /tmp/qwen4-engine-src/engine/bin/basalt /opt/basalt/bin/basalt
    strip --strip-unneeded /opt/basalt/bin/basalt || true
    rm -rf /tmp/qwen4-engine-src /tmp/qwen4-engine-build /tmp/qwen4-engine.tar.gz
fi

# 2. Build pure C++20 qwen4-gateway directly from repo cpp/ source (~4s)
if [[ ! -x /opt/basalt/bin/qwen4-gateway || "\${BUILD_ENGINE}" == "true" ]]; then
    echo "[vm:\${SESSION_NAME}] Compiling pure C++20 qwen4-gateway on VM..."
    if ! dpkg -s libcurl4-openssl-dev >/dev/null 2>&1; then
        DEBIAN_FRONTEND=noninteractive apt-get update -qq
        DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends libcurl4-openssl-dev g++ >/dev/null
    fi
    rm -rf /tmp/qwen4-src && mkdir -p /tmp/qwen4-src
    printf '%s' "${cpp_tar_b64}" | base64 -d | tar -xzf - -C /tmp/qwen4-src
    g++ -O3 -std=c++20 -pthread -I/tmp/qwen4-src/cpp/include -I/tmp/qwen4-src/engine/include \
        /tmp/qwen4-src/cpp/src/json.cpp \
        /tmp/qwen4-src/cpp/src/sha256.cpp \
        /tmp/qwen4-src/cpp/src/basalt_pack.cpp \
        /tmp/qwen4-src/cpp/src/presets.cpp \
        /tmp/qwen4-src/cpp/src/qwen4_protocol.cpp \
        /tmp/qwen4-src/cpp/src/basalt_engine.cpp \
        /tmp/qwen4-src/cpp/src/key_store.cpp \
        /tmp/qwen4-src/cpp/src/pool_router.cpp \
        /tmp/qwen4-src/cpp/src/http_server.cpp \
        /tmp/qwen4-src/cpp/src/main.cpp \
        /tmp/qwen4-src/engine/src/program/tokenizer/bpe.cpp \
        /tmp/qwen4-src/engine/src/program/tokenizer/pretok_qwen35.cpp \
        /tmp/qwen4-src/engine/src/program/tokenizer/unicode_flags.cpp \
        -lcurl -o /opt/basalt/bin/qwen4-gateway
    strip --strip-unneeded /opt/basalt/bin/qwen4-gateway || true
    rm -rf /tmp/qwen4-src
    echo "[vm:\${SESSION_NAME}] Built /opt/basalt/bin/qwen4-gateway cleanly."
fi

# 3. Install cloudflared binary if absent
if [[ ! -x /usr/local/bin/cloudflared ]]; then
    curl -fsSL https://github.com/cloudflare/cloudflared/releases/latest/download/cloudflared-linux-amd64 \
        -o /usr/local/bin/cloudflared
    chmod +x /usr/local/bin/cloudflared
fi

# 4. Seed hot-expert profile & restore .basalt v2 model pack from Google Drive or BASALT_PACK_URL
DRIVE_MODELS="\${DRIVE_ROOT}/models"
DRIVE_PROFILES="\${DRIVE_ROOT}/profiles"
DRIVE_PACK="\${DRIVE_MODELS}/Qwen4-35B-A3B-Q4_K_M.basalt"
DRIVE_PROFILE="\${DRIVE_PROFILES}/qwen4exp-40x256.prof"
DRIVE_STATUS="disabled"

if [[ "\${USE_DRIVE}" == "true" && -d /content/drive/MyDrive ]]; then
    mkdir -p "\${DRIVE_MODELS}" "\${DRIVE_PROFILES}"
    if [[ ! -f "\${PROFILE_PATH}" && -f "\${DRIVE_PROFILE}" ]]; then
        cp -f "\${DRIVE_PROFILE}" "\${PROFILE_PATH}"
    fi
fi
if [[ ! -f "\${PROFILE_PATH}" && -f /opt/basalt/data/profiles/qwen4exp-40x256.prof ]]; then
    cp -f /opt/basalt/data/profiles/qwen4exp-40x256.prof "\${PROFILE_PATH}"
fi

if [[ ! -f "\${MODEL_PACK}" ]]; then
    if [[ "\${USE_DRIVE}" == "true" && -f "\${DRIVE_PACK}" ]]; then
        echo "[vm:\${SESSION_NAME}] Restoring verified .basalt pack from Google Drive -> local NVMe..."
        /opt/basalt/bin/qwen4-gateway inspect-pack "\${DRIVE_PACK}" >/dev/null
        cp "\${DRIVE_PACK}" "\${MODEL_PACK}.partial"
        mv -f "\${MODEL_PACK}.partial" "\${MODEL_PACK}"
        DRIVE_STATUS="restored_from_drive"
        echo "[vm:\${SESSION_NAME}] Prewarming PLE page cache in RAM..."
        dd if="\${MODEL_PACK}" of=/dev/null bs=16M skip=1152 status=none || true
    elif [[ -n "\${PACK_URL}" ]]; then
        echo "[vm:\${SESSION_NAME}] Downloading prebuilt .basalt pack from BASALT_PACK_URL..."
        curl -fL --retry 5 -C - "\${PACK_URL}" -o "\${MODEL_PACK}.partial"
        mv -f "\${MODEL_PACK}.partial" "\${MODEL_PACK}"
        DRIVE_STATUS="downloaded_from_url"
    else
        echo "[vm:\${SESSION_NAME}] ERROR: No .basalt pack found at \${MODEL_PACK} or \${DRIVE_PACK}." >&2
        echo "Place Qwen4-35B-A3B-Q4_K_M.basalt into Google Drive (\${DRIVE_MODELS}) or set BASALT_PACK_URL." >&2
        exit 1
    fi
fi

/opt/basalt/bin/qwen4-gateway inspect-pack "\${MODEL_PACK}" >/dev/null
echo "[vm:\${SESSION_NAME}] Verified BASALTMF v2 pack cleanly via C++20 inspector."

# 5. Write API key file (0600) and start pure C++20 qwen4-gateway serve
umask 077
printf '%s\n' "\${API_KEY}" > "\${KEY_PATH}"
chmod 600 "\${KEY_PATH}"

REUSE_GW=0
if [[ -f "\${GW_PID_FILE}" ]] && kill -0 "\$(cat "\${GW_PID_FILE}")" 2>/dev/null; then
    if curl -fsS -m 5 "http://127.0.0.1:\${PORT}/health" 2>/dev/null | grep -q '"loaded":true'; then
        REUSE_GW=1
        echo "[vm:\${SESSION_NAME}] Reusing warm C++20 qwen4-gateway (PID \$(cat "\${GW_PID_FILE}"))."
    fi
fi

if [[ "\${REUSE_GW}" != "1" ]]; then
    pkill -f '/opt/basalt/bin/qwen4-gateway serve' || true
    pkill -f '/opt/basalt/bin/basalt --serve' || true
    sleep 1

    export LD_LIBRARY_PATH="/usr/local/cuda-13.5/compat:/usr/local/cuda-13.5/targets/x86_64-linux/lib:\${LD_LIBRARY_PATH:-}"
    export BASALT_MODEL_PATH="\${MODEL_PACK}"
    export BASALT_EXPERT_PROFILE="\${PROFILE_PATH}"
    export BASALT_CONVERSATION_CACHE_DIR="\${DATA_DIR}/conversations"
    export BASALT_MAX_CONTEXT="\${MAX_CONTEXT}"
    export BASALT_PARALLEL="\${PARALLEL}"
    export BASALT_REASONING_EFFORT="\${REASONING_EFFORT}"
    if [[ -n "\${KV_MODE}" ]]; then
        export BASALT_KV="\${KV_MODE}"
    elif [[ "\${PARALLEL}" -gt 1 ]]; then
        export BASALT_KV="int8"
    fi

    nohup /opt/basalt/bin/qwen4-gateway serve \
        --host 127.0.0.1 \
        --port "\${PORT}" \
        --model "\${MODEL_PACK}" \
        --basalt-bin /opt/basalt/bin/basalt \
        --preset l4-24g \
        --parallel "\${PARALLEL}" \
        --keys-file "\${DATA_DIR}/keys.json" \
        --api-key-file "\${KEY_PATH}" \
        --admin-key "\${API_KEY}" \
        >"\${GW_LOG}" 2>&1 < /dev/null &
    echo "\$!" > "\${GW_PID_FILE}"

    echo "[vm:\${SESSION_NAME}] Waiting for C++20 qwen4-gateway + Basalt-Ada VRAM preload..."
    READY=0
    for i in \$(seq 1 150); do
        if curl -fsS "http://127.0.0.1:\${PORT}/health" 2>/dev/null | grep -q '"loaded":true'; then
            READY=1
            break
        fi
        if ! kill -0 "\$(cat "\${GW_PID_FILE}")" 2>/dev/null; then
            echo "[vm:\${SESSION_NAME}] ERROR: qwen4-gateway exited prematurely:" >&2
            tail -n 60 "\${GW_LOG}" >&2
            exit 1
        fi
        sleep 2
    done
    if [[ "\${READY}" != "1" ]]; then
        echo "[vm:\${SESSION_NAME}] ERROR: Timed out waiting for qwen4-gateway /health loaded=true" >&2
        tail -n 60 "\${GW_LOG}" >&2
        exit 1
    fi
fi

# 6. Start or reuse Cloudflare Tunnel
TUNNEL_URL=""
if [[ -f "\${CF_PID_FILE}" ]] && kill -0 "\$(cat "\${CF_PID_FILE}")" 2>/dev/null && [[ -f "\${CF_LOG}" ]]; then
    TUNNEL_URL="\$(grep -Eo 'https://[a-z0-9-]+\.trycloudflare\.com' "\${CF_LOG}" | tail -n 1 || true)"
fi

if [[ -z "\${TUNNEL_URL}" ]]; then
    pkill -f '/usr/local/bin/cloudflared tunnel' || true
    rm -f "\${CF_LOG}"
    if [[ -n "\${CF_TOKEN}" ]]; then
        nohup /usr/local/bin/cloudflared tunnel --no-autoupdate run --token "\${CF_TOKEN}" \
            >"\${CF_LOG}" 2>&1 < /dev/null &
        echo "\$!" > "\${CF_PID_FILE}"
        sleep 4
        TUNNEL_URL="\${PUBLIC_URL_OVERRIDE}"
    else
        nohup /usr/local/bin/cloudflared tunnel --no-autoupdate --url "http://127.0.0.1:\${PORT}" \
            >"\${CF_LOG}" 2>&1 < /dev/null &
        echo "\$!" > "\${CF_PID_FILE}"
        for i in \$(seq 1 45); do
            TUNNEL_URL="\$(grep -Eo 'https://[a-z0-9-]+\.trycloudflare\.com' "\${CF_LOG}" 2>/dev/null | tail -n 1 || true)"
            if [[ -n "\${TUNNEL_URL}" ]]; then
                break
            fi
            sleep 1
        done
    fi
fi

if [[ -z "\${TUNNEL_URL}" ]]; then
    echo "[vm:\${SESSION_NAME}] ERROR: Failed to obtain Cloudflare Tunnel URL" >&2
    cat "\${CF_LOG}" >&2
    exit 1
fi

GPU_MEM="\$(nvidia-smi --query-gpu=name,memory.used,memory.total,power.draw --format=csv,noheader)"
jq -n \
    --arg session "\${SESSION_NAME}" \
    --arg url "\${TUNNEL_URL%/}" \
    --arg gpu "\${GPU_MEM}" \
    --arg drive "\${DRIVE_STATUS}" \
    --argjson parallel "\${PARALLEL}" \
    --argjson ctx "\${MAX_CONTEXT}" \
    '{
        session: \$session,
        anthropic_base_url: \$url,
        model: "Qwen4-35B-A3B",
        runtime: "cpp20-zero-python",
        max_context: \$ctx,
        parallel_slots: \$parallel,
        gpu: \$gpu,
        drive_status: \$drive
    }' | sed 's/^/ENDPOINT_JSON=/' | tr -d '\n' | sed 's/ENDPOINT_JSON=/\nENDPOINT_JSON=/g'
echo ""
EOF

    echo "[colab-cpp] Deploying pure C++20 Anthropic gateway on Colab L4 '${session}'..."
    local deploy_out
    deploy_out="$(colab_run_bash "${session}" "${vm_script}" 2400 | tee /dev/stderr)"
    local ep_json
    ep_json="$(printf '%s\n' "${deploy_out}" | grep 'ENDPOINT_JSON=' | tail -n 1 | sed 's/.*ENDPOINT_JSON=//')"
    if [[ -z "${ep_json}" ]]; then
        echo "[colab-cpp] ERROR: Failed to parse ENDPOINT_JSON from VM output." >&2
        exit 1
    fi

    local ep_file="${COLAB_ENDPOINTS_DIR}/${session}.json"
    printf '%s\n' "${ep_json}" | jq --arg key "${api_key}" --arg ts "$(date -u +%Y-%m-%dT%H:%M:%SZ)" \
        '. + {api_key: $key, updated_at: $ts}' > "${ep_file}"
    chmod 600 "${ep_file}"

    local pub_url
    pub_url="$(jq -r '.anthropic_base_url' "${ep_file}")"
    local cap=$(( parallel * 2 ))
    if [[ "${cap}" -lt 2 ]]; then cap=2; fi
    register_pool_backend "${session}" "${pub_url}" "${api_key}" "${cap}"
    hot_update_local_pool "${pool_notify_url}" "${QWEN4_ADMIN_KEY:-${api_key}}" "${session}" "${pub_url}" "${api_key}" "${cap}"

    echo "======================================================================"
    echo "  Colab L4 Pure C++20 Anthropic Node Ready: ${session}"
    echo "======================================================================"
    echo "  Anthropic Base URL : ${pub_url}"
    echo "  Node API Key       : ${api_key}"
    echo "  Model              : Qwen4-35B-A3B (parallel=${parallel}, ctx=${BASALT_MAX_CONTEXT})"
    echo "  Registered in Pool : ${POOL_STATE_FILE}"
    echo "======================================================================"
}

run_watchdog() {
    local session="$1"
    local interval_s="$2"
    local retry_interval_s="$3"
    local parallel="$4"
    local kv_mode="$5"
    local pool_url="$6"
    local key
    key="$(resolve_node_api_key "")"
    local ep_file="${COLAB_ENDPOINTS_DIR}/${session}.json"
    local debug_log="${COLAB_DATA_DIR}/watchdog-debug.log"
    local fails=0

    echo "[watchdog] Starting persistent Colab L4 watchdog for '${session}' (retry=${retry_interval_s}s, keepalive=${interval_s}s)"
    while true; do
        local healthy=0
        local need_bootstrap=0
        if [[ -f "${ep_file}" ]]; then
            local url
            url="$(jq -r '.anthropic_base_url // ""' "${ep_file}")"
            if [[ -n "${url}" ]] && curl -fsS -m 10 "${url}/health" 2>/dev/null | grep -q '"loaded":true'; then
                healthy=1
                printf 'print("HB_OK")\n' | colab_cmd exec -s "${session}" --timeout 20 >/dev/null 2>&1 || true
            fi
        else
            need_bootstrap=1
        fi

        if [[ "${healthy}" == "1" ]]; then
            fails=0
            echo "[watchdog] $(date -u +%H:%M:%SZ) ${session} HEALTHY (next check in ${interval_s}s)"
            sleep "${interval_s}"
        else
            fails=$((fails + 1))
            if [[ "${need_bootstrap}" == "1" || "${fails}" -ge 2 ]]; then
                echo "[watchdog] $(date -u +%H:%M:%SZ) Attempt #${fails}: grabbing Colab ${COLAB_GPU} for '${session}'..."
                if (COLAB_MAX_ASSIGN_ATTEMPTS=1 ensure_colab_session "${session}" >>"${debug_log}" 2>&1 && \
                    ensure_drive_mounted "${session}" "${COLAB_MOUNT_DRIVE}" && \
                    deploy_cpp_node "${session}" "${key}" "${parallel}" "${kv_mode}" "${CF_TUNNEL_TOKEN}" "${CF_PUBLIC_URL}" "${COLAB_MOUNT_DRIVE}" "${COLAB_DRIVE_DIR}" "false" "${pool_url}"); then
                    fails=0
                    echo "[watchdog] $(date -u +%H:%M:%SZ) SUCCESS! '${session}' is LIVE and registered in pool."
                    sleep "${interval_s}"
                else
                    local reason
                    reason="$(grep -E 'ColabRequestError|SSLError|ERROR:' "${debug_log}" 2>/dev/null | tail -n 1 || echo '503 / unavailable')"
                    echo "[watchdog] $(date -u +%H:%M:%SZ) Attempt #${fails} failed (${reason}); retrying in ${retry_interval_s}s..."
                    sleep "${retry_interval_s}"
                fi
            else
                echo "[watchdog] $(date -u +%H:%M:%SZ) ${session} probe failed (${fails}/2); rechecking in ${retry_interval_s}s..."
                sleep "${retry_interval_s}"
            fi
        fi
    done
}

usage() {
    cat <<EOF
Usage: bash scripts/colab-l4-service.sh <command> [options]

Pure C++20 Zero-Python Colab L4 + Cloudflare Tunnel + Persistent Watchdog + Pool Manager:
  up [--session NAME] [--api-key KEY] [--parallel 1..8] [--kv MODE] [--build-engine] [--no-drive] [--tunnel-token TOK] [--public-url URL]
      Provision a Google Colab L4, run pure C++20 qwen4-gateway + Basalt-Ada sm_89 + Cloudflare Tunnel,
      and register it in ${POOL_STATE_FILE}. Pass --build-engine to compile vendored engine/ on VM from source.

  watchdog [--session NAME] [--interval 90] [--parallel 1..8] [--kv MODE] [--pool-url http://127.0.0.1:18080]
      Persistent keepalive & auto-recovery daemon: polls /health + sends kernel heartbeats, and
      automatically re-provisions Colab L4 + hot-updates the local pool router if Colab recycles the VM.

  pool-up [--count N] [--parallel 1..8] [--kv MODE]
      Provision N Colab L4 instances (qwen4-l4-1 .. qwen4-l4-N) and register all into ${POOL_STATE_FILE}.

  pool-start [--host 127.0.0.1] [--port 18080] [--admin-key KEY]
      Launch local C++20 multi-Colab Anthropic Pool Router & Key Issuer over all registered L4 backends.

  key-create [--label NAME] [--max-tokens N]
  key-list
  key-revoke <KEY_ID>
  status [--session NAME]
  logs [--session NAME]
  down [--session NAME | --all]
EOF
}

cmd="${1:-help}"
shift || true

case "${cmd}" in
    up)
        sess="${COLAB_SESSION}"
        cli_key=""
        par="${BASALT_PARALLEL}"
        kv="${BASALT_KV}"
        use_drv="${COLAB_MOUNT_DRIVE}"
        drv_dir="${COLAB_DRIVE_DIR}"
        cf_tok="${CF_TUNNEL_TOKEN}"
        cf_url="${CF_PUBLIC_URL}"
        build_eng="false"
        pool_url="http://127.0.0.1:${BASALT_PORT}"
        while [[ $# -gt 0 ]]; do
            case "$1" in
                --session) sess="$2"; shift 2 ;;
                --api-key) cli_key="$2"; shift 2 ;;
                --parallel) par="$2"; shift 2 ;;
                --kv) kv="$2"; shift 2 ;;
                --drive-dir) drv_dir="$2"; use_drv="true"; shift 2 ;;
                --no-drive) use_drv="false"; shift ;;
                --build-engine) build_eng="true"; shift ;;
                --tunnel-token) cf_tok="$2"; shift 2 ;;
                --public-url) cf_url="$2"; shift 2 ;;
                --pool-url) pool_url="$2"; shift 2 ;;
                -h|--help) usage; exit 0 ;;
                *) echo "Unknown option: $1" >&2; exit 1 ;;
            esac
        done
        key="$(resolve_node_api_key "${cli_key}")"
        ensure_colab_session "${sess}"
        ensure_drive_mounted "${sess}" "${use_drv}"
        deploy_cpp_node "${sess}" "${key}" "${par}" "${kv}" "${cf_tok}" "${cf_url}" "${use_drv}" "${drv_dir}" "${build_eng}" "${pool_url}"
        ;;

    watchdog)
        sess="${COLAB_SESSION}"
        interval=60
        retry_interval=12
        par="${BASALT_PARALLEL}"
        kv="${BASALT_KV}"
        pool_url="http://127.0.0.1:${BASALT_PORT}"
        while [[ $# -gt 0 ]]; do
            case "$1" in
                --session) sess="$2"; shift 2 ;;
                --interval) interval="$2"; shift 2 ;;
                --retry-interval) retry_interval="$2"; shift 2 ;;
                --parallel) par="$2"; shift 2 ;;
                --kv) kv="$2"; shift 2 ;;
                --pool-url) pool_url="$2"; shift 2 ;;
                -h|--help) usage; exit 0 ;;
                *) echo "Unknown option: $1" >&2; exit 1 ;;
            esac
        done
        run_watchdog "${sess}" "${interval}" "${retry_interval}" "${par}" "${kv}" "${pool_url}"
        ;;

    pool-up)
        count=2
        par="${BASALT_PARALLEL}"
        kv="${BASALT_KV}"
        while [[ $# -gt 0 ]]; do
            case "$1" in
                --count) count="$2"; shift 2 ;;
                --parallel) par="$2"; shift 2 ;;
                --kv) kv="$2"; shift 2 ;;
                *) echo "Unknown option: $1" >&2; exit 1 ;;
            esac
        done
        key="$(resolve_node_api_key "")"
        for idx in $(seq 1 "${count}"); do
            sess="qwen4-l4-${idx}"
            ensure_colab_session "${sess}"
            ensure_drive_mounted "${sess}" "${COLAB_MOUNT_DRIVE}"
            deploy_cpp_node "${sess}" "${key}" "${par}" "${kv}" "" "" "${COLAB_MOUNT_DRIVE}" "${COLAB_DRIVE_DIR}" "false" "http://127.0.0.1:${BASALT_PORT}"
        done
        echo "[colab-cpp] All ${count} Colab L4 nodes ready in ${POOL_STATE_FILE}."
        ;;

    pool-start)
        ensure_local_gateway
        host="127.0.0.1"
        port="${BASALT_PORT}"
        admin_key="${QWEN4_ADMIN_KEY:-$(resolve_node_api_key "")}"
        while [[ $# -gt 0 ]]; do
            case "$1" in
                --host) host="$2"; shift 2 ;;
                --port) port="$2"; shift 2 ;;
                --admin-key) admin_key="$2"; shift 2 ;;
                *) echo "Unknown option: $1" >&2; exit 1 ;;
            esac
        done
        exec "${GATEWAY_BIN}" pool \
            --host "${host}" \
            --port "${port}" \
            --pool-file "${POOL_STATE_FILE}" \
            --keys-file "${KEYS_FILE}" \
            --admin-key "${admin_key}"
        ;;

    key-create)
        ensure_local_gateway
        exec "${GATEWAY_BIN}" key create --keys-file "${KEYS_FILE}" "$@"
        ;;

    key-list)
        ensure_local_gateway
        exec "${GATEWAY_BIN}" key list --keys-file "${KEYS_FILE}"
        ;;

    key-revoke)
        ensure_local_gateway
        kid="${1:?Usage: key-revoke <KEY_ID>}"
        exec "${GATEWAY_BIN}" key revoke --keys-file "${KEYS_FILE}" --id "${kid}"
        ;;

    status)
        require_tool jq
        shopt -s nullglob
        files=("${COLAB_ENDPOINTS_DIR}"/*.json)
        if [[ ${#files[@]} -eq 0 ]]; then
            echo "[colab-cpp] No active Colab L4 endpoints recorded in ${COLAB_ENDPOINTS_DIR}."
            exit 0
        fi
        for f in "${files[@]}"; do
            sess="$(jq -r '.session' "${f}")"
            url="$(jq -r '.anthropic_base_url' "${f}")"
            key="$(jq -r '.api_key' "${f}")"
            echo "=== ${sess} (${url}) ==="
            curl -fsS -m 8 -H "x-api-key: ${key}" "${url}/v1/status" | jq . || echo "  UNREACHABLE"
        done
        ;;

    logs)
        sess="${COLAB_SESSION}"
        if [[ "${1:-}" == "--session" ]]; then sess="$2"; fi
        tmp_log="$(mktemp)"
        trap 'rm -f "${tmp_log}"' EXIT
        cat > "${tmp_log}" <<'EOF'
echo "=== qwen4-gateway.log ==="
tail -n 40 /content/data/logs/qwen4-gateway.log 2>/dev/null || echo "(missing)"
echo "=== cloudflared.log ==="
tail -n 20 /content/data/logs/cloudflared.log 2>/dev/null || echo "(missing)"
EOF
        colab_run_bash "${sess}" "${tmp_log}" 60
        ;;

    down|stop)
        if [[ "${1:-}" == "--all" ]]; then
            shopt -s nullglob
            for f in "${COLAB_ENDPOINTS_DIR}"/*.json; do
                s="$(jq -r '.session' "${f}")"
                echo "[colab-cpp] Stopping ${s}..."
                colab_cmd stop -s "${s}" >/dev/null 2>&1 || true
                rm -f "${f}"
            done
            rm -f "${POOL_STATE_FILE}"
        else
            sess="${COLAB_SESSION}"
            if [[ "${1:-}" == "--session" ]]; then sess="$2"; fi
            echo "[colab-cpp] Stopping ${sess}..."
            colab_cmd stop -s "${sess}" >/dev/null 2>&1 || true
            rm -f "${COLAB_ENDPOINTS_DIR}/${sess}.json"
            if [[ -s "${POOL_STATE_FILE}" ]]; then
                tmp="$(mktemp)"
                jq --arg id "${sess}" '.backends = ((.backends // []) | map(select(.id != $id)))' "${POOL_STATE_FILE}" > "${tmp}"
                mv "${tmp}" "${POOL_STATE_FILE}"
            fi
        fi
        ;;

    -h|--help|help)
        usage
        ;;

    *)
        echo "Unknown command: ${cmd}" >&2
        usage >&2
        exit 1
        ;;
esac
