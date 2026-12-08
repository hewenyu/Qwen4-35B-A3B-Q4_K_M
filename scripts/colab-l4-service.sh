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
COLAB_MAX_ASSIGN_ATTEMPTS="${COLAB_MAX_ASSIGN_ATTEMPTS:-12}"
COLAB_MOUNT_DRIVE="${COLAB_MOUNT_DRIVE:-true}"
COLAB_DRIVE_MOUNTPOINT="/content/drive"
COLAB_DRIVE_DIR="${COLAB_DRIVE_DIR:-/content/drive/MyDrive/Qwen4-35B-A3B-Q4_K_M}"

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
  up [--api-key KEY] [--drive-dir PATH] [--no-drive] [--tunnel-token TOKEN] [--public-url URL]
      Allocate or reuse an isolated Google Colab NVIDIA L4 (24 GB) session,
      mount Google Drive and persist artifacts in a dedicated folder
      (default: ${COLAB_DRIVE_DIR}), extract the prebuilt single-layer
      Basalt-Ada sm_89 runtime from GHCR, preload all 10,240 experts (256K context),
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
      Sync learned expert profile back to Google Drive (if mounted), terminate
      the '${COLAB_SESSION}' Colab session, and stop compute-unit billing.

Key paths:
  Google Drive dedicated dir : ${COLAB_DRIVE_DIR}
  Local API key file         : ${API_KEY_FILE}
  Local endpoint card        : ${ENDPOINT_FILE}
  Local session state        : ${COLAB_STATE_FILE}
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
        if COLAB_CLI_ASSIGN_RETRIES=0 colab_cmd new -s "${COLAB_SESSION}" --gpu "${COLAB_GPU}"; then
            sleep 2
            return
        fi
        if [[ "${attempt}" -lt "${COLAB_MAX_ASSIGN_ATTEMPTS}" ]]; then
            echo "[colab-l4] Colab ${COLAB_GPU} zone temporarily busy (503); hopping zone with a fresh UUID in 4s..."
            sleep 4
        fi
        attempt=$((attempt + 1))
    done

    echo "[colab-l4] ERROR: Google Colab ${COLAB_GPU} pool remained unavailable after ${COLAB_MAX_ASSIGN_ATTEMPTS} attempts." >&2
    exit 1
}

colab_python() {
    local colab_exe
    colab_exe="$(command -v "${COLAB_BIN}")"
    local resolved_exe
    resolved_exe="$(python3 -c 'import os, sys; print(os.path.realpath(sys.argv[1]))' "${colab_exe}")"
    local sibling_py
    sibling_py="$(cd "$(dirname "${resolved_exe}")" && pwd)/python"
    if [[ -x "${sibling_py}" ]]; then
        "${sibling_py}" "$@"
    else
        python3 "$@"
    fi
}

is_drive_mounted_on_vm() {
    local probe_out=""
    probe_out="$(
        echo "import os; print('DRIVE_READY' if os.path.isdir('${COLAB_DRIVE_MOUNTPOINT}/MyDrive') else 'DRIVE_MISSING')" \
            | colab_cmd exec -s "${COLAB_SESSION}" --timeout 30 2>/dev/null || true
    )"
    printf '%s' "${probe_out}" | grep -q "DRIVE_READY"
}

preauthorize_colab_drive() {
    COLAB_CFG_IN="${COLAB_STATE_FILE}" COLAB_SESSION_IN="${COLAB_SESSION}" COLAB_AUTH_IN="${COLAB_AUTH:-}" colab_python - <<'PY'
import json
import os
import sys
import time

from colab_cli.auth import AuthProvider, get_credentials
from colab_cli.common import state
from colab_cli.utils import open_url_in_browser

state.config_path = os.environ["COLAB_CFG_IN"]
auth_in = os.environ.get("COLAB_AUTH_IN", "").strip().lower()
if auth_in == "adc":
    state.auth_provider = AuthProvider.ADC
elif auth_in == "oauth2":
    state.auth_provider = AuthProvider.OAUTH2

s = state.get_session(os.environ["COLAB_SESSION_IN"])
creds = get_credentials(state.client_oauth_config, provider=state.auth_provider)
url = f"{state.client.colab_domain}/tun/m/credentials-propagation/{s.endpoint}"
params = {
    "authuser": "0",
    "authtype": "dfs_ephemeral",
    "version": "2",
    "dryrun": "true",
    "propagate": "true",
    "record": "false",
}


def check_granted() -> tuple[bool, str]:
    r_get = creds.request("GET", url, params=params)
    tok = json.loads(r_get.text.split("\n", 1)[-1]).get("token")
    r_post = creds.request(
        "POST",
        url,
        params=params,
        headers={"x-goog-colab-token": tok},
        files={"file_id": (None, "empty.ipynb")},
    )
    body = json.loads(r_post.text.split("\n", 1)[-1])
    return bool(body.get("success")), str(body.get("unauthorized_redirect_uri") or "")


ok, auth_uri = check_granted()
if ok:
    sys.exit(0)

print(
    "\n[colab-l4] Google Drive ephemeral authorization required for this Colab VM.\n"
    f"Please click Allow in your browser:\n\n{auth_uri}\n",
    flush=True,
)
if open_url_in_browser(auth_uri):
    print("[colab-l4] Opened Google Drive consent page in your browser; waiting automatically for approval...", flush=True)

deadline = time.time() + 600.0
while time.time() < deadline:
    time.sleep(2.5)
    ok, _ = check_granted()
    if ok:
        print("[colab-l4] Google Drive authorization detected! Proceeding with headless mount...", flush=True)
        sys.exit(0)

print("[colab-l4] ERROR: Timed out waiting for Google Drive authorization.", file=sys.stderr, flush=True)
sys.exit(1)
PY
}

ensure_drive_mounted() {
    local want_drive="$1"
    if [[ "${want_drive}" != "true" ]]; then
        return
    fi

    if is_drive_mounted_on_vm; then
        echo "[colab-l4] Google Drive already mounted at ${COLAB_DRIVE_MOUNTPOINT} (dedicated folder: ${COLAB_DRIVE_DIR})"
        sleep 2
        return
    fi

    echo "[colab-l4] Preparing Google Drive mount at ${COLAB_DRIVE_MOUNTPOINT} (dedicated folder: ${COLAB_DRIVE_DIR})..."
    preauthorize_colab_drive

    local d_attempt=1
    while [[ "${d_attempt}" -le 3 ]]; do
        sleep 3
        if colab_cmd drivemount -s "${COLAB_SESSION}" "${COLAB_DRIVE_MOUNTPOINT}"; then
            sleep 3
            if is_drive_mounted_on_vm; then
                echo "[colab-l4] Verified Google Drive mounted at ${COLAB_DRIVE_MOUNTPOINT}/MyDrive"
                sleep 2
                return
            fi
        fi
        echo "[colab-l4] Retrying drivemount (attempt ${d_attempt}/3) after resetting kernel channel..."
        colab_cmd restart-kernel -s "${COLAB_SESSION}" >/dev/null 2>&1 || true
        d_attempt=$((d_attempt + 1))
    done
    echo "[colab-l4] ERROR: Failed to mount Google Drive at ${COLAB_DRIVE_MOUNTPOINT}" >&2
    exit 1
}

build_payload_b64() {
    local api_key="$1"
    local tunnel_token="$2"
    local public_url_override="$3"
    local restart_only="$4"
    local use_drive="$5"
    local drive_dir="$6"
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
    P_USE_DRIVE="${use_drive}" \
    P_DRIVE_DIR="${drive_dir}" \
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
    "use_drive": os.environ["P_USE_DRIVE"] == "true",
    "drive_dir": os.environ["P_DRIVE_DIR"],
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
    local use_drive="${5:-true}"
    local drive_dir="${6:-${COLAB_DRIVE_DIR}}"

    local payload_b64
    payload_b64="$(build_payload_b64 "${api_key}" "${tunnel_token}" "${public_url_override}" "${restart_only}" "${use_drive}" "${drive_dir}" | tr -d '\r\n')"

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
USE_DRIVE = bool(CFG["use_drive"])
DRIVE_ROOT = Path(CFG["drive_dir"])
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

DRIVE_MOUNTED = USE_DRIVE and Path("/content/drive/MyDrive").is_dir()
DRIVE_MODELS_DIR = DRIVE_ROOT / "models"
DRIVE_PROFILES_DIR = DRIVE_ROOT / "profiles"
DRIVE_MODEL_PACK = DRIVE_MODELS_DIR / "Qwen4-35B-A3B-Q4_K_M.basalt"
DRIVE_PROFILE_PATH = DRIVE_PROFILES_DIR / "qwen4exp-40x256.prof"


def copy_with_progress(src: Path, dst: Path, *, label: str, drop_dst_cache: bool = False, drop_src_cache: bool = False) -> float:
    total = src.stat().st_size
    dst.parent.mkdir(parents=True, exist_ok=True)
    tmp_dst = dst.with_name(dst.name + ".partial")
    tmp_dst.unlink(missing_ok=True)
    t0 = time.time()
    copied = 0
    next_report = 2 << 30
    with src.open("rb") as fsrc, tmp_dst.open("wb") as fdst:
        while True:
            buf = fsrc.read(16 << 20)
            if not buf:
                break
            fdst.write(buf)
            copied += len(buf)
            if drop_src_cache and hasattr(os, "posix_fadvise") and hasattr(os, "POSIX_FADV_DONTNEED"):
                try:
                    os.posix_fadvise(fsrc.fileno(), 0, copied, os.POSIX_FADV_DONTNEED)
                except OSError:
                    pass
            if copied >= next_report or copied == total:
                dt = max(0.001, time.time() - t0)
                mbps = (copied / (1024**2)) / dt
                print(
                    f"[{label}] {copied / (1024**3):.2f} / {total / (1024**3):.2f} GiB "
                    f"({copied * 100.0 / total:.1f}%, {mbps:.1f} MiB/s)",
                    flush=True,
                )
                next_report += 4 << 30
        fdst.flush()
        os.fsync(fdst.fileno())
        if drop_dst_cache and hasattr(os, "posix_fadvise") and hasattr(os, "POSIX_FADV_DONTNEED"):
            try:
                os.posix_fadvise(fdst.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)
            except OSError:
                pass
    tmp_dst.replace(dst)
    return time.time() - t0


def warm_ple_page_cache(pack_path: Path) -> None:
    total = pack_path.stat().st_size
    start = min(total, 18 << 30)
    span = total - start
    if span <= 0:
        return
    t0 = time.time()
    fd = os.open(str(pack_path), os.O_RDONLY)
    try:
        if hasattr(os, "posix_fadvise") and hasattr(os, "POSIX_FADV_WILLNEED"):
            try:
                os.posix_fadvise(fd, start, span, os.POSIX_FADV_WILLNEED)
            except OSError:
                pass
        os.lseek(fd, start, os.SEEK_SET)
        warmed = 0
        next_report = 4 << 30
        while True:
            chunk = os.read(fd, 16 << 20)
            if not chunk:
                break
            warmed += len(chunk)
            if warmed >= next_report or warmed == span:
                print(
                    f"[ple-warm] {warmed / (1024**3):.2f} / {span / (1024**3):.2f} GiB in RAM page cache",
                    flush=True,
                )
                next_report += 4 << 30
    finally:
        os.close(fd)
    print(f"[vm] Warmed {span / (1024**3):.2f} GiB PLE mmap pages into RAM in {time.time() - t0:.1f}s", flush=True)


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

if DRIVE_MOUNTED:
    DRIVE_MODELS_DIR.mkdir(parents=True, exist_ok=True)
    DRIVE_PROFILES_DIR.mkdir(parents=True, exist_ok=True)
    readme_marker = DRIVE_ROOT / "README.txt"
    if not readme_marker.is_file():
        readme_marker.write_text(
            "Dedicated Google Drive artifact cache for repository Qwen4-35B-A3B-Q4_K_M (Basalt-Ada sm_89).\n"
            "Do not mix unrelated model repositories into this directory.\n",
            encoding="utf-8",
        )
    st_vfs = os.statvfs(str(DRIVE_ROOT))
    drive_free_gib = (st_vfs.f_bavail * st_vfs.f_frsize) / (1024**3)
    print(f"[vm] Dedicated Google Drive folder ready: {DRIVE_ROOT} ({drive_free_gib:.2f} GiB free)", flush=True)
else:
    drive_free_gib = 0.0
    if USE_DRIVE:
        print("[vm] WARNING: /content/drive/MyDrive is not mounted; proceeding with VM local storage only.", flush=True)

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
    tf.extractall(purelib, filter="data")
if purelib not in sys.path:
    sys.path.insert(0, purelib)
from qwen4_basalt.pack_manager import PackValidationError, inspect_basalt_pack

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
    if DRIVE_MOUNTED and DRIVE_PROFILE_PATH.is_file() and DRIVE_PROFILE_PATH.stat().st_size >= 1024:
        shutil.copy2(DRIVE_PROFILE_PATH, PROFILE_PATH)
        print(f"[vm] Restored hot-expert profile from Google Drive ({DRIVE_PROFILE_PATH})", flush=True)
    else:
        bundled = Path("/opt/basalt/data/profiles/qwen4exp-40x256.prof")
        if bundled.is_file():
            shutil.copy2(bundled, PROFILE_PATH)
            print(f"[vm] Seeded calibrated hot-expert profile -> {PROFILE_PATH}", flush=True)
            if DRIVE_MOUNTED:
                shutil.copy2(PROFILE_PATH, DRIVE_PROFILE_PATH)
                print(f"[vm] Persisted hot-expert profile -> {DRIVE_PROFILE_PATH}", flush=True)
elif DRIVE_MOUNTED and not DRIVE_PROFILE_PATH.is_file():
    shutil.copy2(PROFILE_PATH, DRIVE_PROFILE_PATH)
    print(f"[vm] Persisted hot-expert profile -> {DRIVE_PROFILE_PATH}", flush=True)

drive_pack_status = "disabled"
if MODEL_PACK.is_file():
    info = inspect_basalt_pack(MODEL_PACK)
    print(f"[vm] Reusing verified local model pack ({info.file_bytes / (1024**3):.2f} GiB)", flush=True)
elif DRIVE_MOUNTED and DRIVE_MODEL_PACK.is_file():
    try:
        d_info = inspect_basalt_pack(DRIVE_MODEL_PACK)
        print(
            f"[vm] Found verified pack in Google Drive ({DRIVE_MODEL_PACK}, {d_info.file_bytes / (1024**3):.2f} GiB); "
            "streaming onto local VM SSD and warming RAM page cache...",
            flush=True,
        )
        dt_copy = copy_with_progress(DRIVE_MODEL_PACK, MODEL_PACK, label="drive->vm", drop_src_cache=True)
        inspect_basalt_pack(MODEL_PACK)
        print(f"[vm] Restored pack from Google Drive in {dt_copy:.1f}s (skipped download & conversion!)", flush=True)
        warm_ple_page_cache(MODEL_PACK)
        drive_pack_status = f"restored_from_drive ({DRIVE_MODEL_PACK})"
    except PackValidationError as exc:
        print(f"[vm] WARNING: Cached Google Drive pack failed validation ({exc}); rebuilding...", flush=True)
        DRIVE_MODEL_PACK.unlink(missing_ok=True)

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

if DRIVE_MOUNTED and not DRIVE_MODEL_PACK.is_file():
    pack_bytes = MODEL_PACK.stat().st_size
    st_vfs = os.statvfs(str(DRIVE_ROOT))
    free_bytes = st_vfs.f_bavail * st_vfs.f_frsize
    required_bytes = pack_bytes + (1 << 30)
    if free_bytes >= required_bytes:
        print(
            f"[vm] Saving {pack_bytes / (1024**3):.2f} GiB .basalt pack to dedicated Google Drive folder "
            f"{DRIVE_MODEL_PACK} ({free_bytes / (1024**3):.2f} GiB free)...",
            flush=True,
        )
        dt_save = copy_with_progress(MODEL_PACK, DRIVE_MODEL_PACK, label="vm->drive", drop_dst_cache=True)
        d_verify = inspect_basalt_pack(DRIVE_MODEL_PACK)
        print(
            f"[vm] Persisted & verified {d_verify.path} ({d_verify.file_bytes / (1024**3):.2f} GiB) "
            f"on Google Drive in {dt_save:.1f}s",
            flush=True,
        )
        warm_ple_page_cache(MODEL_PACK)
        drive_pack_status = f"saved_to_drive ({DRIVE_MODEL_PACK})"
    else:
        print(
            f"[vm] WARNING: Google Drive has only {free_bytes / (1024**3):.2f} GiB free "
            f"(need {required_bytes / (1024**3):.2f} GiB); skipping Drive pack upload.",
            flush=True,
        )
        drive_pack_status = f"insufficient_drive_space ({free_bytes / (1024**3):.2f} GiB free)"
elif DRIVE_MOUNTED and DRIVE_MODEL_PACK.is_file() and drive_pack_status == "disabled":
    drive_pack_status = f"present_on_drive ({DRIVE_MODEL_PACK})"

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

reuse_serve = False
existing_serve_pid = pid_alive(SERVE_PID_FILE)
if not RESTART_ONLY and existing_serve_pid is not None:
    try:
        req = urllib.request.Request(
            f"http://127.0.0.1:{PORT}/health",
            headers={"Authorization": f"Bearer {API_KEY}"},
        )
        with urllib.request.urlopen(req, timeout=5) as resp:
            health = json.loads(resp.read().decode("utf-8"))
        if health.get("loaded") is True:
            print(f"[vm] Reusing warm basalt serve (PID {existing_serve_pid}): {json.dumps(health)}", flush=True)
            reuse_serve = True
    except Exception:
        reuse_serve = False

if not reuse_serve:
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
if existing_tunnel_pid is not None and TUNNEL_LOG.is_file():
    matches = re.findall(r"https://[a-z0-9-]+\.trycloudflare\.com", TUNNEL_LOG.read_text(encoding="utf-8", errors="replace"))
    if matches:
        tunnel_url = matches[-1]
        print(f"[vm] Reusing active Cloudflare Tunnel (PID {existing_tunnel_pid}): {tunnel_url}", flush=True)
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
    "drive_dir": str(DRIVE_ROOT) if DRIVE_MOUNTED else "",
    "drive_pack_status": drive_pack_status,
    "serve_pid": pid_alive(SERVE_PID_FILE),
    "tunnel_pid": pid_alive(TUNNEL_PID_FILE),
}
print("ENDPOINT_JSON=" + json.dumps(result), flush=True)
PY

    echo "[colab-l4] Running unified deployment on Colab VM '${COLAB_SESSION}'..."
    local deploy_out=""
    local exec_attempt=1
    while [[ "${exec_attempt}" -le 3 ]]; do
        if deploy_out="$(colab_cmd exec -s "${COLAB_SESSION}" --timeout 2400 -f "${remote_script}" | tee /dev/stderr)"; then
            break
        fi
        if printf '%s' "${deploy_out}" | grep -q "ENDPOINT_JSON="; then
            break
        fi
        echo "[colab-l4] Transient Colab websocket drop (attempt ${exec_attempt}/3); reconnecting in 5s..." >&2
        colab_cmd restart-kernel -s "${COLAB_SESSION}" >/dev/null 2>&1 || true
        sleep 5
        exec_attempt=$((exec_attempt + 1))
    done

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
drive_dir = data.get("drive_dir", "")
drive_status = data.get("drive_pack_status", "")

print("======================================================================")
print("  Qwen4-35B-A3B (Basalt-Ada sm_89 · Colab L4 24GB · 256K Context)")
print("======================================================================")
print(f"  GPU Status         : {gpu}")
if drive_dir:
    print(f"  Google Drive Dir   : {drive_dir} ({drive_status})")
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
        cli_use_drive="${COLAB_MOUNT_DRIVE}"
        cli_drive_dir="${COLAB_DRIVE_DIR}"
        while [[ $# -gt 0 ]]; do
            case "$1" in
                --api-key)
                    cli_api_key="${2:?--api-key requires a value}"
                    shift 2
                    ;;
                --drive-dir)
                    cli_drive_dir="${2:?--drive-dir requires a value}"
                    cli_use_drive="true"
                    shift 2
                    ;;
                --no-drive)
                    cli_use_drive="false"
                    shift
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
        ensure_drive_mounted "${cli_use_drive}"
        deploy_on_vm "${resolved_key}" "${cli_tunnel_token}" "${cli_public_url}" "false" "${cli_use_drive}" "${cli_drive_dir}"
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
        deploy_on_vm "${resolved_key}" "${CF_TUNNEL_TOKEN}" "${CF_PUBLIC_URL}" "true" "${COLAB_MOUNT_DRIVE}" "${COLAB_DRIVE_DIR}"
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
        if colab_cmd status -s "${COLAB_SESSION}" >/dev/null 2>&1; then
            echo "[colab-l4] Syncing learned hot-expert profile back to Google Drive (if mounted)..."
            DRIVE_DIR_IN="${COLAB_DRIVE_DIR}" colab_cmd exec -s "${COLAB_SESSION}" --timeout 30 <<PY >/dev/null 2>&1 || true
from pathlib import Path
import shutil
src = Path("/content/data/profiles/qwen4exp-40x256.prof")
dst = Path("${COLAB_DRIVE_DIR}") / "profiles" / "qwen4exp-40x256.prof"
if src.is_file() and dst.parent.is_dir():
    shutil.copy2(src, dst)
PY
        fi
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
