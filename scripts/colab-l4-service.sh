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
API_KEY_FILE="${COLAB_API_KEY_FILE:-${COLAB_DATA_DIR}/api_key.txt}"
ENDPOINT_FILE="${COLAB_ENDPOINT_FILE:-${COLAB_DATA_DIR}/endpoint.json}"

COLAB_SESSION="${COLAB_SESSION:-qwen4-basalt-l4}"
COLAB_GPU="${COLAB_GPU:-L4}"
COLAB_MAX_ASSIGN_ATTEMPTS="${COLAB_MAX_ASSIGN_ATTEMPTS:-8}"
GHCR_REPO="${QWEN4_GHCR_REPO:-hewenyu/qwen4-35b-a3b-q4_k_m}"
GHCR_TAG="${QWEN4_GHCR_TAG:-sm89}"
BASALT_PORT="${BASALT_PORT:-18080}"
BASALT_MAX_CONTEXT="${BASALT_MAX_CONTEXT:-262144}"
BASALT_DOWNLOAD_SOURCE="${BASALT_DOWNLOAD_SOURCE:-auto}"
BASALT_REASONING_EFFORT="${BASALT_REASONING_EFFORT:-}"
CF_TUNNEL_TOKEN="${CF_TUNNEL_TOKEN:-}"
CF_PUBLIC_URL="${CF_PUBLIC_URL:-}"

mkdir -p "${COLAB_DATA_DIR}"
chmod 700 "${COLAB_DATA_DIR}"

colab_cmd() {
    if [[ -n "${COLAB_AUTH:-}" ]]; then
        "${COLAB_BIN}" --auth "${COLAB_AUTH}" --config "${COLAB_STATE_FILE}" "$@"
    else
        "${COLAB_BIN}" --config "${COLAB_STATE_FILE}" "$@"
    fi
}

usage() {
    cat <<EOF
Usage: bash scripts/colab-l4-service.sh <command> [options]

Commands:
  up [--api-key KEY] [--tunnel-token TOKEN] [--public-url URL]
      Allocate or reuse an isolated Google Colab NVIDIA L4 (24 GB) session,
      extract the prebuilt single-layer Basalt-Ada sm_89 runtime from GHCR,
      provision Qwen4-35B-A3B-Q4_K_M.basalt (256K context, 100% VRAM experts),
      enforce Bearer / x-api-key authentication, and expose an HTTPS Cloudflare Tunnel.

  status
      Show live GPU VRAM, engine health, public Cloudflare Tunnel URL, and API key.

  rotate-key [NEW_KEY | --random]
      Apply a new API key (from argument, edited ${API_KEY_FILE}, or --random)
      and reload basalt serve in place while keeping the existing tunnel URL alive.

  logs
      Show recent basalt serve and cloudflared logs from the Colab L4 VM.

  url
      Print the Google Colab browser notebook URL for the active session.

  down
      Terminate the '${COLAB_SESSION}' Colab session and stop compute-unit billing.

Key files (gitignored under data/colab/):
  API key file   : ${API_KEY_FILE}
  Endpoint card  : ${ENDPOINT_FILE}
  Session state  : ${COLAB_STATE_FILE}
EOF
}

resolve_or_create_api_key() {
    local cli_key="${1:-}"
    if [[ -n "${cli_key}" ]]; then
        printf '%s\n' "${cli_key}" > "${API_KEY_FILE}"
        chmod 600 "${API_KEY_FILE}"
        printf '%s' "${cli_key}"
        return
    fi
    if [[ -n "${BASALT_API_KEY:-}" ]]; then
        printf '%s\n' "${BASALT_API_KEY}" > "${API_KEY_FILE}"
        chmod 600 "${API_KEY_FILE}"
        printf '%s' "${BASALT_API_KEY}"
        return
    fi
    if [[ -s "${API_KEY_FILE}" ]]; then
        local saved
        saved="$(head -n 1 "${API_KEY_FILE}" | tr -d '\r\n[:space:]')"
        if [[ -n "${saved}" ]]; then
            chmod 600 "${API_KEY_FILE}"
            printf '%s' "${saved}"
            return
        fi
    fi
    local generated
    generated="$(python3 -c 'import secrets; print("sk-qwen4-" + secrets.token_urlsafe(24))')"
    printf '%s\n' "${generated}" > "${API_KEY_FILE}"
    chmod 600 "${API_KEY_FILE}"
    printf '%s' "${generated}"
}

ensure_colab_session() {
    if ! command -v "${COLAB_BIN}" >/dev/null 2>&1; then
        echo "[colab-l4] ERROR: '${COLAB_BIN}' CLI not found. Install with: uv tool install google-colab-cli" >&2
        exit 1
    fi

    if colab_cmd status -s "${COLAB_SESSION}" >/dev/null 2>&1; then
        if echo "print('SESSION_OK')" | colab_cmd exec -s "${COLAB_SESSION}" --timeout 45 2>/dev/null | grep -q "SESSION_OK"; then
            echo "[colab-l4] Reusing live Colab session '${COLAB_SESSION}'"
            sleep 2
            return
        fi
        echo "[colab-l4] Kernel connection stale; restarting kernel on existing VM '${COLAB_SESSION}'..."
        if colab_cmd restart-kernel -s "${COLAB_SESSION}" >/dev/null 2>&1; then
            sleep 3
            if echo "print('SESSION_OK')" | colab_cmd exec -s "${COLAB_SESSION}" --timeout 45 2>/dev/null | grep -q "SESSION_OK"; then
                echo "[colab-l4] Reattached to existing Colab VM '${COLAB_SESSION}'"
                sleep 2
                return
            fi
        fi
        echo "[colab-l4] Cleaning unreachable handle for '${COLAB_SESSION}'..."
        colab_cmd stop -s "${COLAB_SESSION}" >/dev/null 2>&1 || rm -f "${COLAB_STATE_FILE}"
    fi

    local attempt=1
    while [[ "${attempt}" -le "${COLAB_MAX_ASSIGN_ATTEMPTS}" ]]; do
        echo "[colab-l4] Provisioning Google Colab ${COLAB_GPU} session '${COLAB_SESSION}' (attempt ${attempt}/${COLAB_MAX_ASSIGN_ATTEMPTS})..."
        if COLAB_CLI_ASSIGN_RETRIES=1 COLAB_CLI_RETRY_BACKOFF=3 colab_cmd new -s "${COLAB_SESSION}" --gpu "${COLAB_GPU}"; then
            sleep 2
            return
        fi
        if [[ "${attempt}" -lt "${COLAB_MAX_ASSIGN_ATTEMPTS}" ]]; then
            echo "[colab-l4] Colab ${COLAB_GPU} zone temporarily busy (503); retrying with a fresh assignment UUID in 5s..."
            sleep 5
        fi
        attempt=$((attempt + 1))
    done

    echo "[colab-l4] ERROR: Google Colab ${COLAB_GPU} pool remained unavailable after ${COLAB_MAX_ASSIGN_ATTEMPTS} attempts." >&2
    exit 1
}

build_payload_b64() {
    local api_key="$1"
    local tunnel_token="$2"
    local public_url_override="$3"
    local restart_only="$4"
    local pkg_tar_b64
    pkg_tar_b64="$(COPYFILE_DISABLE=1 tar -czf - -C "${REPO_ROOT}/src" qwen4_basalt | base64 | tr -d '\r\n')"

    P_SESSION="${COLAB_SESSION}" \
    P_GHCR_REPO="${GHCR_REPO}" \
    P_GHCR_TAG="${GHCR_TAG}" \
    P_PORT="${BASALT_PORT}" \
    P_MAX_CTX="${BASALT_MAX_CONTEXT}" \
    P_DL_SOURCE="${BASALT_DOWNLOAD_SOURCE}" \
    P_EFFORT="${BASALT_REASONING_EFFORT}" \
    P_RESTART="${restart_only}" \
    P_API_KEY="${api_key}" \
    P_CF_TOKEN="${tunnel_token}" \
    P_PUBLIC_URL="${public_url_override}" \
    P_HF_TOKEN="${HF_TOKEN:-}" \
    P_MS_TOKEN="${MODELSCOPE_API_TOKEN:-}" \
    P_PKG_TAR_B64="${pkg_tar_b64}" \
    python3 - <<'PY'
import base64, json, os
payload = {
    "session": os.environ["P_SESSION"],
    "ghcr_repo": os.environ["P_GHCR_REPO"],
    "ghcr_tag": os.environ["P_GHCR_TAG"],
    "port": int(os.environ["P_PORT"]),
    "max_context": int(os.environ["P_MAX_CTX"]),
    "download_source": os.environ["P_DL_SOURCE"],
    "reasoning_effort": os.environ["P_EFFORT"],
    "restart_only": os.environ["P_RESTART"] == "true",
    "api_key": os.environ["P_API_KEY"],
    "cf_token": os.environ["P_CF_TOKEN"],
    "public_url_override": os.environ["P_PUBLIC_URL"],
    "hf_token": os.environ["P_HF_TOKEN"],
    "ms_token": os.environ["P_MS_TOKEN"],
    "pkg_tar_b64": os.environ["P_PKG_TAR_B64"],
}
print(base64.b64encode(json.dumps(payload).encode("utf-8")).decode("ascii"))
PY
}

deploy_on_vm() {
    local api_key="$1"
    local tunnel_token="$2"
    local public_url_override="$3"
    local restart_only="${4:-false}"

    local payload_b64
    payload_b64="$(build_payload_b64 "${api_key}" "${tunnel_token}" "${public_url_override}" "${restart_only}" | tr -d '\r\n')"

    local remote_script
    remote_script="$(mktemp "${TMPDIR:-/tmp}/colab-deploy.XXXXXX")"
    trap 'rm -f "${remote_script}"' RETURN

    cat > "${remote_script}" <<PY
import base64
import ctypes
import io
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tarfile
import threading
import time
import urllib.request

CFG = json.loads(base64.b64decode("${payload_b64}").decode("utf-8"))
GHCR_REPO = CFG["ghcr_repo"]
GHCR_TAG = CFG["ghcr_tag"]
PORT = int(CFG["port"])
MAX_CONTEXT = int(CFG["max_context"])
DOWNLOAD_SOURCE = CFG["download_source"]
REASONING_EFFORT = CFG["reasoning_effort"]
RESTART_ONLY = bool(CFG["restart_only"])
API_KEY = CFG["api_key"]
CF_TOKEN = CFG["cf_token"]
HF_TOKEN = CFG["hf_token"]
MS_TOKEN = CFG["ms_token"]
PUBLIC_URL_OVERRIDE = CFG["public_url_override"]
SESSION_NAME = CFG["session"]
PKG_TAR_B64 = CFG["pkg_tar_b64"]

MODELS_DIR = Path("/content/models")
DATA_DIR = Path("/content/data")
LOG_DIR = DATA_DIR / "logs"
MODEL_PACK = MODELS_DIR / "Qwen4-35B-A3B-Q4_K_M.basalt"
PROFILE_PATH = DATA_DIR / "profiles" / "qwen4exp-40x256.prof"
CONFIG_PATH = DATA_DIR / "basalt_config.json"
KEY_PATH = DATA_DIR / ".basalt_api_key"
SERVE_PID_FILE = DATA_DIR / "basalt-serve.pid"
TUNNEL_PID_FILE = DATA_DIR / "cloudflared.pid"
SERVE_LOG = LOG_DIR / "basalt-serve.log"
TUNNEL_LOG = LOG_DIR / "cloudflared.log"


def run_streaming(cmd: list[str], *, env: dict[str, str] | None = None, label: str = "cmd") -> None:
    stop_hb = threading.Event()

    def heartbeat() -> None:
        t0 = time.time()
        while not stop_hb.wait(12.0):
            print(f"[{label}] still running ({int(time.time() - t0)}s elapsed)...", flush=True)

    hb = threading.Thread(target=heartbeat, daemon=True)
    hb.start()
    try:
        proc = subprocess.Popen(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            bufsize=1,
            env=env,
        )
        assert proc.stdout is not None
        for line in proc.stdout:
            sys.stdout.write(line)
            sys.stdout.flush()
        rc = proc.wait()
        if rc != 0:
            raise RuntimeError(f"{label} exited with status {rc}")
    finally:
        stop_hb.set()


def pid_alive(pid_file: Path) -> int | None:
    if not pid_file.is_file():
        return None
    try:
        pid = int(pid_file.read_text(encoding="utf-8").strip())
        os.kill(pid, 0)
        return pid
    except (ValueError, OSError):
        return None


def stop_pid(pid_file: Path, pattern: str) -> None:
    pid = pid_alive(pid_file)
    if pid is not None:
        try:
            os.killpg(os.getpgid(pid), signal.SIGTERM)
        except OSError:
            try:
                os.kill(pid, signal.SIGTERM)
            except OSError:
                pass
        for _ in range(30):
            try:
                os.kill(pid, 0)
                time.sleep(0.25)
            except OSError:
                break
    subprocess.run(["pkill", "-f", pattern], check=False)
    pid_file.unlink(missing_ok=True)


MODELS_DIR.mkdir(parents=True, exist_ok=True)
LOG_DIR.mkdir(parents=True, exist_ok=True)
(DATA_DIR / "profiles").mkdir(parents=True, exist_ok=True)

gpu_check = subprocess.run(
    ["nvidia-smi", "--query-gpu=name,memory.total,driver_version", "--format=csv,noheader"],
    capture_output=True,
    text=True,
    check=True,
).stdout.strip()
print(f"[vm] GPU detected: {gpu_check}", flush=True)

if not Path("/opt/basalt/bin/basalt").is_file():
    print(f"[vm] Extracting single-layer runtime from ghcr.io/{GHCR_REPO}:{GHCR_TAG} ...", flush=True)
    tok_url = f"https://ghcr.io/token?scope=repository:{GHCR_REPO}:pull"
    token = json.loads(urllib.request.urlopen(tok_url, timeout=20).read().decode("utf-8"))["token"]
    m_req = urllib.request.Request(
        f"https://ghcr.io/v2/{GHCR_REPO}/manifests/{GHCR_TAG}",
        headers={
            "Authorization": f"Bearer {token}",
            "Accept": "application/vnd.oci.image.manifest.v1+json, application/vnd.docker.distribution.manifest.v2+json",
        },
    )
    manifest = json.loads(urllib.request.urlopen(m_req, timeout=20).read().decode("utf-8"))
    layers = manifest.get("layers") or []
    if len(layers) != 1:
        raise RuntimeError(f"Expected 1 single-layer blob, got {len(layers)}")
    digest = layers[0]["digest"]
    size_mib = int(layers[0].get("size") or 0) / (1024**2)
    print(f"[vm] Pulling 1-layer blob {digest[:19]} ({size_mib:.1f} MiB) -> /opt/basalt + /usr/local/cuda-13.5", flush=True)
    extract_cmd = (
        f"curl -fsSL -H 'Authorization: Bearer {token}' "
        f"'https://ghcr.io/v2/{GHCR_REPO}/blobs/{digest}' "
        "| tar -xzf - -C / opt/basalt usr/local/cuda-13.5"
    )
    run_streaming(["bash", "-c", extract_cmd], label="ghcr-extract")
    subprocess.run(["ln", "-sfn", "/usr/local/cuda-13.5", "/usr/local/cuda"], check=True)
    Path("/etc/ld.so.conf.d/00-basalt-cuda135.conf").write_text(
        "/usr/local/cuda-13.5/compat\n/usr/local/cuda-13.5/targets/x86_64-linux/lib\n",
        encoding="utf-8",
    )
    subprocess.run(["ldconfig"], check=True)
    print("[vm] Single-layer Basalt-Ada runtime extracted cleanly.", flush=True)

need_ffmpeg = False
try:
    ctypes.CDLL("libavformat.so.60")
    ctypes.CDLL("libavcodec.so.60")
except OSError:
    need_ffmpeg = True

if need_ffmpeg:
    print("[vm] Installing FFmpeg 6 shared libraries...", flush=True)
    run_streaming(
        [
            "bash",
            "-c",
            "DEBIAN_FRONTEND=noninteractive apt-get update -qq && "
            "DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends "
            "libavcodec60 libavformat60 libavutil58 libswscale7",
        ],
        label="apt-ffmpeg",
    )

if not Path("/usr/local/bin/cloudflared").is_file():
    print("[vm] Installing cloudflared...", flush=True)
    run_streaming(
        [
            "bash",
            "-c",
            "curl -fsSL https://github.com/cloudflare/cloudflared/releases/latest/download/cloudflared-linux-amd64 "
            "-o /usr/local/bin/cloudflared && chmod +x /usr/local/bin/cloudflared",
        ],
        label="cloudflared-install",
    )

venv_py = Path(sys.executable)
shutil.rmtree("/opt/basalt/.venv", ignore_errors=True)
purelib = "/opt/basalt/pylib"
Path(purelib).mkdir(parents=True, exist_ok=True)
check = subprocess.run(
    [str(venv_py), "-c", "import huggingface_hub, hf_xet, aiohttp, numpy"],
    capture_output=True,
    text=True,
)
if check.returncode != 0:
    print("[vm] Installing Python runtime packages into Colab Python...", flush=True)
    pip_cmd = [
        str(venv_py),
        "-m",
        "pip",
        "install",
        "-q",
        "--no-cache-dir",
        "-r",
        "/opt/basalt/requirements.txt",
        "huggingface_hub>=1.0.0",
        "hf-xet>=1.0.0",
    ]
    if subprocess.run([str(venv_py), "-m", "pip", "install", "--help"], capture_output=True, text=True).stdout.find("--break-system-packages") != -1:
        pip_cmd.insert(4, "--break-system-packages")
    run_streaming(pip_cmd, label="pip-deps")

with tarfile.open(fileobj=io.BytesIO(base64.b64decode(PKG_TAR_B64)), mode="r:gz") as tf:
    tf.extractall(purelib)

RUNTIME_ENV = {
    **os.environ,
    "PATH": f"/opt/basalt/.venv/bin:/opt/basalt/bin:/usr/local/cuda-13.5/bin:{os.environ.get('PATH', '')}",
    "LD_LIBRARY_PATH": (
        "/usr/local/cuda-13.5/compat:/usr/local/cuda-13.5/targets/x86_64-linux/lib:"
        f"{os.environ.get('LD_LIBRARY_PATH', '')}"
    ).rstrip(":"),
    "PYTHONPATH": f"{purelib}:{os.environ.get('PYTHONPATH', '')}".rstrip(":"),
    "HOME": str(DATA_DIR),
    "PYTHONUNBUFFERED": "1",
    "HF_XET_HIGH_PERFORMANCE": "1",
    "BASALT_MODEL_PATH": str(MODEL_PACK),
    "BASALT_EXPERT_PROFILE": str(PROFILE_PATH),
    "BASALT_PORT": str(PORT),
    "BASALT_MAX_CONTEXT": str(MAX_CONTEXT),
    "BASALT_DOWNLOAD_SOURCE": DOWNLOAD_SOURCE,
    "BASALT_AUTO_DOWNLOAD": "true",
    "BASALT_API_KEY": API_KEY,
}
if REASONING_EFFORT:
    RUNTIME_ENV["BASALT_REASONING_EFFORT"] = REASONING_EFFORT
if HF_TOKEN:
    RUNTIME_ENV["HF_TOKEN"] = HF_TOKEN
if MS_TOKEN:
    RUNTIME_ENV["MODELSCOPE_API_TOKEN"] = MS_TOKEN

if not PROFILE_PATH.is_file():
    bundled = Path("/opt/basalt/data/profiles/qwen4exp-40x256.prof")
    if bundled.is_file():
        shutil.copy2(bundled, PROFILE_PATH)
        print(f"[vm] Seeded calibrated hot-expert profile -> {PROFILE_PATH}", flush=True)

if not MODEL_PACK.is_file():
    print("[vm] Building Qwen4-35B-A3B-Q4_K_M.basalt (37.36 GiB) on Colab VM...", flush=True)
    run_streaming(
        [
            str(venv_py),
            "-m",
            "qwen4_basalt.cli",
            "build-pack",
            "--source",
            DOWNLOAD_SOURCE,
            "--out",
            str(MODEL_PACK),
        ],
        env=RUNTIME_ENV,
        label="build-pack",
    )
else:
    print(f"[vm] Reusing verified model pack at {MODEL_PACK}", flush=True)
    run_streaming(
        [str(venv_py), "-m", "qwen4_basalt.cli", "inspect-pack", str(MODEL_PACK)],
        env=RUNTIME_ENV,
        label="inspect-pack",
    )

fd = os.open(str(KEY_PATH), os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
with os.fdopen(fd, "w", encoding="utf-8") as kh:
    kh.write(API_KEY + "\n")

run_streaming(
    [
        str(venv_py),
        "-m",
        "qwen4_basalt.cli",
        "render-config",
        "--model-path",
        str(MODEL_PACK),
        "--port",
        str(PORT),
        "--profile-path",
        str(PROFILE_PATH),
        "--include-profile",
        "--out",
        str(CONFIG_PATH),
    ],
    env=RUNTIME_ENV,
    label="render-config",
)

stop_pid(SERVE_PID_FILE, "^/opt/basalt/bin/basalt serve")
print("[vm] Starting basalt serve (preloading 10,240 experts into L4 24GB VRAM)...", flush=True)
with SERVE_LOG.open("ab") as lf:
    serve_proc = subprocess.Popen(
        [
            "/opt/basalt/bin/basalt",
            "serve",
            "--python",
            str(venv_py),
            "--config",
            str(CONFIG_PATH),
            "--host",
            "127.0.0.1",
            "--api-key-file",
            str(KEY_PATH),
        ],
        stdin=subprocess.DEVNULL,
        stdout=lf,
        stderr=subprocess.STDOUT,
        cwd="/opt/basalt",
        env=RUNTIME_ENV,
        start_new_session=True,
        close_fds=True,
    )
SERVE_PID_FILE.write_text(f"{serve_proc.pid}\n", encoding="utf-8")

t0 = time.time()
while True:
    if serve_proc.poll() is not None:
        tail = SERVE_LOG.read_text(encoding="utf-8", errors="replace")[-3000:]
        raise RuntimeError(f"basalt serve exited prematurely:\n{tail}")
    try:
        req = urllib.request.Request(
            f"http://127.0.0.1:{PORT}/health",
            headers={"Authorization": f"Bearer {API_KEY}"},
        )
        with urllib.request.urlopen(req, timeout=5) as resp:
            health = json.loads(resp.read().decode("utf-8"))
        if health.get("loaded") is True:
            print(f"[vm] basalt serve READY & WARM in {time.time() - t0:.1f}s: {json.dumps(health)}", flush=True)
            break
        if int(time.time() - t0) % 10 == 0:
            print(f"[vm] loading weights into L4 VRAM ({int(time.time() - t0)}s): {json.dumps(health)}", flush=True)
    except Exception:
        if int(time.time() - t0) % 10 == 0 and int(time.time() - t0) > 0:
            print(f"[vm] waiting for HTTP listener ({int(time.time() - t0)}s)...", flush=True)
    if time.time() - t0 > 300:
        tail = SERVE_LOG.read_text(encoding="utf-8", errors="replace")[-3000:]
        raise TimeoutError(f"Timed out waiting for basalt serve preload:\n{tail}")
    time.sleep(2.0)

tunnel_url = ""
existing_tunnel_pid = pid_alive(TUNNEL_PID_FILE)
if RESTART_ONLY and existing_tunnel_pid is not None and TUNNEL_LOG.is_file():
    matches = re.findall(r"https://[a-z0-9-]+\.trycloudflare\.com", TUNNEL_LOG.read_text(encoding="utf-8", errors="replace"))
    if matches:
        tunnel_url = matches[-1]
    elif PUBLIC_URL_OVERRIDE:
        tunnel_url = PUBLIC_URL_OVERRIDE

if not tunnel_url:
    stop_pid(TUNNEL_PID_FILE, "^/usr/local/bin/cloudflared tunnel")
    TUNNEL_LOG.unlink(missing_ok=True)
    if CF_TOKEN:
        cf_cmd = ["/usr/local/bin/cloudflared", "tunnel", "--no-autoupdate", "run", "--token", CF_TOKEN]
    else:
        cf_cmd = ["/usr/local/bin/cloudflared", "tunnel", "--no-autoupdate", "--url", f"http://127.0.0.1:{PORT}"]
    print("[vm] Starting Cloudflare Tunnel...", flush=True)
    with TUNNEL_LOG.open("wb") as tf:
        cf_proc = subprocess.Popen(
            cf_cmd,
            stdin=subprocess.DEVNULL,
            stdout=tf,
            stderr=subprocess.STDOUT,
            env=RUNTIME_ENV,
            start_new_session=True,
            close_fds=True,
        )
    TUNNEL_PID_FILE.write_text(f"{cf_proc.pid}\n", encoding="utf-8")

    if CF_TOKEN:
        time.sleep(4.0)
        if cf_proc.poll() is not None:
            raise RuntimeError(TUNNEL_LOG.read_text(encoding="utf-8", errors="replace"))
        tunnel_url = PUBLIC_URL_OVERRIDE or "(configured in Cloudflare Zero Trust dashboard)"
    else:
        t_cf = time.time()
        while time.time() - t_cf < 60:
            if cf_proc.poll() is not None:
                raise RuntimeError(TUNNEL_LOG.read_text(encoding="utf-8", errors="replace"))
            if TUNNEL_LOG.is_file():
                text = TUNNEL_LOG.read_text(encoding="utf-8", errors="replace")
                matches = re.findall(r"https://[a-z0-9-]+\.trycloudflare\.com", text)
                if matches:
                    tunnel_url = matches[-1]
                    break
            time.sleep(1.0)
        if not tunnel_url:
            raise TimeoutError("Timed out waiting for trycloudflare.com URL")

gpu_mem = subprocess.run(
    ["nvidia-smi", "--query-gpu=name,memory.used,memory.total,power.draw", "--format=csv,noheader"],
    capture_output=True,
    text=True,
    check=True,
).stdout.strip()

result = {
    "session": SESSION_NAME,
    "public_url": tunnel_url.rstrip("/"),
    "openai_base_url": f"{tunnel_url.rstrip('/')}/v1" if tunnel_url.startswith("http") else "",
    "anthropic_base_url": tunnel_url.rstrip("/") if tunnel_url.startswith("http") else "",
    "model": "Qwen4-35B-A3B",
    "max_context": MAX_CONTEXT,
    "gpu": gpu_mem,
    "serve_pid": pid_alive(SERVE_PID_FILE),
    "tunnel_pid": pid_alive(TUNNEL_PID_FILE),
}
print("ENDPOINT_JSON=" + json.dumps(result), flush=True)
PY

    echo "[colab-l4] Running unified deployment on Colab VM '${COLAB_SESSION}'..."
    local deploy_out
    deploy_out="$(colab_cmd exec -s "${COLAB_SESSION}" --timeout 1800 -f "${remote_script}" | tee /dev/stderr)"

    local endpoint_json
    endpoint_json="$(printf '%s\n' "${deploy_out}" | grep '^ENDPOINT_JSON=' | tail -n 1 | sed 's/^ENDPOINT_JSON=//')"
    if [[ -z "${endpoint_json}" ]]; then
        echo "[colab-l4] ERROR: Failed to parse ENDPOINT_JSON from Colab deployment output" >&2
        exit 1
    fi

    ENDPOINT_JSON_IN="${endpoint_json}" API_KEY_IN="${api_key}" ENDPOINT_PATH_IN="${ENDPOINT_FILE}" python3 - <<'PY'
import json, os, time
from pathlib import Path

data = json.loads(os.environ["ENDPOINT_JSON_IN"])
data["api_key"] = os.environ["API_KEY_IN"]
data["updated_at"] = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
out = Path(os.environ["ENDPOINT_PATH_IN"])
fd = os.open(str(out), os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
with os.fdopen(fd, "w", encoding="utf-8") as fh:
    json.dump(data, fh, indent=2)
    fh.write("\n")
PY

    echo "[colab-l4] Deployment ready!"
    print_endpoint_card
}

print_endpoint_card() {
    if [[ ! -f "${ENDPOINT_FILE}" ]]; then
        echo "[colab-l4] No endpoint metadata recorded yet at ${ENDPOINT_FILE}"
        return
    fi
    ENDPOINT_PATH_IN="${ENDPOINT_FILE}" API_KEY_PATH_IN="${API_KEY_FILE}" python3 - <<'PY'
import json, os
data = json.loads(open(os.environ["ENDPOINT_PATH_IN"], encoding="utf-8").read())
pub = data.get("public_url", "")
oai = data.get("openai_base_url", "")
key = data.get("api_key", "")
model = data.get("model", "Qwen4-35B-A3B")
ctx = data.get("max_context", 262144)
gpu = data.get("gpu", "")

print("======================================================================")
print("  Qwen4-35B-A3B (Basalt-Ada sm_89 · Colab L4 24GB · 256K Context)")
print("======================================================================")
print(f"  GPU Status         : {gpu}")
print(f"  Public HTTPS URL   : {pub}")
print(f"  OpenAI Base URL    : {oai}")
print(f"  Anthropic Base URL : {pub}")
print(f"  Model ID           : {model} (max_context={ctx})")
print(f"  API Key            : {key}")
print(f"  Edit API Key File  : {os.environ['API_KEY_PATH_IN']}")
print("----------------------------------------------------------------------")
if oai:
    print("  Quick curl test:")
    print(f"    curl -sS {oai}/chat/completions \\")
    print("      -H 'Content-Type: application/json' \\")
    print(f"      -H 'Authorization: Bearer {key}' \\")
    print(f"      -d '{{\"model\":\"{model}\",\"messages\":[{{\"role\":\"user\",\"content\":\"你好，简短介绍一下你自己\"}}],\"max_tokens\":128}}'")
print("======================================================================")
PY
}

cmd="${1:-help}"
shift || true

case "${cmd}" in
    up)
        cli_api_key=""
        cli_tunnel_token="${CF_TUNNEL_TOKEN}"
        cli_public_url="${CF_PUBLIC_URL}"
        while [[ $# -gt 0 ]]; do
            case "$1" in
                --api-key)
                    cli_api_key="${2:?--api-key requires a value}"
                    shift 2
                    ;;
                --tunnel-token)
                    cli_tunnel_token="${2:?--tunnel-token requires a value}"
                    shift 2
                    ;;
                --public-url)
                    cli_public_url="${2:?--public-url requires a value}"
                    shift 2
                    ;;
                -h|--help)
                    usage
                    exit 0
                    ;;
                *)
                    echo "Unknown option for 'up': $1" >&2
                    usage >&2
                    exit 1
                    ;;
            esac
        done
        resolved_key="$(resolve_or_create_api_key "${cli_api_key}")"
        ensure_colab_session
        deploy_on_vm "${resolved_key}" "${cli_tunnel_token}" "${cli_public_url}" "false"
        ;;

    rotate-key)
        new_arg="${1:-}"
        if [[ "${new_arg}" == "--random" ]]; then
            rm -f "${API_KEY_FILE}"
            resolved_key="$(resolve_or_create_api_key "")"
        elif [[ -n "${new_arg}" ]]; then
            resolved_key="$(resolve_or_create_api_key "${new_arg}")"
        else
            resolved_key="$(resolve_or_create_api_key "")"
        fi
        ensure_colab_session
        deploy_on_vm "${resolved_key}" "${CF_TUNNEL_TOKEN}" "${CF_PUBLIC_URL}" "true"
        ;;

    status)
        if [[ -f "${ENDPOINT_FILE}" ]]; then
            ENDPOINT_PATH_IN="${ENDPOINT_FILE}" python3 - <<'PY'
import json, os, urllib.request
data = json.loads(open(os.environ["ENDPOINT_PATH_IN"], encoding="utf-8").read())
pub = data.get("public_url", "")
key = data.get("api_key", "")
if pub.startswith("http"):
    req = urllib.request.Request(
        f"{pub}/v1/status",
        headers={"User-Agent": "qwen4-ctl/0.2", **({"Authorization": f"Bearer {key}"} if key else {})},
    )
    try:
        with urllib.request.urlopen(req, timeout=10) as r:
            st = json.loads(r.read().decode("utf-8"))
        gpu = (st.get("machine") or {}).get("gpu") or {}
        lt = st.get("last_timings") or {}
        print("=== LIVE TUNNEL /v1/status ===")
        print(
            f"  status={st.get('status', 'ok')} loaded={st.get('loaded')} uptime={st.get('uptime_s')}s "
            f"ctx={(st.get('context') or {}).get('max_positions')}"
        )
        if gpu:
            print(
                f"  gpu={gpu.get('name')} vram={gpu.get('used_mib')}/{gpu.get('total_mib')} MiB "
                f"temp={gpu.get('temp_c')}C power={gpu.get('power_w')}W"
            )
        if lt:
            print(
                f"  last_request: pp={lt.get('prompt_per_second')} tok/s "
                f"tg={lt.get('predicted_per_second')} tok/s "
                f"drafts={lt.get('draft_n_accepted')}/{lt.get('draft_n')}"
            )
    except Exception as exc:
        print(f"=== LIVE TUNNEL PROBE FAILED: {exc} ===")
PY
            print_endpoint_card
        else
            echo "[colab-l4] No active endpoint file at ${ENDPOINT_FILE}. Run 'make colab-up' first."
            exit 1
        fi
        ;;

    logs)
        ensure_colab_session
        colab_cmd exec -s "${COLAB_SESSION}" --timeout 60 <<'PY'
from pathlib import Path
for name, p in [("BASALT SERVE", Path("/content/data/logs/basalt-serve.log")), ("CLOUDFLARED", Path("/content/data/logs/cloudflared.log"))]:
    print(f"=== {name} ({p}) ===")
    if p.is_file():
        lines = p.read_text(encoding="utf-8", errors="replace").splitlines()
        print("\n".join(lines[-35:]))
    else:
        print("(not found)")
PY
        ;;

    url)
        colab_cmd url -s "${COLAB_SESSION}"
        ;;

    down|stop)
        echo "[colab-l4] Terminating Colab session '${COLAB_SESSION}'..."
        colab_cmd stop -s "${COLAB_SESSION}"
        rm -f "${ENDPOINT_FILE}"
        echo "[colab-l4] Session '${COLAB_SESSION}' stopped cleanly."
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
