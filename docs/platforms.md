# Platforms

InferDeck runs on Windows, Linux (also in Docker) and macOS. Windows with an AMD
GPU is the main platform and the only one with releases. Build the others from
source.

CI builds and tests Windows, Linux and macOS. "Works" means a real request was answered.
On macOS no model has run yet.

## Runtimes

| Runtime | Windows x64 | Linux x64 | macOS arm64 |
|---|---|---|---|
| Gateway and dashboard | Works | Works, also in Docker | Builds, tests pass in CI |
| `llama_cpp` (text, embeddings) | Works, Vulkan | Works on CPU. Vulkan works on a software device, see [GPU status](#gpu-status) | Metal, builds, no model tested |
| `jev_style` (decisions) | Works, Vulkan | Builds, starts, no model tested | Metal, builds, no model tested |
| `stable_diffusion_cpp` (images) | Works, Vulkan | Builds, starts, no model tested | Metal, builds, no model tested |
| `ltx_video_cpp` (video) | Works, Vulkan | Builds, starts, no model tested | Metal, builds, no model tested |
| `ace_step_cpp` (music) | Works, Vulkan | Builds, starts, no model tested | Metal, builds, no model tested |
| `whisper_cpp` (transcription) | Works | Works on CPU, tested with a test model only | Builds, no model tested |
| `sherpa_onnx` (speech, transcription) | Works, CPU | Works, CPU | CPU, builds, no model tested |
| `zonos3` (speech, stored voices) | Works | Builds, starts, no model tested | Metal, not built yet |
| `windows_sapi` (speech) | Works | Not possible: SAPI is part of Windows | Not possible: SAPI is part of Windows |
| `radiance` (text) | Works, AMD HIP | Not possible: the engine is a Windows DLL and is not ported | Not possible: needs AMD HIP |

Linux arm64 has a pinned sherpa-onnx package and no x64-only code of our own, but
nobody has built it yet.

Other differences:

- **GPU readings.** Windows uses its performance counters. Linux reads AMD cards
  from the `amdgpu` driver and NVIDIA cards from the driver's NVML library. Each card
  has its own memory accounting, as on Windows. AMD names come from
  `/usr/share/libdrm/amdgpu.ids`, part of the package `libdrm-common`. macOS and other
  GPUs report nothing, so set `gateway.vram_budget_mb`, or the gateway keeps one model
  loaded at a time.
- **NAS storage.** Only Windows signs in to the share. On other systems, mount the
  share yourself, set `model_store.offload_root` to a folder inside the mount and leave
  the login empty. Use a folder that exists only on the NAS: an unmounted mount point
  looks like an empty folder on the local disk.
- **Service.** The NSSM scripts and the crash log with a stack trace are for
  Windows. Use Docker, systemd or launchd elsewhere; the system records crashes.
- **Paths.** `config/gateway.yml` contains Windows paths. Use your own file on other
  systems. `docker/gateway.yml` is a short starting point.

## GPU backends

`-DINFERDECK_GPU_BACKEND` selects one backend for the whole build. The default is
`VULKAN` on Windows, `METAL` on macOS and `CPU` on Linux.

| Value | For | Needs to build |
|---|---|---|
| `CPU` | Any machine | Nothing extra |
| `VULKAN` | AMD, Intel, NVIDIA | Windows: Vulkan SDK 1.4.309.0. Linux: `libvulkan-dev glslc spirv-headers` |
| `METAL` | Apple GPUs | Xcode |
| `CUDA` | NVIDIA | CUDA Toolkit. Configures, never built |
| `HIP` | AMD | ROCm. Not used by any release |

A model that names no `compute` uses the backend of the build. A CPU build runs a
model marked `vulkan_gpu` on the CPU, and the health route reports it as
`degraded`. Image and video profiles that name `vulkan` use the backend of the
build.

## Build on Linux

Ubuntu 24.04 (GCC 13) or newer:

```bash
sudo apt install autoconf automake cmake g++ git libtool nasm ninja-build pkg-config
git submodule update --init
git clone https://github.com/microsoft/vcpkg ~/vcpkg && ~/vcpkg/bootstrap-vcpkg.sh

cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE=$HOME/vcpkg/scripts/buildsystems/vcpkg.cmake \
  -DINFERDECK_BUILD_TESTS=ON $(scripts/setup-audio-runtimes.sh)
cmake --build build
ctest --test-dir build --output-on-failure -L "unit|integration"
build/bin/inferdeck-gateway -c my-gateway.yml
```

`setup-audio-runtimes.sh` downloads whisper.cpp and sherpa-onnx and prints their
CMake options. Leave it out to build without them. Providers are in
`build/bin/providers`, next to the gateway. If model downloads report a certificate
error, set `SSL_CERT_FILE` to the certificate bundle of your system.

## Build on macOS

Install Xcode, then `brew install autoconf automake cmake libtool nasm ninja` and
use the same commands. The build uses Metal.

## Docker

```bash
git submodule update --init
docker compose up --build -d
docker compose exec inferdeck grep token: /data/config/gateway.yml
```

Open `http://localhost:11434` and sign in with the control token from the last
command. The container sees every browser as a remote client, so it always asks.

- `/models` holds model files, `/data` holds the configuration, statistics and API
  keys. Both are volumes. Set `INFERDECK_MODELS=/path/to/models` to use a folder. The
  container runs as user 10001, which must be able to write there. To add read-only
  models, mount them as a subfolder such as `/models/shared`.
- The first start creates `/data/config/gateway.yml` with a random token. Edit it, or
  use the dashboard.
- The port is open to this computer only. To serve the network, set
  `INFERDECK_BIND=0.0.0.0` and `INFERDECK_ORIGIN=http://my-server:11434` (the address
  you type in the browser) before the first start, and set `auth.required: true` with
  an API key. After the first start, edit `control.origins` instead.
- The health check calls `/api/inferdeck/v1/health`.
- A CPU build needs a processor with AVX2.

### GPUs in Docker

| GPU | Command | The host needs |
|---|---|---|
| AMD, Intel | `docker compose -f docker-compose.yml -f docker/compose.vulkan.yml up --build -d` | The normal Linux driver and `/dev/dri`. Set `INFERDECK_RENDER_GID` to the result of `stat -c %g /dev/dri/renderD128` |
| NVIDIA | `docker compose -f docker-compose.yml -f docker/compose.nvidia.yml up --build -d` | The NVIDIA driver and the [NVIDIA Container Toolkit](https://docs.nvidia.com/datacenter/cloud-native/container-toolkit/latest/install-guide.html) |

Both use one Vulkan image, so ROCm and CUDA are not needed. Docker on macOS cannot
use the GPU; run the gateway directly there.

## GPU status

No real GPU has answered a request on Linux or macOS yet. Tested so far:

- Linux Vulkan: the llama.cpp provider builds and answers chat requests on Mesa's
  software Vulkan device. Real AMD, Intel and NVIDIA cards are untested, and so are
  the two Docker GPU files.
- Linux GPU readings: the AMD reader is tested with sample driver files, also for two
  cards. The NVIDIA reader is untested, and no machine with several cards has run
  models on Linux.
- `METAL` builds and passes the tests in CI, but no model has run on it.
- `CUDA`, and `HIP` on Linux, have never been built.

Test one real request of each type before you rely on a GPU build.
