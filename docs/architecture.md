# InferDeck Alpha V2 architecture

InferDeck is one native gateway process that admits, loads, executes, observes, and unloads local AI models. It does not proxy another inference server and does not launch runtime subprocesses.

## System shape

```text
OpenAI clients                           React dashboard
          │                                    │
          └──────── HTTP + SSE ────────────────┘
                               │
                    apps/inferdeck-gateway
                  validation · auth · streaming
                               │
               ┌───────────────┴───────────────┐
               │ shared priority/aging queue   │
               │ cancellation · 30s admission  │
               └───────────────┬───────────────┘
                               │
                     BackendCoordinator
          residency · slot capacity · VRAM fit · eviction
                               │
                         ModelRegistry
                  runtime-keyed native factories
                               │
       ┌───────────────┬───────┴────────┬──────────────┐
       │ llama.cpp     │ stable-        │ whisper.cpp  │ sherpa-onnx
       │ text/embed    │ diffusion.cpp  │ STT          │ TTS
       │ Vulkan        │ Vulkan         │ GPU          │ CPU/CUDA
       └───────────────┴────────────────┴──────────────┘
```

All backends implement `IBackend`, which owns lifecycle and capacity:

- immutable model/runtime/modality/capability metadata;
- load and unload;
- loaded state and estimated VRAM;
- slot acquire/release and optional slot resizing.

Modality interfaces add only their execution contract:

- `IModel` for chat and Responses;
- `IEmbeddingBackend` for embeddings;
- `IImageBackend` for image generation;
- `IAudioGenerationBackend` for music generation;
- `ISpeechBackend` for text-to-speech;
- `ITranscriptionBackend` for speech-to-text.

Routes dispatch through the coordinator and a typed modality interface. They never cast directly to a concrete runtime.

## Request lifecycle

1. The route validates and bounds the complete request before admission.
2. The shared coordinator queue records model, priority, arrival time, deadline, cancellation callback, and any client-scoped voice-session reservation.
3. The head request asks the resource planner to make its model resident.
4. The planner uses fresh observed GPU usage and total VRAM, capped by the configured budget and safety margin. It falls back to declared footprints when telemetry is stale or unavailable. It may keep the current residents, shrink idle calibrated slot pools, evict an idle resident, or reject the request.
5. A slot increments the per-model and global active-request counts. Inference runs without holding the coordinator mutex.
6. Client disconnect or dashboard cancellation reaches the native runtime callback.
7. The route streams or returns output, records metrics/SQLite/EventBus activity, releases the slot, and leaves model residency to policy.

This lifecycle is shared by text, embeddings, image, music generation, TTS,
and STT. A swap or load does not create a second modality-specific queue.
Resident models with independent admission pools may execute at the same time.

Successful STT reserves the configured default conversation model for the same client through the STT-to-chat hand-off. The matching chat runs at media priority, and TTS releases the reservation. `gateway.voice_session_grace_ms` bounds abandoned sessions; The reservation needs both `X-InferDeck-Voice-Session` (8 to 128 letters, digits, `-`, `_` or `.`) and a Bearer token on each request; without both there is none.

Long recordings: `POST /v1/audio/transcriptions` accepts up to `gateway.transcription_max_body_mb` (default 200 MB) and 4 hours of audio. The request stays synchronous. The gateway decodes the file, then transcribes it in 30-second chunks split at the quietest point (Parakeet drops speech after a minute or more of silence inside one long chunk), passing the tail of the previous chunk as the initial prompt, and returns the merged transcript. The model slot is released and re-acquired between chunks so other requests are served fairly. A client must therefore allow a read timeout proportional to the audio length; a 1-hour recording can take many minutes on CPU. `gateway.transcription_upload_timeout_ms` (default 600000) bounds only the upload of an authorized `/v1/audio/transcriptions` request; all other requests keep the 30 s read deadline. `gateway.transcription_decoded_budget_mb` (default 1024) bounds decoded audio held in memory; excess requests get `503` with `Retry-After`. `gateway.speech_admission_timeout_ms` (default 30000) bounds STT and TTS slot and decode waits; loading a non-resident speech model has its own 5-minute budget. A short STT request can still time out behind a running chunk of a long one: later chunks wait at most 10 minutes and queue one priority level below foreground requests, so a waiting foreground request goes next, but a running chunk is not preempted. There is no asynchronous job mode.

Priority is preemptive at queue and swap boundaries. A native backend load that has already begun remains non-preemptive because model libraries do not expose a safe generic cancellation point; CPU voice can still run, and the reserved conversation model is selected at the next safe swap boundary.

## Residency and automatic expansion

`BackendCoordinator` can keep multiple models resident when their actual
headroom fits. The gateway refreshes used and total VRAM from telemetry; a
sample expires after three seconds and every load, unload, or slot resize
invalidates it. Live headroom is used only when every resident GPU runtime can
account for its future peak. Otherwise the planner uses the more conservative
of declared availability and observed pressure with the incomplete runtime's
full declared footprint reserved.
`gateway.vram_budget_mb` caps hardware detection and
`gateway.vram_safety_margin_mb` defaults to 2048 MB (room for the Windows desktop and login screen) and may be set to 0. It reserves GPU headroom only; host/system memory reserve is separate.
With fresh telemetry, `other_process_used = max(0, observed_used -
own_resident)`, where `own_resident` is the sum of InferDeck's resident
estimates (a complete-accounting runtime's estimate minus its pending
reserve; an incomplete-accounting runtime's full estimate). The margin covers
other-process usage rather than adding to it: live availability is
`min(budget, total) - observed_used - max(0, margin - other_process_used) -
pending reserves`, so the effective desktop reserve is
`max(margin, other_process_used)`. Incomplete-accounting runtimes still
reserve their full declared estimate on top of observed usage, and the result
is capped by declared availability. With a 32476 MB budget, a 2048 MB margin,
and 750 MB of desktop usage, 30428 MB remains available. An overestimated
resident (observed below its estimate) yields zero other-process usage and
keeps the full margin. Trade-off: growth of an underestimated resident beyond
its estimate is indistinguishable from other processes and is counted as
other-process usage, so it can absorb the margin; the observed usage itself is
still subtracted in full.

Lazy native runtimes reserve their declared peak beyond memory already retained
by the runtime. This prevents an unloaded phase from being double-spent while
allowing warmed modules already present in the observed usage to count once.
Execution uses independent per-model slots and does not hold the coordinator
mutex. Lifecycle loads, resizes, and evictions remain serialized because
overlapping native model initialization is unsafe.

For a resident model with calibrated `vram_fixed_mb` and `vram_per_slot_mb`, the planner may reduce slots down to `min_slots`. It never guesses slot savings.

- **Shrink or evict:** idle models on the same graphics card are considered least recently used first. A model is shrunk to the largest slot count that makes room. If no slot count is enough, it is unloaded and the next model is considered.
- **Grow back:** a shrunk model grows to `n_slots` when the requests running and waiting would finish sooner that way, after counting the reload and re-reading the prompts. Time already lost waiting for a slot is added to the saving and fades over about 10 minutes. Until then, requests wait for a free slot. Growing needs the model to be idle, so its new requests are held back for a limited time once it pays; other models keep serving. An idle co-resident model is evicted only when its VRAM is needed, nothing is queued for it, and its own reload is counted in the cost.

Active models are not resized or evicted. If preparation fails, the coordinator preserves or restores the previous usable residency where possible and returns a typed error.

Automatic unified context pooling is measured and bounded. It preserves each request context limit, shares capacity within a model, and may reclaim idle slot cache. Recreating an idle context keeps model weights and a vision projector resident but clears that slot cache. Active slots are protected.

Enable automatic fit on an individual model entry with `kv_unified: true`,
`context_pool_auto: true`, and `context_pool_size: 0`. Keep `context_size` as
that model's per-request limit. Add `concurrency_auto: true` to derive sequence
capacity from available hardware instead of limiting requests to `n_slots`.
Without that option, `n_slots` remains the concurrency limit.

Automatic concurrency first fits the largest number of complete request contexts,
then uses remaining memory for additional independent sequences sharing that pool.
Both target and MTP memory are included. The backend sequence limit and batch size
bound the search. Admission uses the fitted capacity and each request's actual
prompt/output reservation, rather than the model's configured concurrency limit.
A short request can therefore run alongside more peers than full-length requests.
The ceiling is fitted when loading; active contexts are not rebuilt to grow it. A fixed-slot automatic pool that lent context to a co-resident model is rebuilt to its full fit once that model is evicted; see the co-residency section of `configuration-schema.md`.
Dashboard model status exposes `concurrency_auto` and `context_pool_capacity`, with
`n_slots` reporting the fitted capacity while resident. Recurrent/MTP state still
has a per-sequence cost. This is not shared KV between different models.

For a manually bounded pool, disable `context_pool_auto` and set a positive
`context_pool_size`. Automatic mode and a fixed pool size are mutually exclusive.

The pool is shared storage for independent sequences within one model. Different
models retain separate weights and KV tensors. Physical fit accounts for target,
draft and execution buffers; it does not promise every slot its maximum context
simultaneously. Requests wait when their reserved prompt/output capacity cannot
fit. Idle context reclamation can save a model reload but discards its cached
conversation state; later requests may need prefill again.

The dashboard's Settings > Configuration & recovery page exposes the VRAM
reserve. Saving it reloads configuration. Zero disables the extra GPU reserve;
it does not disable allocation checks or the separate host-memory budget.


When no VRAM budget is known, the coordinator retains the conservative single-resident swap behavior.

## Runtime registration

The registry maps a YAML runtime id to a factory. The gateway links no runtime: each one, including `llama_cpp`, is a provider DLL in `providers/<runtime>/` (see [providers.md](providers.md)). `/api/inferdeck/v1/models` reports `runtime_available`; attempting to load a runtime whose DLL is missing returns `runtime_unavailable` instead of starting a fake backend.

This boundary supports additional in-process providers. vLLM is intentionally excluded because it requires a Python/CUDA service and conflicts with the no-subprocess/no-proxy requirement. A future provider must expose a native C/C++ library, implement `IBackend` plus the relevant modality interface, and use the same coordinator.

## API surface

OpenAI-compatible routes:

- `POST /v1/chat/completions`
- `POST /v1/responses`
- `POST /v1/embeddings`
- `POST /v1/images/generations`
- `POST /v1/audio/speech`
- `POST /v1/audio/transcriptions`
- `GET /v1/models`

InferDeck data-plane routes:

- `POST /api/inferdeck/v1/audio/generations`

`strict_openai` is the only Core profile. It owns no non-OpenAI protocol.
OpenAI-derivative routes use a separate disabled-by-default compatibility
prefix, while InferDeck-specific contracts remain under `/api/inferdeck/v1`.

InferDeck control routes cover model load/unload, swap status/cancellation,
dashboard image/music generation, media job cancellation and output retrieval,
metrics, history, configuration, model aliases, and the model store. Dashboard
live state uses one SSE connection; there is no WebSocket layer.

`GET /api/inferdeck/v1/health` reports `status: "degraded"`, `compute_degraded: true`, `reason: "gpu_unavailable"` and `degraded_models` when a GPU-configured llama.cpp model loaded but no GPU backend device exists, so it silently runs on CPU. `ok` stays true for this case so deploy scripts keep working; `ok: false` is reserved for unhealthy models (`reason: "execution_unhealthy"`) and the GPU-lost backoff (`reason: "gpu_lost_backoff"`, highest precedence). The load is not failed when the model fits in free system memory with 4 GB to spare; the gateway logs WARN `llama_gpu_unavailable_cpu_fallback`. A larger model is refused with `llama_gpu_unavailable_load_refused`, because a 27B model on the CPU takes about 30 GB of RAM. Providers expose this through `INFERDECK_QUERY_COMPUTE_DEGRADED`; older providers are never degraded.

Responses is stateless. Storage/background/conversation parameters are rejected rather than silently retained.

## Model store

The model store uses Hugging Face metadata and resolver endpoints through native WinHTTP. A background job downloads to a confined `.partial` path, supports HTTP Range resume and cancellation, checks free disk space, validates exact size and SHA-256, atomically finalizes the artifact, then updates `installed.json` and the runtime registry. Sherpa ONNX repositories are staged and validated as complete multi-file bundles before a single directory rename makes them visible. A partial or corrupt artifact is never registered.

Removal is limited to store-managed paths. Loaded or active models cannot be removed. Archive moves a managed artifact into `model_store.archive_root`; permanent delete removes it after an explicit dashboard confirmation.

Offload is separate from archive: it moves a registered model's files to `model_store.offload_root` and keeps the model registered. `GET model-store/storage` lists candidates coldest first with transfer progress; `POST model-store/offload` and `restore` take `{"models": [...]}`; `POST model-store/transfers/:id/cancel` stops one. A single worker copies, re-reads and compares SHA-256 before any local file is deleted. Every model can be moved: at commit `BackendCoordinator::run_after_unloading` unloads loaded models with lifecycle locks held, and a model with running requests makes the transfer wait without copying again. Interrupted copies continue from `<destination>.partial`, failures from an unavailable NAS or disk are retried with backoff, and unfinished transfers are persisted in `transfers.json`. `POST model-store/nas` sets the folder and login without a reload. Finished NAS copies are never deleted. A request for an offloaded model returns 503 `model_restoring` with `Retry-After` and starts the restore, or 503 `model_offloaded` when auto swap is off.

## Configuration

`config/gateway.yml` remains the only active configuration source. The dashboard retrieves a secret-masked document and an optimistic revision. Common controls modify the YAML document while retaining comments and unknown keys; the full editor covers all settings. The server restores unchanged secret sentinels, validates the complete document, atomically replaces the active file, and applies it through the gateway's graceful in-process reload loop.

Model entries contain runtime-neutral fields plus an optional `artifacts` map for runtime-specific files. Native examples and build pins are in `docs/alpha-v2-native-runtimes.md`.

Per-model `prompt_price_per_million`, `cached_prompt_price_per_million`, and `completion_price_per_million` values are the server-owned token-pricing source. The pricing endpoint merges those values over packaged defaults, applies target pricing to model aliases, and the dashboard reports when neither source defines a model price.
Configuration schema, optimistic revisions, atomic persistence, secret restoration, and reload recovery are defined in [configuration-schema.md](configuration-schema.md).
Packaged pricing may define `legacy_cached_prompt_ratio` and `legacy_cached_prompt_before` for model history created before cache-hit accounting was available. Recorded cache counts always take precedence, and the estimate applies only to zero-cache usage before the configured date.

Stable aliases are stored in the root `model_aliases` sequence and managed through `/api/inferdeck/v1/model-aliases`. An alias points directly to a concrete registry model and captures its minimum context and required capabilities as a compatibility contract. Retargeting is rejected when the new concrete model cannot satisfy that contract. Discovery and request metrics preserve both the requested alias and resolved concrete model.

`GET /api/inferdeck/v1/models` describes every model and alias. Each entry carries a `limits` object in tokens: `context_tokens` is the per-request window shared by prompt and output, `max_input_tokens` and `max_output_tokens` are hard ceilings (a request's real output ceiling is the context left after its prompt), and `default_output_tokens` is the limit applied when a request omits one, or `null` when generation may fill the remaining context. An alias entry keeps its stable `id`, reports the current concrete model in `resolved_model`, and copies that model's `limits`, capabilities, and `has_vision`, so the values change as soon as the alias is retargeted. `alias_contract` holds the alias's own minimum (`required_context_tokens`, `required_capabilities`), which can be lower than the target's limits. When an alias has `fallbacks`, `resolved_model` is the candidate a request would use now, and `limits`, `capabilities` and `has_vision` are the values every candidate guarantees: the smallest context and the shared capabilities. A client limit set from them holds whichever candidate serves the request. `reasoning` is shared the same way: only efforts every candidate accepts are listed. Alias names are matched exactly first, then ignoring case when only one alias matches.

`GET /v1/models` stays limited to the four OpenAI fields (`id`, `object`, `created`, `owned_by`) under the strict OpenAI namespace and never reveals residency; clients that need targets and limits read `GET /api/inferdeck/v1/models`, which is what the OpenCode exporter consumes.

Each model can enable `optimization.schedule` with `window_start` and `window_end` in `HH:MM`. The default window is 03:00–04:00 in the gateway host's local timezone. A scheduled benchmark starts at most once per local calendar day and only while the request queue is idle, no swap is active, and GPU utilization is at most 20 percent. The dashboard exposes the server timezone plus next and last run status.

## Dashboard model management

Model Settings owns runtime, capacity, pricing, sampler, and optimization controls. A completed optimization run is only a recommendation until the user selects **Use these values** and saves; **Discard results**, **Rerun**, closing, and cancellation never alter the active profile. Icon-only load, unload, settings, and close actions expose keyboard focus, accessible names, and tooltips.

Each AI section owns a route-scoped Model Store with Discover, Downloads, and Installed views. Discover queries Hugging Face for locally compatible artifacts, defaults to trending results, and supports search, popularity or recency sorting, gated-model opt-in, and relevant runtime or VRAM filters. Repository inspection revalidates the exact standalone artifact or complete native bundle before installation. Moving to the NAS and permanent delete are explicit, confirmed actions; permanent delete refuses loaded or active models. The Storage page offers the same moves on a map of every drive.

## Post-training boundary

InferDeck currently implements GGUF quantisation, not fine-tuning. A
control-plane request starts one background call to llama.cpp's public
`llama_model_quantize` API. The source must be an unloaded, managed, regular
GGUF file inside the model-store root. The destination is server-derived inside
that root, written as a new partial artifact, hashed, finalized without
overwrite, added to the manifest, and registered as a separate model. Q4_K_M,
Q5_K_M, Q6_K, and Q8_0 are supported. Requantisation is disabled.

The upstream call has no progress or cancellation callback, so the API reports
the job as non-cancellable and shutdown waits for it to finish. Full-model FP32
training in the vendored example remains experimental, and the public backend
does not expose a compatible LoRA training and save path. The capability route
reports fine-tuning as unavailable rather than presenting an unsafe workflow.

Quantisation atomically owns the shared CPU maintenance resource from admission
until either installation or failure. This blocks competing CPU-backed model
work, configuration mutation, and new background leases while leaving
GPU-backed inference eligible. Background availability reports `maintenance`
with a suggested report-back time. The measured benchmark and quantisation
workers release only reservations they own, so one maintenance subsystem cannot
clear the other's resource state.

## Throughput and usage semantics

- One canonical request record feeds in-memory metrics, the SQLite ledger,
  structured completion logs, and `request` SSE events. It carries the request
  ID, principal class, endpoint/profile, modality, requested and resolved model,
  outcome, phase timings, token classes, and modality-specific usage units.
- The request ID echoed in `X-Request-Id` is the correlation key for access
  logs, completion logs, SQLite rows, and SSE events.
- **TPS** is generated tokens divided by scheduler-measured generation time; prompt prefill is excluded.
- **Prompt processing** is uncached prompt tokens divided by the scheduler-measured prefill interval.
- **Peak TPS** and peak prompt-processing speed are maxima from comparable successful requests with measured phase timings, never configured estimates.
- A missing duration produces an unavailable dashboard value rather than a fabricated zero-speed measurement.

The Text usage range selector drives the chart, summary totals, per-model requests and tokens, weighted throughput, peaks, and cost through the same hourly, daily, or monthly buckets. The table headers are keyboard-sortable, expose `aria-sort`, start alphabetically for model names and highest-first for numeric columns, and reverse on a second activation. Lifetime data is only shown where it is labelled lifetime.

SQLite uses WAL mode and schema version 4. Schema 4 adds swap identity fields. Before migration, SQLite creates a `stats.db.backup-v<old-version>` backup with `.backup` and applies the migration in one transaction. Older binaries reject newer schemas. Rollback must restore the matching executable, configuration, and database; post-backup history is lost, so preserve the newer database separately.
Prepared insert statements remain open for the database lifetime. Dashboard
lifetime totals are folded from the same all-time daily buckets used by cost
views, so lifetime and date-aware cache pricing cannot diverge. Diagnostic jobs
accept `protocol_profile` and `endpoint` filters.

## Persistence boundary

InferDeck persists operational data only:

- configured and store-installed model artifacts;
- model-store manifest and partial downloads;
- YAML configuration;
- request/swap metrics and logs.

Generated images and music are retained in a 100-job, 2 GB bounded media
history beside the configured stats database. Synthesized speech, uploaded
audio, transcripts, chat output, and Responses state remain request-scoped and
are not retained.

## Concurrency invariants

- Inference never runs while holding the coordinator mutex.
- Unload drains active requests before destroying a backend.
- Slot release is idempotently owned by the route or stream state, never both.
- Streaming state outlives both its inference thread and HTTP provider.
- Native cancellation callbacks must terminate work and release GPU capacity.
- Non-cancellable llama.cpp quantisation is limited to one job and joined on
  shutdown so a partial model is never presented as installed.
- stable-diffusion.cpp generation is serialized while its upstream progress callback remains process-global.
- acestep.cpp music generation uses one slot and strict module eviction; jobs
  are serialized across ACE-Step models.
- Runtime absence is visible; no unavailable path returns synthetic success.

## Source layout

The source layout includes benchmark implementation modules and stream serialization and control YAML modules.

```text
OpenAI clients                           React dashboard
          │                                    │
          └──────── HTTP + SSE ────────────────┘
                               │
                    apps/inferdeck-gateway
                  validation · auth · streaming
                               │
               ┌───────────────┴───────────────┐
               │ shared priority/aging queue   │
               │ cancellation · 30s admission  │
               └───────────────┬───────────────┘
                               │
                     BackendCoordinator
          residency · slot capacity · VRAM fit · eviction
                               │
                         ModelRegistry
                  runtime-keyed native factories
                               │
       ┌───────────────┬───────┴────────┬──────────────┐
       │ llama.cpp     │ stable-        │ whisper.cpp  │ sherpa-onnx
       │ text/embed    │ diffusion.cpp  │ STT          │ TTS
       │ Vulkan        │ Vulkan         │ GPU          │ CPU/CUDA
       └───────────────┴────────────────┴──────────────┘
```

## Request-aware context allocation

Models with `concurrency_auto` start with a small batch-aligned context pool. Each resident text request is rendered and tokenized before its lease is issued. Admission records prompt positions, output budget, context demand, and sequence demand. Requests that fit the current pool continue concurrently. If aggregate demand exceeds the pool, the coordinator waits for the model to become idle and grows context geometrically and adds sequence capacity as needed within the configured context and native sequence limits. Context recreation clears KV and recurrent caches; cache transfer is not transparent. An unspecified `max_tokens` uses the remaining requested context budget.
`slots` reports currently allocated sequence capacity and does not promise unlimited concurrency.
