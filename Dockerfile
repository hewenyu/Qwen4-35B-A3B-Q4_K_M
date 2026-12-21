# syntax=docker/dockerfile:1
#
# Zero-Python single-layer NVIDIA Ada Lovelace (sm_89: NVIDIA L4 / RTX 4090 / RTX 4080 / L40S)
# container image for Qwen4-35B-A3B (Q4_K_M + mmproj-BF16 + DFlash2) on Basalt-Ada + C++20 Anthropic Gateway.
#
# Design:
#   1. Starts from pure ubuntu:24.04 (~29 MiB) with minimal CUDA 13.5 packages.
#   2. Compiles C++/CUDA Basalt-Ada (sm_89, qwen4exp) AND our standalone C++20 `qwen4-gateway`
#      (Anthropic /v1/messages SSE/thinking/tool_use + Key Issuer + Multi-Colab Pool Router).
#   3. Zero Python runtime in `rootfs` / `runtime` / `all-in-one` targets (`RootFS.Layers == 1`).

ARG UBUNTU_TAG=24.04
ARG CUDA_APT_VERSION=13-5
ARG CUDA_DOT_VERSION=13.5
ARG CUDA_RELEASE_LABEL=13.5.0
ARG CUDA_REPO_URL=https://developer.download.nvidia.com/compute/cuda/repos/ubuntu2404/x86_64

# ------------------------------------------------------------------ Stage 1: Minimal CUDA sm_89 + C++20 builder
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
        libcurl4-openssl-dev \
        ninja-build \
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

COPY CMakeLists.txt /tmp/qwen4-gateway/CMakeLists.txt
COPY cpp /tmp/qwen4-gateway/cpp

RUN cmake -S /tmp/qwen4-gateway -B /tmp/qwen4-gateway/build -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DQWEN4_BUILD_TESTS=OFF \
    && cmake --build /tmp/qwen4-gateway/build -j"$(nproc)" \
    && cp /tmp/qwen4-gateway/build/qwen4-gateway /opt/basalt/bin/qwen4-gateway \
    && strip --strip-unneeded /opt/basalt/bin/qwen4-gateway

# ------------------------------------------------------------------ Stage 2: Zero-Python minimal runtime rootfs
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
        libcurl4t64 \
        libgomp1 \
        libswscale7 \
    && ln -sfn "/usr/local/cuda-${CUDA_DOT_VERSION}" /usr/local/cuda \
    && printf "/usr/local/nvidia/lib\n/usr/local/nvidia/lib64\n/usr/local/cuda/lib64\n/usr/local/cuda/targets/x86_64-linux/lib\n" > /etc/ld.so.conf.d/nvidia.conf \
    && mkdir -p /opt/basalt/data/profiles /data/profiles /models

COPY --from=builder /opt/basalt/bin                  /opt/basalt/bin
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
        /tmp/*

# ------------------------------------------------------------------ Stage 3: Optional all-in-one 1-layer offline target
FROM rootfs AS rootfs-all-in-one
COPY models/ /models/

FROM scratch AS all-in-one
ARG CUDA_RELEASE_LABEL
COPY --from=rootfs-all-in-one / /

ENV PATH=/opt/basalt/bin:/usr/local/nvidia/bin:/usr/local/cuda/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
    LD_LIBRARY_PATH=/usr/local/nvidia/lib:/usr/local/nvidia/lib64:/usr/local/cuda/lib64 \
    NVARCH=x86_64 \
    CUDA_VERSION=${CUDA_RELEASE_LABEL} \
    NVIDIA_PRODUCT_NAME=CUDA \
    NVIDIA_VISIBLE_DEVICES=all \
    NVIDIA_DRIVER_CAPABILITIES=compute,utility \
    NVIDIA_REQUIRE_CUDA="cuda>=13.0" \
    HOME=/data \
    BASALT_PORT=18080 \
    BASALT_MAX_CONTEXT=262144

EXPOSE 18080

HEALTHCHECK --interval=30s --timeout=5s --start-period=120s --retries=3 \
    CMD curl -fsS "http://127.0.0.1:${BASALT_PORT:-18080}/health" >/dev/null || exit 1

ENTRYPOINT ["/usr/local/bin/docker-entrypoint.sh"]

# ------------------------------------------------------------------ Stage 4: Default single-layer zero-Python runtime target
FROM scratch AS runtime
ARG CUDA_RELEASE_LABEL
COPY --from=rootfs / /

ENV PATH=/opt/basalt/bin:/usr/local/nvidia/bin:/usr/local/cuda/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
    LD_LIBRARY_PATH=/usr/local/nvidia/lib:/usr/local/nvidia/lib64:/usr/local/cuda/lib64 \
    NVARCH=x86_64 \
    CUDA_VERSION=${CUDA_RELEASE_LABEL} \
    NVIDIA_PRODUCT_NAME=CUDA \
    NVIDIA_VISIBLE_DEVICES=all \
    NVIDIA_DRIVER_CAPABILITIES=compute,utility \
    NVIDIA_REQUIRE_CUDA="cuda>=13.0" \
    HOME=/data \
    BASALT_PORT=18080 \
    BASALT_MAX_CONTEXT=262144

EXPOSE 18080

HEALTHCHECK --interval=30s --timeout=5s --start-period=120s --retries=3 \
    CMD curl -fsS "http://127.0.0.1:${BASALT_PORT:-18080}/health" >/dev/null || exit 1

ENTRYPOINT ["/usr/local/bin/docker-entrypoint.sh"]
