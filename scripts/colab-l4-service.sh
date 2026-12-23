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
NODE_KEY_FILE="${COLAB_NODE_KEY_FILE:-${COLAB_DATA_DIR}/node_api_key.txt}"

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
BASALT_THINKING_MODE="${BASALT_THINKING_MODE:-off}"
BASALT_ROUTE_TOPK="${BASALT_ROUTE_TOPK:-}"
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
    perl -e 'alarm shift; exec @ARGV' "$((timeout_s + 30))" \
        bash -c 'printf "%s" "$1" | "${@:2}"' _ \
        "$(printf 'import base64,subprocess,sys\nopen("/tmp/qwen4_vm.sh","wb").write(base64.b64decode("%s"))\np=subprocess.Popen(["bash","/tmp/qwen4_vm.sh"],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True)\nfor line in p.stdout:\n  print(line,end="",flush=True)\nrc=p.wait()\nif rc!=0: sys.exit(rc)\n' "${b64}")" \
        "${COLAB_BIN}" ${COLAB_AUTH:+--auth "${COLAB_AUTH}"} --config "${COLAB_STATE_FILE}" exec -s "${session}" --timeout "${timeout_s}"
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
        local probe_out=""
        probe_out="$(printf 'print("SESSION_OK")\n' | colab_cmd exec -s "${session}" --timeout 45 2>/dev/null || true)"
        if [[ "${probe_out}" == *"SESSION_OK"* ]]; then
            echo "[colab-cpp] Reusing live Colab L4 session '${session}'"
            return
        fi
        echo "[colab-cpp] Kernel stale; restarting kernel on '${session}'..."
        colab_cmd restart-kernel -s "${session}" >/dev/null 2>&1 || true
        sleep 3
        probe_out="$(printf 'print("SESSION_OK")\n' | colab_cmd exec -s "${session}" --timeout 45 2>/dev/null || true)"
        if [[ "${probe_out}" == *"SESSION_OK"* ]]; then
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
    local drive_out=""
    drive_out="$(printf 'import os; print("DRIVE_OK" if os.path.isdir("%s/MyDrive") else "DRIVE_NO")\n' "${COLAB_DRIVE_MOUNTPOINT}" \
        | colab_cmd exec -s "${session}" --timeout 30 2>/dev/null || true)"
    if [[ "${drive_out}" == *"DRIVE_OK"* ]]; then
        echo "[colab-cpp] Google Drive already mounted on '${session}'"
        return
    fi
    echo "[colab-cpp] Mounting Google Drive on '${session}'..."
    local d_attempt=1
    while [[ "${d_attempt}" -le 3 ]]; do
        if colab_cmd drivemount -s "${session}" "${COLAB_DRIVE_MOUNTPOINT}"; then
            sleep 2
            drive_out="$(printf 'import os; print("DRIVE_OK" if os.path.isdir("%s/MyDrive") else "DRIVE_NO")\n' "${COLAB_DRIVE_MOUNTPOINT}" \
                | colab_cmd exec -s "${session}" --timeout 30 2>/dev/null || true)"
            if [[ "${drive_out}" == *"DRIVE_OK"* ]]; then
                return
            fi
        fi
        colab_cmd restart-kernel -s "${session}" >/dev/null 2>&1 || true
        sleep 3
        d_attempt=$((d_attempt + 1))
    done
    echo "[colab-cpp] WARNING: Google Drive mount skipped or requires interactive consent; continuing with local VM SSD." >&2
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

    require_tool jq

    if [[ "${build_engine}" == "true" ]]; then
        echo "[colab-cpp] Uploading full source (cpp/ + engine/) for single-binary build on '${session}'..."
        local eng_tar
        eng_tar="$(mktemp "${TMPDIR:-/tmp}/qwen4-full.XXXXXX")"
        COPYFILE_DISABLE=1 tar -czf "${eng_tar}" -C "${REPO_ROOT}" CMakeLists.txt cpp engine
        colab_cmd upload -s "${session}" "${eng_tar}" /tmp/qwen4-full.tar.gz
        rm -f "${eng_tar}"
    fi

    local vm_script
    vm_script="$(mktemp "${TMPDIR:-/tmp}/qwen4-vm-boot.XXXXXX")"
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
THINKING_MODE="${BASALT_THINKING_MODE}"
ROUTE_TOPK="${BASALT_ROUTE_TOPK}"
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

# 1. Extract CUDA 13.5 compat libs + single-binary qwen4-gateway (with embedded Basalt-Ada sm_89) from GHCR
if [[ ! -d /usr/local/cuda-13.5 || ! -x /opt/basalt/bin/qwen4-gateway ]]; then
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

DRIVE_BIN="\${DRIVE_ROOT}/bin/qwen4-gateway"
if [[ "\${USE_DRIVE}" == "true" && -x "\${DRIVE_BIN}" && "\${BUILD_ENGINE}" != "true" ]]; then
    mkdir -p /opt/basalt/bin
    if [[ ! -x /opt/basalt/bin/qwen4-gateway ]] || ! cmp -s "\${DRIVE_BIN}" /opt/basalt/bin/qwen4-gateway; then
        echo "[vm:\${SESSION_NAME}] Restoring single-binary qwen4-gateway from Google Drive..."
        cp -f "\${DRIVE_BIN}" /opt/basalt/bin/qwen4-gateway.new
        chmod +x /opt/basalt/bin/qwen4-gateway.new
        mv -f /opt/basalt/bin/qwen4-gateway.new /opt/basalt/bin/qwen4-gateway
    fi
fi

# 1b. Optional full from-source single-binary CUDA sm_89 compilation (QWEN4_EMBED_ENGINE=ON)
if [[ "\${BUILD_ENGINE}" == "true" && -f /tmp/qwen4-full.tar.gz ]]; then
    echo "[vm:\${SESSION_NAME}] Compiling unified single-binary qwen4-gateway (QWEN4_EMBED_ENGINE=ON, sm_89)..."
    rm -rf /tmp/qwen4-full-src && mkdir -p /tmp/qwen4-full-src
    tar -xzf /tmp/qwen4-full.tar.gz -C /tmp/qwen4-full-src 2>/dev/null || true
    if ! command -v ninja >/dev/null 2>&1 || ! command -v cmake >/dev/null 2>&1; then
        DEBIAN_FRONTEND=noninteractive apt-get update -qq
        DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends cmake ninja-build >/dev/null
    fi
    cmake -S /tmp/qwen4-full-src -B /tmp/qwen4-full-build -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DQWEN4_EMBED_ENGINE=ON \
        -DQWEN4_BUILD_TESTS=OFF \
        -DCMAKE_CUDA_ARCHITECTURES=89 \
        -DBASALT_MODELS=qwen4exp
    cmake --build /tmp/qwen4-full-build --target qwen4-gateway -j"\$(nproc)"
    install -m 0755 /tmp/qwen4-full-build/qwen4-gateway /opt/basalt/bin/qwen4-gateway.new
    strip --strip-unneeded /opt/basalt/bin/qwen4-gateway.new || true
    mv -f /opt/basalt/bin/qwen4-gateway.new /opt/basalt/bin/qwen4-gateway
    rm -f /opt/basalt/bin/basalt
    if [[ "\${USE_DRIVE}" == "true" && -d /content/drive/MyDrive ]]; then
        mkdir -p "\${DRIVE_ROOT}/bin"
        cp -f /opt/basalt/bin/qwen4-gateway "\${DRIVE_BIN}.tmp" && mv -f "\${DRIVE_BIN}.tmp" "\${DRIVE_BIN}"
    fi
    rm -rf /tmp/qwen4-full-src /tmp/qwen4-full-build /tmp/qwen4-full.tar.gz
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
        echo "[vm:\${SESSION_NAME}] Downloading official weights from Hugging Face and packing BASALTMF v2..."
        HF_WORK="/content/hf_build"
        mkdir -p "\${HF_WORK}/raw"
        python3 - "\${HF_WORK}" "\${MODEL_PACK}" <<'HFPY'
import os, subprocess, sys
work, out_pack = sys.argv[1], sys.argv[2]
raw_dir = os.path.join(work, "raw")
dflash_dir = os.path.join(work, "dflash2")
os.makedirs(raw_dir, exist_ok=True)
os.makedirs(dflash_dir, exist_ok=True)
from huggingface_hub import hf_hub_download, snapshot_download
print("[hf] Downloading Qwen4-35B-A3B Q4_K_M GGUF + BF16 mmproj...", flush=True)
gguf = hf_hub_download(
    repo_id="dealignai/Qwen4-35B-A3B-UNCENSORED-GGUF",
    filename="Qwen4-35B-A3B-Q4_K_M.gguf",
    local_dir=raw_dir,
)
mmproj = hf_hub_download(
    repo_id="dealignai/Qwen4-35B-A3B-UNCENSORED-GGUF",
    filename="mmproj-Qwen4-35B-A3B-BF16.gguf",
    local_dir=raw_dir,
)
print("[hf] Downloading DFlash2 drafter weights...", flush=True)
snapshot_download(
    repo_id="RadixArk/Qwen4-35B-A3B-Dflash2",
    local_dir=dflash_dir,
    allow_patterns=["*.json", "*.safetensors"],
)
tools_dir = os.path.join(work, "basalt_tools")
if not os.path.isdir(tools_dir):
    subprocess.run(["git", "clone", "--filter=blob:none", "https://github.com/KurrynDev13/Basalt-Ada.git", tools_dir], check=True)
    subprocess.run(["git", "-C", tools_dir, "checkout", "45fdef3656ee1d90ce37b7328897f4b2dfbc6b13"], check=True)
part_pack = out_pack + ".partial"
undo_dir = os.path.join(work, "undo")
if os.path.exists(part_pack):
    os.remove(part_pack)
print("[hf] Step 1/2: Packing Q4_K_M GGUF + BF16 vision/mmproj into BASALTMF v2...", flush=True)
subprocess.run([
    sys.executable, os.path.join(tools_dir, "tools", "convert", "convert.py"),
    "--gguf", gguf,
    "--mmproj", mmproj,
    "--compat-bf16",
    "--out", part_pack,
    "--name", "Qwen4-35B-A3B-Q4_K_M",
], check=True)
print("[hf] Step 2/2: Attaching DFlash2 drafter (dflash2/data)...", flush=True)
subprocess.run([
    sys.executable, os.path.join(tools_dir, "tools", "convert", "convert.py"),
    "--into", part_pack,
    "--dflash2", dflash_dir,
    "--undo-dir", undo_dir,
], check=True)
os.replace(part_pack, out_pack)
print("[hf] Packed:", out_pack, os.path.getsize(out_pack), flush=True)
HFPY
        rm -rf "\${HF_WORK}"
        DRIVE_STATUS="downloaded_from_huggingface"
    fi
fi

/opt/basalt/bin/qwen4-gateway inspect-pack "\${MODEL_PACK}" >/dev/null
echo "[vm:\${SESSION_NAME}] Verified BASALTMF v2 pack cleanly."

# 5. Write single upstream API key (0600) and start pure C++20 qwen4-gateway serve
umask 077
printf '%s\n' "\${API_KEY}" > "\${KEY_PATH}"
chmod 600 "\${KEY_PATH}"

REUSE_GW=0
if [[ -f "\${GW_PID_FILE}" ]] && kill -0 "\$(cat "\${GW_PID_FILE}")" 2>/dev/null; then
    HEALTH_BODY="\$(curl -fsS -m 5 "http://127.0.0.1:\${PORT}/health" 2>/dev/null || true)"
    if [[ "\${HEALTH_BODY}" == *'"loaded":true'* && "\${HEALTH_BODY}" == *"\"parallel_slots\":\${PARALLEL}"* ]]; then
        REUSE_GW=1
        echo "[vm:\${SESSION_NAME}] Reusing warm C++20 qwen4-gateway (PID \$(cat "\${GW_PID_FILE}"), parallel=\${PARALLEL})."
    fi
fi

if [[ "\${REUSE_GW}" != "1" ]]; then
    pkill -x qwen4-gateway || true
    pkill -x basalt || true
    sleep 1

    export LD_LIBRARY_PATH="/usr/local/cuda-13.5/compat:/usr/local/cuda-13.5/targets/x86_64-linux/lib:\${LD_LIBRARY_PATH:-}"
    export BASALT_MODEL_PATH="\${MODEL_PACK}"
    export BASALT_EXPERT_PROFILE="\${PROFILE_PATH}"
    export BASALT_CONVERSATION_CACHE_DIR="\${DATA_DIR}/conversations"
    export BASALT_MAX_CONTEXT="\${MAX_CONTEXT}"
    export BASALT_PARALLEL="\${PARALLEL}"
    export BASALT_REASONING_EFFORT="\${REASONING_EFFORT}"
    export BASALT_THINKING_MODE="\${THINKING_MODE}"
    if [[ -n "\${ROUTE_TOPK}" ]]; then
        export BASALT_ROUTE_TOPK="\${ROUTE_TOPK}"
    fi
    if [[ -n "\${KV_MODE}" ]]; then
        export BASALT_KV="\${KV_MODE}"
    elif [[ "\${PARALLEL}" -gt 1 ]]; then
        export BASALT_KV="int8"
    fi

    nohup /opt/basalt/bin/qwen4-gateway serve \
        --host 127.0.0.1 \
        --port "\${PORT}" \
        --model "\${MODEL_PACK}" \
        --preset l4-24g \
        --parallel "\${PARALLEL}" \
        --api-key-file "\${KEY_PATH}" \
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
printf 'ENDPOINT_JSON=%s\n' "\$(jq -cn \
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
    }')"
EOF

    echo "[colab-cpp] Deploying pure C++20 Anthropic upstream on Colab L4 '${session}'..."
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

    echo "======================================================================"
    echo "  Colab L4 Upstream Anthropic Node Ready: ${session}"
    echo "======================================================================"
    echo "  Anthropic Base URL : ${pub_url}"
    echo "  Upstream API Key   : ${NODE_KEY_FILE}"
    echo "  Model              : Qwen4-35B-A3B (parallel=${parallel}, ctx=${BASALT_MAX_CONTEXT})"
    echo "  Endpoint File      : ${ep_file}"
    echo "======================================================================"
}

run_watchdog() {
    local session="$1"
    local interval_s="$2"
    local retry_interval_s="$3"
    local parallel="$4"
    local kv_mode="$5"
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
                    deploy_cpp_node "${session}" "${key}" "${parallel}" "${kv_mode}" "${CF_TUNNEL_TOKEN}" "${CF_PUBLIC_URL}" "${COLAB_MOUNT_DRIVE}" "${COLAB_DRIVE_DIR}" "false"); then
                    fails=0
                    echo "[watchdog] $(date -u +%H:%M:%SZ) SUCCESS! '${session}' is LIVE."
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

Pure C++20 Zero-Python Colab L4 Upstream Anthropic Node + Cloudflare Tunnel:
  up [--session NAME] [--api-key KEY] [--parallel 1..8] [--kv MODE] [--build-engine] [--no-drive] [--tunnel-token TOK] [--public-url URL]
      Provision a Google Colab L4, run pure C++20 qwen4-gateway + Basalt-Ada sm_89 + Cloudflare Tunnel.

  watchdog [--session NAME] [--retry-interval 12] [--interval 60] [--parallel 1..8] [--kv MODE]
      Persistent keepalive & auto-recovery daemon: probes /health + sends kernel heartbeats, and
      automatically re-provisions Colab L4 if recycled.

  status
      Check live /v1/status for recorded Colab L4 endpoint(s).

  logs [--session NAME]
      Tail qwen4-gateway and cloudflared logs from the Colab L4 VM.

  down [--session NAME]
      Terminate the Colab L4 VM and remove its endpoint record.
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
                -h|--help) usage; exit 0 ;;
                *) echo "Unknown option: $1" >&2; exit 1 ;;
            esac
        done
        key="$(resolve_node_api_key "${cli_key}")"
        ensure_colab_session "${sess}"
        ensure_drive_mounted "${sess}" "${use_drv}"
        deploy_cpp_node "${sess}" "${key}" "${par}" "${kv}" "${cf_tok}" "${cf_url}" "${use_drv}" "${drv_dir}" "${build_eng}"
        ;;

    watchdog)
        sess="${COLAB_SESSION}"
        interval=60
        retry_interval=12
        par="${BASALT_PARALLEL}"
        kv="${BASALT_KV}"
        while [[ $# -gt 0 ]]; do
            case "$1" in
                --session) sess="$2"; shift 2 ;;
                --interval) interval="$2"; shift 2 ;;
                --retry-interval) retry_interval="$2"; shift 2 ;;
                --parallel) par="$2"; shift 2 ;;
                --kv) kv="$2"; shift 2 ;;
                -h|--help) usage; exit 0 ;;
                *) echo "Unknown option: $1" >&2; exit 1 ;;
            esac
        done
        run_watchdog "${sess}" "${interval}" "${retry_interval}" "${par}" "${kv}"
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
        sess="${COLAB_SESSION}"
        if [[ "${1:-}" == "--session" ]]; then sess="$2"; fi
        echo "[colab-cpp] Stopping ${sess}..."
        colab_cmd stop -s "${sess}" >/dev/null 2>&1 || true
        rm -f "${COLAB_ENDPOINTS_DIR}/${sess}.json"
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
