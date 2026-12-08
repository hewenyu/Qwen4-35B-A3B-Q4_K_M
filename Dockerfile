# syntax=docker/dockerfile:1
#
# Ultra-lightweight single-layer NVIDIA Ada Lovelace (sm_89: RTX 4090 / RTX 4080 / NVIDIA L4 / L40S)
# container image for Qwen4-35B-A3B (Q4_K_M + mmproj-BF16 + DFlash2) on Basalt-Ada.
#
# Design:
#   1. Zero heavy pre-baked nvidia/cuda:*-devel or *-runtime pulls: starts from pure ubuntu:24.04 (~29 MiB).
#   2. Mirrors NVIDIA's official CUDA APT keyring, ld.so.conf.d, and OCI runtime ENV contract while
#      installing only the exact minimal CUDA 13.5 packages required to compile (cuda-minimal-build-13-5 +
#      libcublas-dev-13-5) and run (cuda-cudart-13-5 + libcublas-13-5 + cuda-compat-13-5).
#   3. Strips all build toolchains, APT caches, docs, and intermediate layers into a single runnable
#      `FROM scratch` layer (`RootFS.Layers == 1`).
#
# Targets:
#   - runtime    (default): 1-layer engine + minimal CUDA 13.5 + R580+ compat + FFmpeg NVDEC + profile + qwen4-ctl
#   - all-in-one (optional): 1-layer offline image embedding models/*.basalt inside /models

ARG UBUNTU_TAG=24.04
ARG CUDA_APT_VERSION=13-5
ARG CUDA_DOT_VERSION=13.5
ARG CUDA_RELEASE_LABEL=13.5.0
ARG CUDA_REPO_URL=https://developer.download.nvidia.com/compute/cuda/repos/ubuntu2404/x86_64

# ------------------------------------------------------------------ Stage 1: Minimal CUDA sm_89 builder (from pure ubuntu:24.04)
FROM docker.io/library/ubuntu:${UBUNTU_TAG} AS builder

ARG CUDA_APT_VERSION
ARG CUDA_DOT_VERSION
ARG CUDA_REPO_URL
ARG BASALT_ADA_REPO=https://github.com/KurrynDev13/Basalt-Ada.git
ARG BASALT_ADA_REF=45fdef3656ee1d90ce37b7328897f4b2dfbc6b13
ARG CUDA_ARCH=89
ARG BASALT_MODELS=qwen4exp

ENV DEBIAN_FRONTEND=noninteractive \
    NVARCH=x86_64 \
    PATH=/usr/local/cuda/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
    CUDACXX=/usr/local/cuda/bin/nvcc

RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        build-essential \
        ca-certificates \
        cmake \
        curl \
        git \
        ninja-build \
        python3 \
        python3-pip \
        python3-venv \
    && curl -fsSL "${CUDA_REPO_URL}/cuda-keyring_1.1-1_all.deb" -o /tmp/cuda-keyring.deb \
    && dpkg -i /tmp/cuda-keyring.deb \
    && rm -f /tmp/cuda-keyring.deb \
    && apt-get update \
    && apt-get install -y --no-install-recommends \
        "cuda-minimal-build-${CUDA_APT_VERSION}" \
        "libcublas-dev-${CUDA_APT_VERSION}" \
    && ln -sfn "/usr/local/cuda-${CUDA_DOT_VERSION}" /usr/local/cuda \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /opt/basalt
RUN git init . \
    && git remote add origin "${BASALT_ADA_REPO}" \
    && git fetch --depth 1 origin "${BASALT_ADA_REF}" \
    && git checkout FETCH_HEAD

RUN cmake -S . -B build -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_CUDA_ARCHITECTURES="${CUDA_ARCH}" \
        -DBASALT_MODELS="${BASALT_MODELS}" \
        -DBUILD_TESTING=OFF \
    && cmake --build build -j"$(nproc)" \
    && (strip --strip-unneeded /opt/basalt/bin/* || true)

COPY pyproject.toml README.md /tmp/qwen4-basalt/
COPY src /tmp/qwen4-basalt/src

RUN python3 -m venv /opt/basalt/.venv \
    && /opt/basalt/.venv/bin/pip install --no-cache-dir \
        -r /opt/basalt/requirements.txt \
        "huggingface_hub>=1.0.0" \
        "hf-xet>=1.0.0" \
        "numpy>=1.26.0" \
        /tmp/qwen4-basalt \
    && rm -rf /opt/basalt/.venv/lib/python*/site-packages/pip* \
              /opt/basalt/.venv/lib/python*/site-packages/setuptools* \
    && find /opt/basalt/.venv -type d -name "__pycache__" -exec rm -rf {} +

# ------------------------------------------------------------------ Stage 2: Minimal runtime rootfs (from pure ubuntu:24.04)
FROM docker.io/library/ubuntu:${UBUNTU_TAG} AS rootfs

ARG CUDA_APT_VERSION
ARG CUDA_DOT_VERSION
ARG CUDA_REPO_URL

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        ca-certificates \
        curl \
    && curl -fsSL "${CUDA_REPO_URL}/cuda-keyring_1.1-1_all.deb" -o /tmp/cuda-keyring.deb \
    && dpkg -i /tmp/cuda-keyring.deb \
    && rm -f /tmp/cuda-keyring.deb \
    && apt-get update \
    && apt-get install -y --no-install-recommends \
        "cuda-compat-${CUDA_APT_VERSION}" \
        "cuda-cudart-${CUDA_APT_VERSION}" \
        "libcublas-${CUDA_APT_VERSION}" \
        libavcodec60 \
        libavformat60 \
        libavutil58 \
        libgomp1 \
        libswscale7 \
        python3 \
    && ln -sfn "/usr/local/cuda-${CUDA_DOT_VERSION}" /usr/local/cuda \
    && printf "/usr/local/nvidia/lib\n/usr/local/nvidia/lib64\n/usr/local/cuda/lib64\n/usr/local/cuda/targets/x86_64-linux/lib\n" > /etc/ld.so.conf.d/nvidia.conf \
    && mkdir -p /opt/basalt /data/profiles /models

COPY --from=builder /opt/basalt/.venv                /opt/basalt/.venv
COPY --from=builder /opt/basalt/bin                  /opt/basalt/bin
COPY --from=builder /opt/basalt/serve                /opt/basalt/serve
COPY --from=builder /opt/basalt/tools                /opt/basalt/tools
COPY --from=builder /opt/basalt/data                 /opt/basalt/data
COPY --from=builder /opt/basalt/requirements.txt     /opt/basalt/requirements.txt
COPY --from=builder /opt/basalt/LICENSE              /opt/basalt/LICENSE
COPY --from=builder /opt/basalt/THIRD_PARTY_LICENSES /opt/basalt/THIRD_PARTY_LICENSES

COPY profiles/ /opt/basalt/data/profiles/
COPY config/   /opt/basalt/config/
COPY scripts/docker-entrypoint.sh /usr/local/bin/docker-entrypoint.sh

RUN chmod +x /usr/local/bin/docker-entrypoint.sh \
    && find /opt/basalt/data/profiles -maxdepth 1 -type f ! -name 'qwen4exp-*' -delete \
    && ldconfig \
    && dpkg --purge cuda-keyring || true \
    && apt-get clean \
    && rm -rf \
        /etc/apt/sources.list.d/cuda-*.list \
        /var/lib/apt/lists/* \
        /var/cache/apt/* \
        /var/log/* \
        /usr/share/doc/* \
        /usr/share/man/* \
        /usr/share/info/* \
        /usr/share/locale/* \
        /tmp/* \
    && find /opt/basalt -type d -name "__pycache__" -exec rm -rf {} +

# ------------------------------------------------------------------ Stage 3: Optional all-in-one 1-layer offline target
FROM rootfs AS rootfs-all-in-one
COPY models/ /models/

FROM scratch AS all-in-one
ARG CUDA_RELEASE_LABEL
COPY --from=rootfs-all-in-one / /

ENV PATH=/opt/basalt/.venv/bin:/opt/basalt/bin:/usr/local/nvidia/bin:/usr/local/cuda/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
    LD_LIBRARY_PATH=/usr/local/nvidia/lib:/usr/local/nvidia/lib64:/usr/local/cuda/lib64 \
    NVARCH=x86_64 \
    CUDA_VERSION=${CUDA_RELEASE_LABEL} \
    NVIDIA_PRODUCT_NAME=CUDA \
    NVIDIA_VISIBLE_DEVICES=all \
    NVIDIA_DRIVER_CAPABILITIES=compute,utility,video \
    NVIDIA_REQUIRE_CUDA="cuda>=13.5 brand=unknown,driver>=535,driver<536 brand=grid,driver>=535,driver<536 brand=tesla,driver>=535,driver<536 brand=nvidia,driver>=535,driver<536 brand=quadro,driver>=535,driver<536 brand=quadrortx,driver>=535,driver<536 brand=nvidiartx,driver>=535,driver<536 brand=vapps,driver>=535,driver<536 brand=vpc,driver>=535,driver<536 brand=vcs,driver>=535,driver<536 brand=vws,driver>=535,driver<536 brand=cloudgaming,driver>=535,driver<536 brand=unknown,driver>=580,driver<581 brand=grid,driver>=580,driver<581 brand=tesla,driver>=580,driver<581 brand=nvidia,driver>=580,driver<581 brand=quadro,driver>=580,driver<581 brand=quadrortx,driver>=580,driver<581 brand=nvidiartx,driver>=580,driver<581 brand=vapps,driver>=580,driver<581 brand=vpc,driver>=580,driver<581 brand=vcs,driver>=580,driver<581 brand=vws,driver>=580,driver<581 brand=cloudgaming,driver>=580,driver<581 brand=unknown,driver>=595,driver<596 brand=grid,driver>=595,driver<596 brand=tesla,driver>=595,driver<596 brand=nvidia,driver>=595,driver<596 brand=quadro,driver>=595,driver<596 brand=quadrortx,driver>=595,driver<596 brand=nvidiartx,driver>=595,driver<596 brand=vapps,driver>=595,driver<596 brand=vpc,driver>=595,driver<596 brand=vcs,driver>=595,driver<596 brand=vws,driver>=595,driver<596 brand=cloudgaming,driver>=595,driver<596 brand=unknown,driver>=610,driver<611 brand=grid,driver>=610,driver<611 brand=tesla,driver>=610,driver<611 brand=nvidia,driver>=610,driver<611 brand=quadro,driver>=610,driver<611 brand=quadrortx,driver>=610,driver<611 brand=nvidiartx,driver>=610,driver<611 brand=vapps,driver>=610,driver<611 brand=vpc,driver>=610,driver<611 brand=vcs,driver>=610,driver<611 brand=vws,driver>=610,driver<611 brand=cloudgaming,driver>=610,driver<611 brand=unknown,driver>=615,driver<616 brand=grid,driver>=615,driver<616 brand=tesla,driver>=615,driver<616 brand=nvidia,driver>=615,driver<616 brand=quadro,driver>=615,driver<616 brand=quadrortx,driver>=615,driver<616 brand=nvidiartx,driver>=615,driver<616 brand=vapps,driver>=615,driver<616 brand=vpc,driver>=615,driver<616 brand=vcs,driver>=615,driver<616 brand=vws,driver>=615,driver<616 brand=cloudgaming,driver>=615,driver<616" \
    HOME=/data \
    PYTHONUNBUFFERED=1 \
    HF_XET_HIGH_PERFORMANCE=1 \
    BASALT_PORT=18080 \
    BASALT_MAX_CONTEXT=262144

EXPOSE 18080

HEALTHCHECK --interval=30s --timeout=5s --start-period=120s --retries=3 \
    CMD curl -fsS "http://127.0.0.1:${BASALT_PORT:-18080}/health" >/dev/null || exit 1

ENTRYPOINT ["/usr/local/bin/docker-entrypoint.sh"]

# ------------------------------------------------------------------ Stage 4: Default single-layer ultra-lightweight runtime target
FROM scratch AS runtime
ARG CUDA_RELEASE_LABEL
COPY --from=rootfs / /

ENV PATH=/opt/basalt/.venv/bin:/opt/basalt/bin:/usr/local/nvidia/bin:/usr/local/cuda/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
    LD_LIBRARY_PATH=/usr/local/nvidia/lib:/usr/local/nvidia/lib64:/usr/local/cuda/lib64 \
    NVARCH=x86_64 \
    CUDA_VERSION=${CUDA_RELEASE_LABEL} \
    NVIDIA_PRODUCT_NAME=CUDA \
    NVIDIA_VISIBLE_DEVICES=all \
    NVIDIA_DRIVER_CAPABILITIES=compute,utility,video \
    NVIDIA_REQUIRE_CUDA="cuda>=13.5 brand=unknown,driver>=535,driver<536 brand=grid,driver>=535,driver<536 brand=tesla,driver>=535,driver<536 brand=nvidia,driver>=535,driver<536 brand=quadro,driver>=535,driver<536 brand=quadrortx,driver>=535,driver<536 brand=nvidiartx,driver>=535,driver<536 brand=vapps,driver>=535,driver<536 brand=vpc,driver>=535,driver<536 brand=vcs,driver>=535,driver<536 brand=vws,driver>=535,driver<536 brand=cloudgaming,driver>=535,driver<536 brand=unknown,driver>=580,driver<581 brand=grid,driver>=580,driver<581 brand=tesla,driver>=580,driver<581 brand=nvidia,driver>=580,driver<581 brand=quadro,driver>=580,driver<581 brand=quadrortx,driver>=580,driver<581 brand=nvidiartx,driver>=580,driver<581 brand=vapps,driver>=580,driver<581 brand=vpc,driver>=580,driver<581 brand=vcs,driver>=580,driver<581 brand=vws,driver>=580,driver<581 brand=cloudgaming,driver>=580,driver<581 brand=unknown,driver>=595,driver<596 brand=grid,driver>=595,driver<596 brand=tesla,driver>=595,driver<596 brand=nvidia,driver>=595,driver<596 brand=quadro,driver>=595,driver<596 brand=quadrortx,driver>=595,driver<596 brand=nvidiartx,driver>=595,driver<596 brand=vapps,driver>=595,driver<596 brand=vpc,driver>=595,driver<596 brand=vcs,driver>=595,driver<596 brand=vws,driver>=595,driver<596 brand=cloudgaming,driver>=595,driver<596 brand=unknown,driver>=610,driver<611 brand=grid,driver>=610,driver<611 brand=tesla,driver>=610,driver<611 brand=nvidia,driver>=610,driver<611 brand=quadro,driver>=610,driver<611 brand=quadrortx,driver>=610,driver<611 brand=nvidiartx,driver>=610,driver<611 brand=vapps,driver>=610,driver<611 brand=vpc,driver>=610,driver<611 brand=vcs,driver>=610,driver<611 brand=vws,driver>=610,driver<611 brand=cloudgaming,driver>=610,driver<611 brand=unknown,driver>=615,driver<616 brand=grid,driver>=615,driver<616 brand=tesla,driver>=615,driver<616 brand=nvidia,driver>=615,driver<616 brand=quadro,driver>=615,driver<616 brand=quadrortx,driver>=615,driver<616 brand=nvidiartx,driver>=615,driver<616 brand=vapps,driver>=615,driver<616 brand=vpc,driver>=615,driver<616 brand=vcs,driver>=615,driver<616 brand=vws,driver>=615,driver<616 brand=cloudgaming,driver>=615,driver<616" \
    HOME=/data \
    PYTHONUNBUFFERED=1 \
    HF_XET_HIGH_PERFORMANCE=1 \
    BASALT_PORT=18080 \
    BASALT_MAX_CONTEXT=262144

EXPOSE 18080

HEALTHCHECK --interval=30s --timeout=5s --start-period=120s --retries=3 \
    CMD curl -fsS "http://127.0.0.1:${BASALT_PORT:-18080}/health" >/dev/null || exit 1

ENTRYPOINT ["/usr/local/bin/docker-entrypoint.sh"]
