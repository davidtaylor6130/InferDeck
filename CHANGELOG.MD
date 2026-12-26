# InferDeck - Changelog

## [Unreleased]

### Added
- InferDeck builds and runs on Linux and in Docker. It also builds on macOS
  with Metal, where no model has run yet. [docs/platforms.md](docs/platforms.md) lists what works on each system.
- `INFERDECK_GPU_BACKEND` also accepts `CPU`, `METAL` and `CUDA`, and models accept
  `compute: metal_gpu`. Windows builds still use Vulkan by default.
- On Linux every AMD and NVIDIA card has its own memory accounting, and models can
  move to a mounted NAS folder.
- Several InferDeck machines can share work. With a `mesh` block, a machine passes a
  whole request to another one that finishes it clearly earlier or is the only one with
  the model. It is off by default. See [docs/mesh.md](docs/mesh.md).

## [1.7.0] - 2026-12-25

### Upgrading
Replace the same files as for 1.6.0. `providers\zonos3\` is new. No setting was
removed. Two model settings are now refused:
- `draft_model` on a Radiance model, whose drafter is inside the `.rad` file.
  Remove it first, because the gateway does not start with it.
- `data_dir` on a VITS voice, which then does not load. sherpa-onnx 2 dropped
  espeak-ng, so use a voice with a lexicon.

### Added
- ZONOS3-Mini speech, as the `zonos3` runtime for `/v1/audio/speech`. See
  `docs/zonos3.md`.
- With several graphics cards, InferDeck chooses the card for each load: one with
  room, or the one whose models have been unused the longest. Each card has its
  own memory accounting, so loading a model on one card does not shrink or unload
  a model on another. A `device` setting per model, such as `device: "RTX 2060"`,
  overrides the choice.
- The status API lists every graphics card under `hardware.gpus`.
- A Storage page shows every drive as a bar of its models. Select any model, also a
  default or loaded one, and move it to a NAS folder or bring it back. The folder
  and its login are set on the same page and tested before they are saved.
- A local file is deleted only after its NAS copy was read back and matched. A
  loaded model keeps serving during the copy. A request for a moved model starts
  the copy back and returns 503 `model_restoring` with the progress.
- An interrupted move continues from its partial copy, also after a restart. While
  the NAS or disk is unavailable it shows as paused and tries again by itself.
- Moving, removing or deleting the last model of a kind first warns that the
  function stops working.
- A Voices page plays each ZONOS3 voice and makes a new one from a file or a
  recording. Recording needs HTTPS or localhost.
- The Health page shows which model uses how much of each graphics card.
- `speech-to-text` and `text-to-speech` aliases in the example configuration, so
  the model behind them can change without changing the apps.
- ZONOS3 can speak with a voice made from a 5 to 60 second clip, through
  `/api/inferdeck/v1/voices`. Adding a voice requires a consent statement.

### Changed
- No model is kept in memory permanently. `residency: always` is read as
  `on_demand`: the model loads on first use and unloads after 10 idle minutes.
  With `gateway.auto_swap` off, a model you load stays until you unload it.
- ZONOS3 accepts `default` and the OpenAI voice names, and speaks them with its
  configured voice.
- Long recordings are transcribed in 30-second pieces instead of 60, which is
  faster with Parakeet. The example configuration adds Parakeet Ultra.
- Model lists say "Runs on CPU" instead of a graphics card memory size.
- The dashboard's Dictation section is now Dictation (speech to text) and Speech
  (text to speech), and LLM is called Text.
- The dashboard's Archive action is replaced by moving the model to the NAS.
- Alerts are tinted boxes, repeated row actions are icons, and every tooltip uses
  the dashboard's own style.
- When memory is short, the least recently used idle model gives it up first. A
  model with `vram_fixed_mb` and `vram_per_slot_mb` set loses only as many slots
  as needed, and is unloaded only when that is not enough.
- A model is never spread over several graphics cards.
- llama.cpp `a4e5552db` to v1.2.0; sherpa-onnx 1.13.2 to 2.0.4; whisper.cpp to
  1.9.6; acestep.cpp to `dea01b49`.
- The model store lists `.rad` files.

### Fixed
- A transcription model that detects the language itself no longer returns empty
  text.
- Supertonic stops soon after a request is cancelled.
- Radiance `dflash2` no longer needs a `draft_model` (#228).
- Radiance engine `ac41617a` no longer takes system memory while it serves. Before,
  more requests at once could stop Qwen4 with "out of memory" when Windows had less
  than 1 GB of RAM available.
- A missing TEMP folder fails a Radiance load instead of ending the gateway (#229).
- A graphics card lost during cleanup restarts the service like any other loss
  (#198).
- The usage pages count alias requests on the model that served them, and no
  longer list a different spelling of a model name as an alias (#224).
- A configured memory budget no longer exceeds the card that is fitted.
- A NAS or archive folder that is offline no longer stops the gateway from
  starting.

## [1.6.0] - 2026-12-23

### Upgrading
Replace `inferdeck-gateway.exe`, the DLLs beside it, `providers\` and `static\`,
and copy `data\pricing.json` and `data\model-bundles.json`. Keep your own
`config\` folder and your Radiance engine folders in
`providers\radiance\engines\`. No setting was removed.

The gateway now checks every config value when you save. Before this, it could
accept an active profile with an invalid value and then ignore it. The
configuration section on the Health page shows whether your profile is in use.

### Security
- Requests for dashboard files can no longer make the gateway open a path
  outside `static\`, including a network share. Before this, anyone who could
  reach the port could make the service contact another machine.
- A web address with an encoded line break can no longer add false log lines.
- The dashboard development server listens on this computer only.

### Changed
- Saving a config, alias or model change waits up to 120 seconds for running
  responses to finish before the reload. New requests get 503 during that time.
- `gateway.log` rotates at 20 MB and keeps 5 files. Successful polling requests
  are logged at debug level.
- `finish_reason` is `length` when a tool call was cut by the token limit.
  Responses reports the same case as `incomplete`.
- Voice jobs no longer push images, music and videos out of the media history.
- The dashboard asks before you leave with unsaved settings or a running
  generation, and before it starts a benchmark.
- "Month" on the image, music, video and decision usage pages means the last
  30 days, as on the other usage pages.
- The MCP `generate_music` tool accepts up to 136 seconds, the longest track it
  can return. `generate_image` accepts up to 8 megapixels across all images.

### Fixed
- Chat streams start with the assistant role, which the OpenAI SDK stream
  helpers need.
- Chat and Responses accept null for optional fields. A field with the wrong
  type returns 400. Errors no longer return 200.
- Responses accepts the `reasoning` items it returns.
- A model that fails to load reports the real error instead of `no_slots`.
- Failed speech returns an error instead of an empty file.
- A load that cannot fit no longer unloads the models already in memory.
- A request to a loaded model no longer waits for another model to load.
- Unregistering a model removes only that model from the config.
- A refused delete or archive no longer restarts the gateway.
- One unreadable entry no longer empties the managed model list.
- Fully downloaded partial files resume, and archiving to another drive works.
- An active profile that cannot use its address or log file falls back to
  `gateway.yml` instead of stopping startup.
- Average tokens per second stays correct after a restart.
- An expired dashboard session asks you to sign in and keeps your edits.
- API keys can be copied when the dashboard is opened over plain HTTP.
- The MCP `cancel_media_job` tool works, and the MCP installer finishes.
- Releases include the model bundle recipes, so bundle installs are available.

### Removed
- `deploy-alpha18.ps1` and the `ops\` scripts for the retired scheduled task
  deployment. See `docs/DEPLOY.md`.

## [1.5.0] - 2026-12-22

### Upgrading
1. Stop InferDeck and keep your own `config\` folder. Do not overwrite it with
   the one in the zip.
2. Radiance: move every engine folder out of `providers\` first. That includes
   `providers\radiance\` if it holds an `engine.json`. The zip has no engines.
3. Replace `inferdeck-gateway.exe`, the DLLs beside it and `static\` with the
   ones from the zip. Delete `providers\` and copy in the new one. Provider
   DLLs left over from the flat layout are logged and skipped.
4. Radiance: move the engine folders into `providers\radiance\engines\` and set
   each model's `artifacts.engine` to its folder name.
5. Remove every `runtime: vllm_radiance` model and every `continuation_grace_ms`
   line. `radiance` replaces the runtime.

Make the config edits in both `config\gateway.yml` and
`config\gateway.active.yml`, if you have it. A removed setting in `gateway.yml`
stops startup. In `gateway.active.yml` it makes the gateway ignore that whole
file and use `gateway.yml`.

### Changed
- Each runtime now has its own folder, `providers\<runtime>\<runtime>.provider.dll`,
  holding its own ggml and the DLLs it imports. To update one runtime, you
  replace its folder. The loader rejects a provider DLL loose in `providers\`,
  a folder without its DLL, and a folder named after a different runtime.
  Custom provider DLLs need their own folder too, and a second DLL can no longer
  override a runtime by file name.
- Radiance engines moved to `providers\radiance\engines\`. `artifacts.engine`
  is now required. It takes an engine folder name or an absolute path.
- The release package ships only the DLLs the gateway imports beside the exe
  (`yaml-cpp`, `sqlite3`, `brotli`). Runtime libraries live in their runtime's
  folder.

### Removed
- The `vllm_radiance` runtime, its Python payload, `continuation_grace_ms` and
  the continuation hold in the scheduler.

## [1.4.0] - 2026-12-19

### Added
- The Model Store installs Jev-Style decision models as a GGUF plus its readout
  config.
- A Decision section in the dashboard across Models, Model Store, Generate,
  Usage and Health, and an MCP `decide` tool.
- Decision models serve several requests at once. Each slot gets its own llama
  context, up to 8, and VRAM is measured per slot after the first load. If a
  slot can't be created, the model loads with fewer and logs
  `jev_style_slots_reduced`.
- Radiance engines are versioned: each build is a read-only folder
  `providers\radiance-<version>-<commit>` checked against its `engine.json`
  hashes and embed ABI. A model picks its engine with `artifacts.engine`, so
  rolling back is a one-line change. See `runtimes/radiance_2.9.0`.
- `scripts/New-RadianceEngine.ps1`, `scripts/check_radiance_engines.py` and
  `scripts/radiance_prefix_hit_check.py` package and check Radiance engines.

### Changed
- Qwen4 runs on Radiance 2.9.0.
- Model Store installs can be edited from Settings straight away. The first
  save adds the model to the active profile with those settings in a single
  reload (`POST /api/inferdeck/v1/model-store/configure` now accepts a
  `settings` object). Removing or archiving the install removes that entry.
- Every usage section uses the same sortable per-model table.
- Switching between AI types slides the page in the direction of the tab.
  Loaded and Ready to load always show, even when empty.
- Decision usage shows an API-equivalent cost priced on input tokens.

### Fixed
- Qwen4 prefix-cache hits could answer differently from a cold run on
  Radiance 2.5.0 (#226).
- Pages taller than the screen were drawn squashed during page transitions.
- Radiance engine manifests with wrong types or missing entries are rejected
  instead of throwing, and engine folder names compare as UTF-8.
- Decision readout configs are read type-safely, and unhashed sidecar files
  are fetched again instead of being trusted.

## [1.3.0] - 2026-12-09

### Added
- Inkling 2 Mini (`inkling2_loop`) support through the `llama_cpp` runtime:
  text, vision, tool calls and reasoning effort. See `docs/inkling-2-mini.md`.
- Qwen4-35B-A3B support through the `llama_cpp` runtime. See
  `docs/qwen4-35b-a3b.md`.
- The `radiance` runtime: text models on the native Radiance C++/HIP engine,
  in-process, for RDNA4 cards. See `docs/radiance.md`.
- A model with `vram_fixed_mb` and `vram_per_slot_mb` now shrinks in one step and grows
  back only when measured waiting costs more than the reload. Other models keep
  running while a shrunk model waits to grow. See `docs/architecture.md`.
- The MCP tool `GrabOpenCodeConfig` can update an existing OpenCode config.
  Given `current_config`, it returns only the edits needed to match InferDeck's
  models and aliases, and repairs references to removed models. It edits single
  keys and never overwrites settings the config leaves out.

### Changed
- Generated OpenCode models list only the reasoning efforts InferDeck accepts.
- An alias with fallbacks advertises only the reasoning efforts every candidate
  accepts. Alias names also match when only their case differs.
- While a Vulkan context is open the gateway touches the GPU every 5 seconds
  (`GGML_VK_KEEPALIVE`, unless already set) so Windows does not page an idle
  model out of VRAM. Set `GGML_VK_KEEPALIVE=0` to turn it off.
- llama.cpp `d92ea9bb1` to `a4e5552db`. This adds Qwen4 and includes the
  Vulkan SCALE fix ggml-org/llama.cpp#32735, which roughly triples Inkling 2
  Mini decode on Vulkan.
- A reasoning config may list `none` as an effort tier when `none_disables` is
  true. The `none` request then reaches the chat template as
  `reasoning_effort: "none"` instead of dropping the variable, for templates
  such as Inkling 2 that map it to an effort level.

### Fixed
- A model could be loaded on top of one that was already resident. Windows
  pages an idle model out of VRAM, and a failed counter read was recorded as
  0 MB used, so the GPU looked empty. Admission now counts at least the VRAM
  the gateway process has committed, ignores failed reads, and ignores samples
  taken before a load or unload finished.
- After a lost GPU device the gateway exits within about 10 seconds instead of
  freeing Vulkan contexts on a dead device, which crashed or hung it.
- A llama.cpp GPU step running for 120 seconds, an unload or resize running for
  5 minutes, or a load running for 25 minutes is treated as a hung device and
  restarts the gateway. Models that run partly on the CPU are exempt from the
  step limit.
- Device loss during load, unload and context resizing is detected.
- A GPU model that does not fit in free system memory is refused when no GPU is
  available, instead of running on the CPU and exhausting RAM.
- A failed automatic load is not retried for 30 seconds. Manual swaps still
  retry at once.
- Usage and cost are counted on the model that served a request, not on the
  alias it was sent to. The Usage page lists each alias with the models that
  served it.
- A `vllm_radiance` model is refused once the native Radiance engine is loaded
  in the same process, instead of loading both.

---

## [1.2.0] - 2026-11-21

### Added
- Provider plugins: runtimes can be added or swapped by dropping a shared
  library into `providers/`. The C ABI and every payload are documented in
  `docs/providers.md`, with a reference provider under `libs/provider/examples`.
- Model discovery (`GET /api/inferdeck/v1/models`) reports token `limits` for
  every entry, and `resolved_model` plus `alias_contract` for aliases (#195).
- Qwen-Image-2.1 runtime support and reference-image editing through
  `reference_images` on the InferDeck image routes and in the dashboard
  (#189). Validated on the R9700; see `docs/qwen-image-2.1.md`.
- Image models can set default `steps` and `guidance_scale` artifacts.
- `POST /v1/decisions` in the OpenAI Decisions shape, served by the new
  `jev_style` runtime for Jev-Style decision models (`docs/decisions.md`).
- Model installs from multi-repo bundle recipes.
- `GET /api/inferdeck/v1/providers` and the `inferdeck-provider-check` tool for
  validating provider libraries.
- The build fails at configure time when stable-diffusion.cpp and InferDeck
  disagree on `GGML_MAX_NAME`.
- stable-diffusion.cpp warnings and errors now reach the gateway log.
- DFlash/DFlash2 speculative decoding in the llama_cpp runtime; `draft_tokens` defaults to 3.
- Batched speculative drafts share a per-step token budget across concurrent requests.
- Provider ABI v2 with a shared codec and C++ SDK; every built-in runtime ships as a provider DLL.
- Multipart `POST /v1/images/edits` for Qwen-Image-2.1 reference-image editing (#189).
- Swap hysteresis (`gateway.swap_hold_ms`, `gateway.swap_quantum_ms`, default 15 s / 180 s) (#196).
- Resident-first alias fallbacks, lender context restore after co-resident use, and guaranteed alias limits in discovery.
- Long-audio speech-to-text in 1-minute chunks with a configurable 200 MB upload limit, a separate upload read deadline and a 4 hour cap.
- `gateway.default_model_preload_delay_ms` to delay the boot preload of the default model.
- GPU hang recovery task script and 50 MB NSSM service log rotation.

### Changed
- Built-in runtimes register through one provider descriptor list instead of
  being wired individually in the gateway entry point.
- The MCP OpenCode config tool reads context limits from discovery `limits`.
- llama.cpp `73a43d1f6` to `d92ea9bb1`; stable-diffusion.cpp to `01c463a`; acestep.cpp to `973517b`.
- Default GPU VRAM reserve is 2048 MB.
- Configuration errors are reported at startup; invalid chat input returns 400.

### Fixed
- GPU device loss marks the model unhealthy and restarts the gateway; `/health` reports `degraded`; two GPU-lost restarts within 10 minutes back off GPU auto-loads for 30 minutes (#198).
- Each swap has its own cancellation token.
- Only WARN/ERROR llama.cpp native logs are forwarded to the service log.
- The coordinator waits for the driver to release GPU memory before the next load; a hung Radiance Python call no longer freezes the gateway.
- Desktop VRAM was reserved twice under live telemetry, which blocked loads that should fit (#210).
- A GPU model that falls back to CPU is reported as `degraded` with reason `gpu_unavailable` in `/health` (#211).
- Co-residency lenders regrow their context pool after borrowers leave or demand exceeds the lent pool.
- Radiance releases its kernel scratch on unload and partially loaded weights on a failed load.
- Long speech-to-text no longer stalls other requests; admission is bounded and cancellation is responsive (#205).

### Removed
- The standalone OpenCode config exporter and its dedicated CI test. OpenCode
  continues to use the stable model aliases published by InferDeck.

---

## [1.0.1] - 2026-10-04

### Fixed
- Prevented Radiance GPU memory from accumulating across Vulkan/Radiance model
  reloads by reusing drained engine streams and clearing cached CUDA workspaces.
- Preserved four 100K Radiance contexts at the previously failing 106 MiB
  shortfall and verified repeated swaps and concurrent requests.

---

## [0.9.0] - 2026-08-31

### Added
- Build provenance in the CLI and health response, including the full source
  revision and dirty state.
- Runtime-first dashboard navigation for LLM and dictation operations, model
  management, usage, health, and configuration.

### Changed
- Pinned the strict OpenAI `/v1` surface to seven supported endpoints and moved
  all InferDeck operations and enriched model metadata to
  `/api/inferdeck/v1`.
- Made `strict_openai` the default compatibility profile. The optional
  OpenAI-derivative routes use a separate `/compat` base and remain disabled
  unless explicitly configured. Removed the former non-OpenAI protocol adapter.
- Removed InferDeck-only model fields, queue priority, sampler extensions, and
  `reasoning_content` from strict OpenAI responses and requests.
- Split the remaining gateway implementation hotspots into private cohesive
  modules without changing their public interfaces or runtime ownership.

### Fixed
- Completed finite streams successfully instead of reporting client
  disconnections after a clean final event.
- Preserved requested OpenAI voices through the native Supertonic speech path.
- Restored strict client request parity and the Qwen 3.8 OpenCode catalog.

### Verified
- Clean Release build, complete native and dashboard suites, OpenAI JavaScript
  and Python SDK contracts, OpenCode export, architecture policy, static policy,
  and release-package provenance.

---

## [0.8.1] - 2026-08-23

### Added
- Deterministic OpenCode export from the live InferDeck model and alias catalog
  while preserving unrelated plugins and MCP configuration.
- Authenticated remote dashboard access without changing localhost behavior.

### Fixed
- Completed the release remediation pass for native speech runtime packaging,
  reproducibility metadata, and overhaul evidence.

---

## [0.8.0] - 2026-08-21

### Changed
- Rebuilt InferDeck Core around strict OpenAI contracts, typed inference
  requests and events, explicit resource lifecycles, transactional
  configuration, and one in-process native runtime.
- Isolated InferDeck administration under `/api/inferdeck/v1` and removed the
  obsolete non-OpenAI protocol and subprocess companions.

### Added
- Cache-aware three-rate pricing, request phase metrics, media-unit accounting,
  and a unified request ledger.
- Reproducible Windows release archives with dependency metadata, an SPDX SBOM,
  checksums, and pinned build inputs.

### Fixed
- Bounded swap and shutdown paths, strict streaming contracts, native audio
  validation, and control-plane security.

---

## [0.7.2] - 2026-08-17

### Added
- **Configurable reasoning effort** for Chat Completions and Responses, with
  validated per-model defaults, model-discovery metadata, and llama.cpp
  chat-template forwarding. Qwen3.8 supports `low`, `medium`, and `xhigh`,
  with `high` retained as an alias for `xhigh`.

### Fixed
- **GPU utilization telemetry** now uses a rolling busiest-engine window that
  preserves delayed Windows PDH accounting, reducing misleading dashboard
  spikes during sustained multi-slot inference.

---

## [0.6.1] - 2026-07-26

### Fixed
- **Windows release build setup** now takes the pnpm version exclusively from
  the root `packageManager` declaration, preventing the release workflow from
  aborting on conflicting pnpm 9 and pnpm 10 inputs.
- **Release packaging** now tracks and includes the default API-equivalent
  pricing table while runtime databases and usage logs remain ignored.

---

## [0.6.0] - 2026-07-26

### Added
- **Headless operations dashboard** with separate LLM and dictation areas,
  combined lifetime usage and ROI reporting, line-chart time ranges, live
  diagnostics, model-profile editing, and the version shown in the sidebar.
- **Active configuration profiles with automatic reload.** Dashboard changes
  are validated, saved atomically, and applied without a hardware restart;
  the shipped base YAML remains the recovery profile.
- **Integrated model store** for discovering, filtering, downloading, and
  tracking Hugging Face artifacts against the available hardware.
- **Native local speech runtimes:** Parakeet TDT transcription and Supertonic
  neural speech synthesis run in-process on CPU so the GPU remains available
  for LLM workloads.
- **OpenAI-compatible Responses, embeddings, transcription, and speech APIs**
  behind the same resource-aware coordinator as chat completions.
- **Measured model-profile optimisation** with fixed-seed quality probes,
  sustained single-request generation throughput, concurrent aggregate
  throughput, load time, and actual peak-VRAM measurement.
- **Adaptive in-process MTP decoding** for Qwen3.6-27B: single requests use
  speculative decoding while concurrent requests automatically use ordinary
  continuous batching and resynchronise MTP before the next single request.

### Fixed
- **Lifetime usage persistence** now resolves the production SQLite database
  independently of service account and working directory, preserving request,
  token, throughput, and estimated-cost history across restarts.
- **LAN accessibility** remains bound to `0.0.0.0` and is covered by a
  configuration regression test.
- **Generation throughput accounting** excludes prompt-prefill duration while
  retaining total request duration for latency statistics.
- **Dashboard configuration safety** hides recovery controls, preserves secret
  values, validates revisions, and falls back to the stable base profile if an
  active profile cannot load.
- **OpenCode and OpenAI compatibility hardening** for streaming tool calls,
  response shapes, model IDs, swap serialization, context discovery, and
  long-running agent sessions.

### Verified
- Release gateway build, 115 C++ unit/integration tests, 32 dashboard tests,
  TypeScript checking, and the production dashboard build.
- Live Qwen3.6-27B at four 100,000-token slots: 50.16 generation tokens/s for
  one request and 51.24 aggregate end-to-end tokens/s across four concurrent
  requests.

---

## [0.4.0] - 2026-07-04

### Added
- **Dashboard visual hierarchy and metric context.** Hero-sized primary stat on
  Overview, context sub-lines on stats/sparklines (VRAM budget, token share),
  text status badges (OK/Warm/Hot) so state never relies on color alone, and
  explicit time windows on every section title.
  Closes [#46](https://github.com/davidtaylor6130/InferDeck/issues/46)
- **Usage chart hover tooltip** showing per-bucket time, token breakdown, and
  cost, with guide line and point highlights.
- **Per-model `chat_template_path` override** in `gateway.yml` for models whose
  GGUF-embedded chat template is broken; corrected Qwen3.6 and gpt-oss-20b
  templates shipped in `config/templates/`.
  Closes [#49](https://github.com/davidtaylor6130/InferDeck/issues/49)

### Fixed
- **Usage chart tick labels aligned to plotted points** and the line now spans
  the full chart width (was inset and misaligned).
  Closes [#47](https://github.com/davidtaylor6130/InferDeck/issues/47)
- **Multi-step tool calling no longer 400s** on Qwen3.6 ("No user query found
  in messages.") and gpt-oss-20b ("Message has tool role...") via the template
  overrides above.

---

## [0.3.0] - 2026-06-25

### Added
- **Server-side configurable sampling with per-model overrides.** A
  `gateway.sampling` block sets global sampler defaults (temperature, top_p,
  top_k, min_p, repeat/DRY penalties) mirroring stock llama-server, with
  per-entry overrides under `model_registry`. Explicit per-request values still
  take precedence. Closes [#42](https://github.com/davidtaylor6130/InferDeck/issues/42)

### Fixed
- **Scheduler KV reuse clamped to cached tokens; slot KV preserved across turns**,
  preventing context loss between requests. Closes [#43](https://github.com/davidtaylor6130/InferDeck/issues/43)
- **History-aware prompt truncation and raised context sizes**, so long
  conversations are trimmed correctly instead of overflowing the context window.
  Closes [#38](https://github.com/davidtaylor6130/InferDeck/issues/38),
  [#40](https://github.com/davidtaylor6130/InferDeck/issues/40)

---

## [0.2.1] - 2026-06-21

### Versioning note
Prior to this release the project used an inconsistent `2.x.x` scheme that
didn't reflect actual maturity. All version strings are now standardised to
`0.x.x` semver. The old `2.x.x` entries have been renumbered into `0.2.0`
below where they belong chronologically.

### Added
- **Continuous batching — true parallel token generation across slots.**
  Replaced per-slot `llama_context` + `decode_mtx_` serialization with a single
  shared context (`n_ctx = context_size × n_slots`, `n_seq_max = n_slots`) and a
  `ContinuousBatchScheduler` background thread. Each decode step collects one
  token from every active slot, packs them into a single `llama_batch`, and calls
  `llama_decode` once — the GPU processes all slots in parallel rather than
  sequentially. Verified on Qwen3.6-27B (n_slots=3): two concurrent 10,000-word
  story requests completed at 23.6 and 26.3 tps with no throughput degradation
  vs single-slot baseline (~22 tps). KV-cache reuse preserved per-slot via
  `llama_memory_seq_rm`. Closes [#36](https://github.com/davidtaylor6130/InferDeck/issues/36)

---

## [0.2.0] - 2026-06-11/12

Full rewrite of the inference stack and gateway in C++23. Replaced the
original TypeScript/Node gateway-service with a single in-process C++
executable linking llama.cpp directly.

### Added
- **Anthropic Messages API** so Claude Code and other Anthropic-API clients
  can run local models: `POST /v1/messages` (streaming + non-streaming) and
  `POST /v1/messages/count_tokens`. Translates Anthropic requests (system,
  content blocks, tool_use/tool_result, images, tools, tool_choice,
  stop_sequences) to the internal OpenAI-shaped pipeline and emits Anthropic
  SSE events with Anthropic error envelopes
- Model resolution for Anthropic clients: exact registry match →
  `anthropic.model_aliases` config map → currently loaded model →
  `default_model`, so `claude-*` model names just work
- `x-api-key` header accepted as auth (Anthropic SDK convention)
- Real SSE event stream at `GET /api/events/stream`: `stats` (1 Hz GPU /
  requests / lifetime counters), `model` (swap lifecycle), and `request`
  (completion) events, backed by a new foundation EventBus
- Non-blocking model swaps: `POST /v1/swap/to/:name` returns 202 and
  publishes progress events; `POST /v1/swap/cancel`; SwapTracker state
  via `GET /v1/swap/status` and `/api/status`
- `GET /api/pricing` serving `data/pricing.json` for dashboard cost defaults
- p50/p95 latency and per-model average t/s in `/api/status`
- Dashboard vitest suite (cost engine + page rendering)
- Read Vulkan SDK path from environment variable instead of hardcoding. Closes [#23](https://github.com/davidtaylor6130/InferDeck/issues/23)

### Fixed
- 500 errors that blocked opencode auto-compaction at the context threshold:
  assistant messages with neither content nor tool_calls (produced by context
  pruning) made message parsing throw; missing content now defaults to `""`,
  template application is exception-guarded, and parse/template failures return
  `400 invalid_request_error` instead of an opaque 500. Closes [#28](https://github.com/davidtaylor6130/InferDeck/issues/28)
- Oversized prompts are now truncated llama-server style (keep first 1024
  tokens + most recent tail, drop the middle) instead of erroring, so sessions
  that grew past `n_ctx` can still compact and continue; disable with
  `gateway.truncate_prompt: false`
- Inference failures logged with full status, code, and message
- Follow-up turns that strictly extend the prompt cache no longer rewind the KV
  (generated tokens are tracked); 4k-token follow-up on qwen2.5-coder-3b:
  792 ms → 47 ms. Closes [#18](https://github.com/davidtaylor6130/InferDeck/issues/18)
- VRAM leak when model context init fails mid-slot (OOM on slot N left slots 0..N-1 allocated). Closes [#31](https://github.com/davidtaylor6130/InferDeck/issues/31)
- Auto-swap behaviour resolved: enabled by default, returns 503 on mid-swap requests. Closes [#19](https://github.com/davidtaylor6130/InferDeck/issues/19)

### Changed
- Dashboard fully redesigned: four pages (Overview, Models, Usage & Cost,
  System), SSE-first state with connected/reconnecting/offline handling and a
  30s polling fallback, async swap progress with cancel
- All `/api` routes moved from `main.cpp` into `libs/gateway/src/dashboard_routes.cpp`
- `BackendCoordinator` no longer holds its mutex across `predict/predict_stream`,
  so status queries and additional slots stay responsive during generation
- Root CMake installs `inferdeck-gateway` (was the dead `gateway-service`)

### Removed
- Entire v1 TypeScript stack: `apps/gateway-service`, `libs/core`,
  `libs/backends`, `libs/vector_store`, `libs/tests`, legacy wrapper sources
  (LlamaEngine, LlamaServerManager, GGUFParser, VulkanDevice), cypress
- Never-wired layers: `libs/scheduler`, `libs/engine`, `libs/sampling`,
  `libs/messaging`
- Duplicate/no-op routes that returned fake 200s
- ~70 MB of committed binaries, logs, debug payloads, and stale configs

### Known limitation
- qwen3.6-35b-a3b (hybrid recurrent attention) still re-prefills fully each
  turn; needs recurrent-state checkpoints (see AGENTS.md "Known open items")

---

## [0.1.0] - 2025-05-10

### Added — Closes [#1](https://github.com/davidtaylor6130/InferDeck/issues/1) [#2](https://github.com/davidtaylor6130/InferDeck/issues/2) [#3](https://github.com/davidtaylor6130/InferDeck/issues/3) [#4](https://github.com/davidtaylor6130/InferDeck/issues/4) [#5](https://github.com/davidtaylor6130/InferDeck/issues/5) [#6](https://github.com/davidtaylor6130/InferDeck/issues/6) [#7](https://github.com/davidtaylor6130/InferDeck/issues/7) [#8](https://github.com/davidtaylor6130/InferDeck/issues/8) [#9](https://github.com/davidtaylor6130/InferDeck/issues/9) [#10](https://github.com/davidtaylor6130/InferDeck/issues/10) [#11](https://github.com/davidtaylor6130/InferDeck/issues/11)
- Full React + Vite + Tailwind dashboard with live data
- Dashboard tabs: Dashboard, Jobs, Models, Services, Modes
- Complete job management UI with table, status badges, and cancel action
- Model management UI with pull, load, and delete operations
- Service health cards with real-time status indicators
- Mode switcher with three modes: AI, Gaming, Maintenance
- SSE events route for real-time queue updates
- API documentation at docs/api/overview.md
- Gateway-core build configuration (tsc output to dist/)
- Proper TypeScript builds for all packages
- .gitkeep files for data/logs and data/job-artifacts directories
- Hardware metrics type definitions in shared package

### Fixed
- events.routes.ts: Fixed undefined `ctx` — now retrieves queueStore from app context
- jobs.repo.ts: Fixed broken SQL — replaced all string interpolation with positional `?` parameters, eliminating SQL injection vulnerability
- jobs.repo.ts: Fixed unclosed template literal in listStmt
- jobs.repo.ts: Fixed `:daysDays` parameter typo in cleanupOldStmt
- jobs.repo.ts: Fixed reprioritize() and delete() endpoints to use parameterized queries
- models.routes.ts: Fixed /models/load to use `/api/show` instead of `/api/pull`
- models.routes.ts: Fixed /models/unload to use `/api/pull` with `keep_alive: "0"`
- PolicyEngine.ts: Fixed `linked` to `locked` in canExecuteGpuJob return value
- apiTypes.ts: Removed `"noop_test"` and `| string` from JobType union — now fully typed
- jobTypes.ts: Removed `| string` from ClientOrigin union — now fully typed
- PolicyEngine.ts: Fixed `_mode` private field with proper getter/setter

### Changed
- `.env.example`: Fixed `Ollama_HOST` to `OLLAMA_HOST`
- schema.ts: Changed `publicBaseUrl` default to `http://localhost:8721`
- schema.ts: Changed `executable` default to `ollama`
- schema.ts: Changed `hardware.provider` default from `"null"` to `"none"`
- App.tsx: Removed unused `react-router-dom` imports
- dashboard package.json: Removed unused `react-router-dom` dependency
- gateway-service package.json: Removed 9 unused dependencies
- Dashboard UI: Added footer, better error states, empty states, and cross-browser compatibility

### Removed
- Dead placeholder components from App.tsx
- Dead dashboard pages (JobsList.tsx, Dashboard.tsx)
- Unused Fastify dependencies from gateway-service package
