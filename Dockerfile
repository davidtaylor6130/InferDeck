# syntax=docker/dockerfile:1
# InferDeck for Linux. See docs/platforms.md for the GPU options.
#   docker compose up --build
ARG BASE_IMAGE=ubuntu:24.04

FROM ${BASE_IMAGE} AS build
# CPU or VULKAN.
ARG INFERDECK_GPU_BACKEND=CPU
RUN apt-get update && apt-get install -y --no-install-recommends \
        autoconf automake bzip2 ca-certificates cmake curl g++ git libtool linux-libc-dev make nasm \
        ninja-build perl pkg-config python3 tar unzip zip \
    && if [ "$INFERDECK_GPU_BACKEND" = VULKAN ]; then \
        apt-get install -y --no-install-recommends glslc libvulkan-dev spirv-headers; fi \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY vcpkg.json ./
RUN git init -q /opt/vcpkg \
    && git -C /opt/vcpkg fetch -q --depth 1 https://github.com/microsoft/vcpkg \
        "$(sed -n 's/.*"builtin-baseline": "\(.*\)".*/\1/p' vcpkg.json)" \
    && git -C /opt/vcpkg checkout -q FETCH_HEAD \
    && /opt/vcpkg/bootstrap-vcpkg.sh -disableMetrics \
    && /opt/vcpkg/vcpkg install --x-install-root=/opt/vcpkg_installed --clean-after-build
COPY scripts scripts
RUN scripts/setup-audio-runtimes.sh /opt/runtimes > /opt/runtimes.args
COPY CMakeLists.txt VERSION LICENSE ./
COPY apps apps
COPY cmake cmake
COPY config config
COPY data data
COPY libs libs
COPY licenses licenses
# The .git folder is not in the build context, so pass "$(git rev-parse HEAD)" to record the revision.
ARG INFERDECK_BUILD_REVISION=0000000000000000000000000000000000000000
RUN cmake -S . -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_TOOLCHAIN_FILE=/opt/vcpkg/scripts/buildsystems/vcpkg.cmake \
        -DVCPKG_INSTALLED_DIR=/opt/vcpkg_installed \
        -DINFERDECK_GPU_BACKEND="$INFERDECK_GPU_BACKEND" \
        -DINFERDECK_BUILD_REVISION="$INFERDECK_BUILD_REVISION" \
        $(cat /opt/runtimes.args) \
    && cmake --build /build --target inferdeck-gateway inferdeck-provider-check \
    && mkdir -p /out/licenses \
    && cp -r /build/bin/inferdeck-gateway /build/bin/inferdeck-provider-check /build/bin/providers \
        /build/bin/static data LICENSE /out/ \
    && cp -r licenses/. /out/licenses/ \
    && find /out -type f \( -name '*.so' -o -name 'inferdeck-*' \) -exec strip --strip-unneeded {} +

FROM ${BASE_IMAGE}
ARG INFERDECK_GPU_BACKEND=CPU
RUN apt-get update && apt-get install -y --no-install-recommends ca-certificates curl libdrm-common libgomp1 libstdc++6 \
    && if [ "$INFERDECK_GPU_BACKEND" = VULKAN ]; then \
        apt-get install -y --no-install-recommends libvulkan1 libxext6 mesa-vulkan-drivers; fi \
    && rm -rf /var/lib/apt/lists/* \
    && useradd --uid 10001 --create-home inferdeck \
    && mkdir -p /data /models && chown inferdeck:inferdeck /data /models
COPY --from=build --chown=inferdeck:inferdeck /out /opt/inferdeck
COPY docker/gateway.yml docker/entrypoint.sh /opt/inferdeck/docker/
USER inferdeck
VOLUME ["/data", "/models"]
EXPOSE 11434
HEALTHCHECK --interval=30s --timeout=5s --start-period=30s \
    CMD curl -fsS http://127.0.0.1:11434/api/inferdeck/v1/health > /dev/null || exit 1
ENTRYPOINT ["/opt/inferdeck/docker/entrypoint.sh"]
