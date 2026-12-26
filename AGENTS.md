# AGENTS.md — InferDeck 2.0

**For:** Future AI agents and developers working on this codebase.
**Read this first.** It saves you from re-deriving what the previous team learned.

## What is InferDeck?

A local AI gateway. One native executable (Windows first, also Linux, Docker and
macOS, see `docs/platforms.md`) that runs LLMs in-process via llama.cpp (Vulkan), exposes an OpenAI-compatible HTTP API on
`:11434/v1/`, and serves a React dashboard on `:11434/`.

**Hard constraint:** Everything in-process. NO subprocess. NO
`llama-server.exe` proxy. NO orphan processes. This is non-negotiable
because the user is on Windows and orphan `llama-server.exe` processes
have been a pain point.

"In-process" applies to every engine on this machine. A mesh peer is another
complete InferDeck installation on another machine, not a helper process.

## Project Structure

```
apps/inferdeck-gateway/       .exe entry: config load, deps wiring, /v1 routes,
                              static file serving, stats publisher thread
apps/dashboard/               React dashboard source (pnpm build:dashboard
                              outputs into apps/inferdeck-gateway/static/,
                              which is committed)
apps/benchmark-runner/        inferdeck-bench optimization harness
apps/model-tester/            Swap exerciser dev tool
apps/hardware-adlx-helper/    Optional ADLX helper for GPU telemetry

libs/foundation/              logging (spdlog), Result/Error, EventBus
libs/model/                   ModelRegistry + BackendCoordinator + IModel
libs/llama_cpp_wrapper/       LlamaCppModel — the live llama.cpp wrapper
libs/gateway/                 HTTP routes (routes.cpp), dashboard /api routes
                              (dashboard_routes.cpp), SSE, streaming sanitizer,
                              SwapTracker, auth, CORS, metrics builder
libs/observability/           GPU telemetry (PDH/DXGI), Metrics, SQLite StatsDb
libs/optimize/                In-house search (random + greedy) for inferdeck-bench
libs/provider/                Provider C ABI v1/v2 (provider_abi.h), shared codec, C++ SDK,
                              loader/adapter, echo examples, inferdeck-provider-check,
                              runtimes/ (every runtime's provider DLL entry + CMake)
libs/decision_runtime/        Jev-Style decision models (POST /v1/decisions)
libs/third_party/             llama.cpp (Vulkan) and other runtimes, pinned Git submodules

config/gateway.yml            Active config (only this one is read)
config/gateway.test-ralph.yml Small-model config for the mini-ralph harness (port 11435)
config/templates/             Corrected chat templates
data/pricing.json             Dashboard cost defaults, served via GET /api/inferdeck/v1/pricing
data/model-bundles.json       Multi-repo bundle recipes read by the model store

mcp/                          Optional Node MCP server (mcp/README.md)
Testing/                      mini-ralph.mjs streaming tool-call harness (do not
                              delete), contract tests and PowerShell checks
tests/integration/            Catch2 integration tests (mocked coordinator)
tests/parity/                 Parity with raw llama-server
tests/fixtures/               Realistic OpenAI request payloads (opencode/openwebui)
```

Deleted in the 2026-06 cleanup (see `docs/v2-cleanup-report.md`, history
has the code): the entire v1 stack (`apps/gateway-service`, `libs/core`,
`libs/backends`, `libs/vector_store`, `libs/tests`, `LlamaEngine.cpp`)
and the never-wired layers `libs/{scheduler,engine,sampling,messaging}`.
Queuing/LCP slot matching will be rebuilt against `BackendCoordinator`
when multi-backend support lands — do not resurrect the old layers.

## Build Commands

```bash
# Configure (one-time; add -DINFERDECK_BUILD_TESTS=ON for tests)
cmake -S . -B build -G "Visual Studio 17 2022" -A x64

# Build the gateway
cmake --build build --target inferdeck-gateway --config Release -j

# Linux and macOS: docs/platforms.md (Ninja, vcpkg, scripts/setup-audio-runtimes.sh)
# Docker: docker compose up --build

# Dashboard (output goes to apps/inferdeck-gateway/static/, commit it)
pnpm --filter dashboard build
```

## Test Commands

```bash
# C++ unit + integration (use -L, NOT -LE: vendored brotli registers
# hundreds of its own ctest entries that fail and are not ours)
ctest --test-dir build -C Release --output-on-failure -L "unit|integration"

# Dashboard unit tests
pnpm --filter dashboard test

# Streaming tool-call harness (starts nothing; needs a running gateway)
build/bin/Release/inferdeck-gateway.exe -c config/gateway.test-ralph.yml
GATEWAY_URL=http://127.0.0.1:11435 GATEWAY_MODEL=qwen2.5-coder-3b node Testing/mini-ralph.mjs
# Note: the 3B model is nondeterministic; a single FAIL on one iteration
# can be flake — rerun before assuming a regression.

# Parity (slow)
pwsh -File tests/parity/run.ps1 -BaselinePath tests/parity/baselines/<model>.jsonl

# MCP server
npm ci --prefix mcp && npm test --prefix mcp
```

## Deployment

The authoritative live boot target is the automatic LocalSystem NSSM service
`InferDeck`. Read
`HKLM:\SYSTEM\CurrentControlSet\Services\InferDeck\Parameters` directly:
`Application` is `C:\InferDeck\inferdeck-gateway.exe`, `AppDirectory` is
`C:\InferDeck`, and `AppParameters` is `-c config\gateway.yml`. Legacy
startup/logon/watchdog tasks and the old `InferDeckGateway` service are
disabled and are not deployment targets.

A deploy copies these from the same build (`build/bin/Release/`):

- `inferdeck-gateway.exe` and the DLLs beside it → `C:\InferDeck\`
- `providers/` (one `<runtime>/` folder per runtime DLL and the libraries it
  imports) → mirrored to `C:\InferDeck\providers\`, keeping the Radiance
  engine folders in `providers\radiance\engines\`
- `static/` → `C:\InferDeck\static\`
- `data/pricing.json` and `data/model-bundles.json` (from the repository) → `C:\InferDeck\data\`

The exe contains no runtime; without `providers\` every model is unavailable.
A single runtime can be swapped by replacing only its `providers\<runtime>\`
folder (docs/providers.md, Recipe B).

The gateway serves the dashboard from `executable_dir()/static`, so the
exe and its static dir must come from the same build. Replacing just the
exe makes the new gateway serve the old dashboard. The exe can't be
overwritten while running. Obtain explicit authorization, verify the service
and child PID, then stop only `InferDeck` before activation. Clear stale
hashed bundles in `static/assets/` so only the
current `index-*.js`/`index-*.css` remain.

## HTTP API

OpenAI-compatible (`/v1`):
- `POST /v1/chat/completions` — streaming + non-streaming, tool calls,
  with SSE chunks ending in `data: [DONE]`.
- `POST /v1/decisions` — typed questions with calibrated probabilities
  (`docs/decisions.md`).
- `GET /v1/models`, `GET /api/inferdeck/v1/health`, `GET /api/inferdeck/v1/metrics`, `GET /api/inferdeck/v1/stats/history`

The OpenAI-derivative compatibility profile is default-off. Its chat,
Responses, embeddings, and image-generation routes use
`/compat/openai-derivative/v1`. The `/v1` Chat Completions route forwards
`reasoning_content` in responses and accepts it in assistant history for
UAM/OpenCode. Other derivative fields remain on `/compat`. InferDeck Core owns
no non-OpenAI protocol.

Swap control:
- `POST /api/inferdeck/v1/swap/to/:name` — **async**: returns `202 {"status":"swapping"}`
  immediately (200 if already loaded, 404 unknown, 409 if a swap is running).
  Progress arrives as `model` events on the SSE stream.
- `POST /api/inferdeck/v1/swap/cancel` — requests cancellation of the in-flight swap.
- `GET /api/inferdeck/v1/swap/status` — loaded model, vram, active requests, SwapTracker state.

Dashboard (`/api/inferdeck/v1`, registered in `libs/gateway/src/dashboard_routes.cpp`):
- `GET /api/inferdeck/v1/status` — queue/swap/hardware/summary (incl. p50/p95 latency),
  tokenUsage, monthlyTokenUsage
- `GET /api/inferdeck/v1/jobs`, `GET /api/inferdeck/v1/logs`, `GET /api/inferdeck/v1/pricing` (serves data/pricing.json)
- `POST /api/inferdeck/v1/models/load` (async, same path as /api/inferdeck/v1/swap/to), `POST /api/inferdeck/v1/models/unload`
- `GET /api/inferdeck/v1/events/stream` — **SSE** (there is no WebSocket anywhere).
  Named events, each ~1Hz or on occurrence:
  - `stats`: gpu{utilizationPct,vramUsedMb,temperatureC,powerW}, loadedModel,
    activeRequests, swapping, lifetime counters, uptime
  - `model`: state=swapping|waiting|ready|failed|cancelled|unloaded, from, to, durationMs, error
  - `request`: model, tokens, durationMs, tokensPerSecond, status

## Architecture Quick Reference

Request flow for `/v1/chat/completions`:

1. `routes.cpp::handle_chat_completions` parses the OAI body
2. (optional) auto-swap via the tracked swap path
3. `BackendCoordinator::acquire_slot(model)` (blocks up to 30s)
4. non-stream: `coordinator.predict(...)`; stream: inference runs on a
   dedicated thread pushing `InferenceDelta`s through a cv-guarded queue
   consumed by httplib's chunked content provider (2s heartbeat `: \n\n`)
5. `LlamaCppModel` (libs/llama_cpp_wrapper) does template/tokenize/decode/sample
6. `record_request` writes Metrics + SQLite StatsDb and publishes a
   `request` event on the EventBus

Swap flow: `start_swap_async` (routes.cpp) → SwapTracker.begin →
detached thread → `coordinator.swap_to_cancellable` (drains active
requests, unloads, loads) → record + publish `model` event →
SwapTracker.end. main.cpp waits up to 120s for an in-flight swap at
shutdown.

Concurrency invariants:
- `BackendCoordinator::predict/predict_stream` must NOT hold `mutex_`
  during inference (fixed 2026-06; holding it froze /api/inferdeck/v1/status and
  second-slot acquisition for the whole generation).
- Slot acquisition increments `active_requests_`; `unload` drains it
  with a 30s timeout, so an IModel can't be destroyed mid-predict.
- `StreamState` is shared_ptr-owned by both the inference thread and
  the chunked provider; `finish_once` is idempotent via CAS.
- CPU STT/TTS native runtimes bypass GPU preparation. A successful STT request
  reserves the default chat model for that client through TTS; the bounded
  grace is configured by `gateway.voice_session_grace_ms`.
- Swap hysteresis (`gateway.swap_hold_ms`/`swap_quantum_ms`): a queued request
  whose load would evict a model used within the hold is not actionable until
  that model is cold or a quantum has passed since max(enqueue, warm model
  load). Without it, two agents on different large models swap on every turn.

## Providers

Read `docs/providers.md` before adding, upgrading, or swapping a runtime; it
has copy-paste recipes. `inferdeck-gateway.exe` links **no runtime**: every
runtime for every modality (llama_cpp, jev_style, stable_diffusion_cpp,
ltx_video_cpp, ace_step_cpp, whisper_cpp, sherpa_onnx, windows_sapi,
zonos3, radiance) is `<exe dir>/providers/<runtime>/<runtime>.provider.dll`, built
by `libs/provider/runtimes` into `build/bin/Release/providers/<runtime>/` whenever the
gateway target builds. Do not link a runtime library into the gateway or
`libs/gateway`; gateway features that need a runtime go through
`model::invoke_provider_operation` (GGUF quantize and GPU device listing call
the llama_cpp DLL). The build forces `BUILD_SHARED_LIBS=OFF`: each DLL carries
its own static llama.cpp/ggml, because Windows reuses an already-loaded
`ggml.dll` by base name. Runtime process init (such as the llama backend) happens
in each DLL's `init`, on the gateway startup thread. The C ABI is
`libs/provider/include/inferdeck/provider_abi.h` (v2 mirrors every
`IBackend`/`IModel`/media virtual; v1 still loads); C++ runtimes use the SDK
(`provider/sdk.hpp`, `INFERDECK_PROVIDER_SDK`), and the JSON wire format lives
only in `libs/provider/src/codec.cpp`. `query`, slot calls and
`request_cancel` run under the coordinator's global lock and must never block.
Validate DLLs with `inferdeck-provider-check`; `GET
/api/inferdeck/v1/providers` reports each runtime's DLL `origin` or
`not_installed`. Stub-backed ctest checks cannot see a native ABI mismatch, so
one real GPU request per modality is mandatory after a runtime upgrade.

## Platform code

- Operating system calls go through `libs/foundation/include/foundation/platform.hpp`
  (`platform_windows.cpp`, `platform_posix.cpp`). Do not add `#ifdef _WIN32` where the
  standard library or that header is enough.
- Providers export only their entry point outside Windows
  (`inferdeck_isolate_provider`). Without it, ELF shares ggml and logger state
  between providers.
- Never write `nlohmann::json value{other}`: GCC wraps `other` in an array, MSVC
  copies it. Use `=`.

## Design rules learned the hard way (do not regress)

- KV-cache reuse must use longest-common-prefix matching, never message
  count. Reference `server_prompt_cache` in vendored llama.cpp.
- Use `common_sampler_init` (`common/sampling.cpp`) rather than
  hand-rolling sampler chains that fight model defaults.
- Streaming sanitizers must be cursor-based (scan only new bytes) —
  the v1 O(n²) rescan was a real perf bug.
- Never hardcode `add_bos`; use `llama_vocab_get_add_bos(vocab)`.
- Tool-call JSON is parsed from sampler output, not regexed.

## Known open items

- Remaining owner decision: `gateway.auto_swap` defaults to enabled although
  the original design returned 503 when a requested model was not resident.
  Both behaviors are intentional and selected by configuration.

## Don'ts

- **NO subprocess.** Don't call `llama-server.exe`. Don't `system()` or `popen()`.
- **NO proxy design.** Use the llama.cpp library directly. The one exception is
  the mesh (ADR 0003): a gateway may relay a complete inference request to
  another InferDeck gateway listed in `mesh.peers`. It must never start that
  process, relay to `llama-server` or any other engine, split a request or model
  across machines, or relay a request that was itself relayed.
- **NO MMProj load on demand.** mmproj stays loaded for vision models.
- **MTP is adaptive, not globally concurrent.** The selected Qwen3.6-27B
  profile uses MTP for one runnable request, switches to ordinary continuous
  batching at two or more requests, keeps fallback sticky until each request
  ends, and resynchronises the paired caches before MTP resumes.
- **NO comments unless asked.**

## Dashboard

React 19 + Vite + Tailwind in `apps/dashboard/`. Four pages:
**Overview** (model card + swap progress/cancel, live SSE sparklines,
lifetime counters, activity feed), **Models** (registry table with
async load/cancel/unload, swap history), **Usage & Cost** (token/cost
graph, per-model table; price defaults come from `GET /api/inferdeck/v1/pricing`,
user overrides persist in localStorage under
`inferdeck:model-token-costs`), **System** (hardware meters, log
viewer).

State comes from one `EventSource('/api/inferdeck/v1/events/stream')` in
`src/gateway.tsx` with a connected/reconnecting/offline state machine
and a 30s `/api/inferdeck/v1/status` polling fallback. API base is same-origin
(`VITE_API_BASE` override for `pnpm dev`, which proxies /api and /v1
to :11434).

Build with `pnpm --filter dashboard build`; the output in
`apps/inferdeck-gateway/static/` is committed and copied next to the
exe post-build by CMake.

## Observability

- Requests: timestamp, model, prompt/completion tokens, duration, t/s,
  status, slot — in-memory `Metrics` + SQLite `StatsDb`
  (`observability.stats_db` path in gateway.yml) + `request` SSE event.
- Swaps: from, to, duration, success, error — same three sinks.
- GPU: PDH/DXGI polling (`telemetry_poll_ms`), optional ADLX helper for
  temperature/power (`observability.adlx_helper`).

## When Stuck

1. **Tool calls failing?** Check which process owns :11434 first
   (`Get-NetTCPConnection -LocalPort 11434`); a stale process serving the
   old code has burned hours before.
2. **Slow first token?** LCP miss — check prompt-cache behavior in
   llama_cpp_model.cpp.
3. **Swap stuck?** `GET /api/inferdeck/v1/swap/status`, then `POST /api/inferdeck/v1/swap/cancel`.
   Partial state after a cancel is acceptable; the next swap re-unloads.
4. **Dashboard frozen during generation?** That bug was the coordinator
   holding `mutex_` across predict — do not reintroduce it.
5. **ctest reports hundreds of failures?** You ran `-LE e2e` and hit
   vendored brotli's tests. Use `-L "unit|integration"`.
