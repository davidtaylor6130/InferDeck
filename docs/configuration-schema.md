# Configuration schema and transactions

InferDeck configuration uses YAML schema version 1:

```yaml
schema_version: 1
server:
  host: 127.0.0.1
  port: 11434
```

Tracked configurations declare the version explicitly. Unversioned
configurations are accepted as legacy version 1 during migration. The
`extensions` mapping is available for version-owned third-party data only when
`schema_version` is explicit.

## Validation

Schema validation runs before semantic decoding. Unknown keys are rejected with
their complete path, including sequence indexes, for example:

```text
unknown configuration key: gateway.sampling.tempertaure
unknown configuration key: model_registry[0].runtme
```

Runtime declarations are checked through registered runtime contracts. Each
contract owns its modalities, capabilities, artifact policy, and support for
vision, reasoning, and speculative decoding. A runtime cannot silently accept a
modality or capability it did not register.

## Media defaults

`default_model` selects the chat model. Optional `default_models` entries select
the model used when an image, music, or video generation request omits `model`:

```yaml
default_models:
  image: stable-diffusion-xl-1.0-fp16
  music: ace-step-v1.5-xl-sft-bf16
  video: ltx-2.3
```

An explicit request model takes precedence. The image and video pages initially
select their configured default when its runtime is available. These settings
do not download models or add runtime support. Without a media default, image
and video retain the existing `default_model` fallback; music requires `model`.

## Image models

Image models use the `stable_diffusion_cpp` runtime and register at startup, so
add an entry only once its weights exist. The Qwen-Image-2.1 entry, artifact
keys and weights are in [qwen-image-2.1.md](qwen-image-2.1.md#configuration).
Its weights are licensed for non-commercial research or evaluation use only; see
[the license section](qwen-image-2.1.md#license).

## Speculative decoding

A `llama_cpp` text model may set `speculative`:

```yaml
speculative:
  type: dflash2            # none | mtp | dflash | dflash2
  draft_model: E:/InferDeck/models/z-lab/Qwen3.8-27B-DFlash2-GGUF/Qwen3.8-27B-DFlash2-Q8_0.gguf
  draft_tokens: 3          # mtp: 1-4 (default 2); dflash/dflash2: 1-16 (default 3; above 4 is slower on Vulkan, see below)
  p_min: 0.0               # 0-1; DFlash2 truncates the draft at a lower selector probability
  max_active_requests: 1   # speculation runs only while this many requests or fewer are runnable
  max_batch_draft_tokens: 8  # 1-64; total draft tokens verified per step when 2+ requests speculate
```

- `mtp` drafts from the target GGUF's own MTP head; `draft_model` is rejected.
- On `radiance`, the `dflash2` drafter is inside the `.rad` file and
  `draft_model` is rejected. The next entry is about `llama_cpp`.
- `dflash` and `dflash2` load a separate block-diffusion drafter trained for
  the target. `draft_model` is required and must exist. The runtime clamps
  `draft_tokens` to the drafter's trained block size (block 8 drafts at most 7).
  `dflash` accepts any DFlash-family drafter; `dflash2` requires a DFlash2
  candidate selector.
- The runtime's manifest must list the type in `speculative_types`; the built-in
  `llama_cpp` provider lists `mtp`, `dflash`, and `dflash2`.
- Both modes share the adaptive window: at more than `max_active_requests`
  runnable requests the model decodes without drafting, and a request that lost
  its draft cache resynchronises before drafting again. Image requests always
  bypass speculation.
- Within the window every speculating request drafts in one shared drafter
  decode and all drafts are verified in one target decode. With two or more
  speculating requests the step's draft tokens are split evenly under
  `max_batch_draft_tokens` (a single request keeps its full `draft_tokens`), and
  a request whose recent acceptance falls below 30% decodes plainly for 32 steps
  before probing again. The budget limits the tokens the target verifies, not
  drafter compute: MTP and DFlash still draft `draft_tokens` and the draft is
  truncated afterwards. A budget below `max_active_requests` is accepted but
  logged, because some requests then draft nothing on a given step. The default
  `max_active_requests` stays 1; raise it to the slot count to speculate under
  concurrency.
- The drafter loads once with the target model and is kept for the model's load
  lifetime; a drafter that fails to load fails the model load with a clear error
  and is never retried at a smaller context. Set `vram_required_mb` to cover the
  target, its KV cache, and the drafter's weights and context. With
  `context_pool_auto` the drafter is already resident when the pool is fitted;
  its context is covered by the allocation retry.

Measured on an AMD Radeon AI PRO R9700 (Vulkan), Qwen3.8-27B UD-IQ4_XS, one
slot, 48K context, greedy, 512 output tokens:

| Mode | Short essay | ~38K-token essay | Short code | ~38K-token code |
|---|---|---|---|---|
| plain | 35.7 t/s | 32.7 t/s | 35.9 t/s | 32.9 t/s |
| `mtp`, 2 tokens | 57.5 t/s | 44.9 t/s | 71.8 t/s | 55.9 t/s |
| `dflash2`, 3 tokens | 55.8 t/s | 46.6 t/s | 76.1 t/s | 61.1 t/s |
| `dflash2`, 7 tokens | 30.7 t/s | 24.2 t/s | 52.9 t/s | 41.5 t/s |

On this GPU a target verification batch of five or more tokens costs about
twice a four-token batch, so `draft_tokens: 3` is fastest here even though the
drafter's upstream recommendation is 7. Measure before raising it.

## Choosing a graphics card

With several cards, InferDeck chooses one each time it loads a model:

1. A card with room for it. The smallest one wins, so the large card stays free
   for large models.
2. Otherwise the card whose models to clear have been unused the longest.
3. Otherwise it waits for a busy card.

A model that fits no card is refused, and nothing is unloaded for it. When a card
is removed, models use the ones that are left. If a model fails to load on a
smaller card, the next card is tried and the failed one is avoided for that model
for 10 minutes. `radiance` and `ace_step_cpp` always use the largest card.

To override this, set `device` to part of a card's name, ignoring case. The
setting is ignored while that card is not fitted:

```yaml
  - name: jev-style-2b
    runtime: jev_style
    device: "RTX 2060"
```

`GET /api/inferdeck/v1/status` lists the card names under `hardware.gpus`. A
model is never spread over several cards. Each card has its own memory
accounting, so loading a model on one card never shrinks or unloads a model on
another. `gateway.vram_budget_mb` applies to the largest card, up to its size; the others use
their full size. `vram_safety_margin_mb` is kept free on every card.
`GET /api/inferdeck/v1/swap/status` reports the card of each loaded model as `gpu`.

`device` works with `llama_cpp`, `jev_style`, `zonos3`,
`stable_diffusion_cpp`, `ltx_video_cpp`, `ace_step_cpp` and `whisper_cpp`. It is
rejected for `radiance`, `sherpa_onnx`, `windows_sapi` and CPU models. In an
image or video `backend` setting, a Vulkan device number is replaced by the
chosen card; set `device` instead. Loaded ACE-Step music models must share one
card.

With Vulkan, ggml keeps its transfer buffers in system memory through the first
card it lists. Models on another card work, but copy data more slowly. If the
main card is listed second, set `GGML_VK_VISIBLE_DEVICES=1,0` for the gateway.

## Co-residency and alias fallbacks

When a request needs a model that does not fit beside the resident ones, the
coordinator first reclaims idle context. If that is not enough it goes through
the idle models, least recently used first. A model whose slots can shrink far
enough (`vram_fixed_mb` and `vram_per_slot_mb` set, down to `min_slots`) keeps
as many slots as fit; otherwise it is unloaded. A step that turns out to be
unnecessary is skipped. No model is shrunk or unloaded when that cannot free
enough memory, although idle context may already have been reclaimed.
Shrinking reloads the model and clears its prompt cache. Context reclamation applies to a resident
llama.cpp model with `kv_unified: true`, `context_pool_auto: true` and
`context_pool_size: 0`. It rebuilds that model's KV pool smaller without
unloading its weights, down to one request's `context_size`, so the incoming
model can load beside it. `n_slots` is unchanged; the slots share the smaller
pool and wait for each other when their combined demand exceeds it. The rebuild
clears that model's prompt cache. It only runs while the model is idle.

The model that gave up context is the lender; the model admitted into that space
is its borrower. When a request for the lender needs more context than its
reduced pool holds, the coordinator evicts its idle borrowers and rebuilds the
pool at full size, again without reloading weights. If a borrower is still
running, the lender's request waits and retries when that work ends. A model
marked `eviction_eligible: false` is never evicted for a
restore. Models without `context_pool_auto` keep the previous behaviour and are
evicted when the incoming model does not fit.

`model_aliases[].fallbacks` is an optional ordered list of concrete models:

```yaml
model_aliases:
  - name: everyday
    target: qwen3.5-4b
    fallbacks: [qwen3.8-27b]
    required_context_size: 16384
```

A request for the alias uses `target` when it is resident and ready. Otherwise
it uses the first listed fallback that is resident and ready. If none is, it
loads `target`. Every fallback must be a distinct registered model that
satisfies the alias's `required_context_size` and `required_capabilities`.
A model named by an alias fallback cannot be unregistered. Aliases without
`fallbacks` behave as before.

The choice is made once, when the request is resolved. If the chosen model is
unloaded before the request is admitted, `auto_swap` loads that model again;
the request does not switch candidates. Fallback compatibility is checked when
the alias is created or retargeted, not on every request.

A restore is refused while the lender has active requests or any borrower is
active, draining or resizing; the request waits and retries without evicting
anything. A lender with continuous traffic therefore restores only in a gap
between its requests, and the waiting request gives up after the model's
`request_queue_timeout_seconds`. A borrower that cannot be evicted makes the restore fail with an
out-of-memory error, so the lender keeps its reduced pool and its cache.

Once a lender's combined demand has exceeded its reduced pool, or one of its
borrowers has unloaded, the lender is marked for restore. The next time it is
idle when a request is admitted, the coordinator evicts its idle borrowers and
rebuilds the pool at the largest size that fits, even if that request alone
would fit. A borrower loaded or used within `gateway.swap_hold_ms` is not
evicted for this opportunistic restore. A restore forced by demand that does
not fit ignores the hold and evicts idle borrowers at once. A lender that was
just restored can be shrunk again by the next co-resident load without
waiting for the hold, so frequent alternation between a lender's full demand
and a small model still rebuilds the lender's pool each time. Unloading a borrower through the API regrows each idle
lender that lost it, without evicting that lender's other borrowers; a failure
is logged as `context_restore_failed`. While a lender's pool is reduced,
admission counts the demand of requests already being admitted alongside the
active reservations, so simultaneous arrivals see their combined demand. A
restore that cannot fit falls back to the reduced pool and is not retried until
the lender's demand exceeds it again.

Only a request whose combined demand exceeds the reduced pool waits for a
restore. A request that fits runs at once, even when a restore is pending and a
borrower is busy, held or cannot be evicted. Both fixed-slot and
`concurrency_auto` lenders restore to the full fitted pool. A
`concurrency_auto` lender regains additional sequences on demand afterwards.

## Files and selection

- The stable base is the requested `gateway.yml`.
- The active profile is `gateway.active.yml` beside the base.
- A valid active profile is selected at startup.
- An invalid active profile is rejected and startup falls back to the base while
  retaining the validation error as the fallback reason.

The gateway exposes masked base and active documents through
`GET /api/inferdeck/v1/config`.

## Revisions and mutations

Revisions are deterministic hashes of the exact persisted document. Base save,
active save, aliases, model unregister, and active reset require the revision
last read by the client. A stale revision returns HTTP 409 and does not mutate
disk or in-memory state.

- Base and active saves send `revision` in the JSON body.
- Alias saves send `revision` in the JSON body.
- Alias deletion and active reset send the active revision in `If-Match`.

All operations use one `ConfigRepository` transaction lock. Alias and model
registry mutations execute inside that transaction, so concurrent config,
alias, unregister, and reset requests cannot overwrite one another.

## Model offload

`model_store.offload_root` is the NAS folder that the owner can move model files
to. Empty or absent turns the feature off; a set value must be an absolute path.
Startup does not wait for it.

Use a UNC name (`\\server\share\folder`), not a mapped drive letter. The
`InferDeck` service runs as LocalSystem, which signs in to a share as the
computer account. If the share needs an account, set
`model_store.offload_username` and `model_store.offload_password`; the gateway
logs on with them before a transfer or a reachability check when the share is
not connected.

`POST /api/inferdeck/v1/model-store/nas` with `{"root", "username", "password"}`
sets all three. It writes, reads back, renames and deletes a probe file first,
returns 409 `nas_unavailable` with the reason when that fails, then saves the
active profile and applies the values without a reload. An empty `root` turns
offload off. Changing or removing the folder is refused while a move is running
or any model is on the NAS; the login can always be changed.

A transfer that fails because the NAS, network or disk is unavailable or full shows
`waiting` and is retried after 5 seconds, doubling to at most 5 minutes, until it
works or is cancelled. A damaged NAS copy, or a different file already on the
NAS, ends as `failed`. A copy keeps `<destination>.partial` and continues from it
(16 MB before its end); only cancelling removes it. Unfinished transfers are kept
in `<model_store.root>/transfers.json` and queued again at the next start.

Default and loaded models can be moved. A loaded model serves requests during the
copy and is unloaded when its local files are deleted; while it still has running
requests the transfer waits. A default model that is on the NAS is not preloaded.

The NAS is an archive only. Models never run from it, and nothing moves on its
own. Files are mirrored by source path (`E:\InferDeck\models\a.gguf` becomes
`<offload_root>\E\InferDeck\models\a.gguf`). `<model_store.root>/offloaded.json`
records each moved file, its NAS path, size and SHA-256. If that ledger is lost,
copy the files back by hand from the mirrored folders.

## Mesh

`mesh` shares requests with other InferDeck machines. It has `name`, `secret`,
`listen` and `peers`; see [mesh.md](mesh.md). The secret must be exactly 64
hexadecimal characters, and `listen` or `peers` must be set.

## Secrets

`auth.token`, `control.token`, `mesh.secret`, `model_store.hf_token` and
`model_store.offload_password` are returned as
`__INFERDECK_SECRET__`. Saving the masked document restores the corresponding
persisted values inside `ConfigRepository` before validation. Secret handling
preserves surrounding YAML and comments.

`auth.api_keys_db` selects the separate managed-key database. Managed key
plaintext is returned only by the create endpoint and is never written to YAML
or returned by the configuration API. See [Managed API keys](api-keys.md).

`gateway.background_idle_after_seconds` sets the quiet period required before a
managed client can acquire the global background lease. It accepts 60 to 86400
seconds and defaults to 900. Lease records use the managed-key database and
survive gateway restarts. See
[Background availability and leases](background-leases.md).

`gateway.swap_hold_ms` (default 15000) and `gateway.swap_quantum_ms` (default
180000) stop agentic clients from swapping large models on every turn. If a
queued request needs a model that would evict one used within the hold, it
waits until that model goes idle. A loaded model keeps this protection for at
least the quantum after it loads, so each swap buys one quantum of work before
the next. Higher-priority requests and voice media skip the wait. Set
`swap_hold_ms: 0` to disable it. Both values must satisfy
`0 <= hold <= quantum <= 300000`. The setting only applies when `auto_swap` is
enabled.

`gateway.default_model_preload_delay_ms` delays the startup load of
`default_model` so the GPU is not allocated while Windows is still bringing up
the login screen and desktop. It accepts 0 to 3600000 milliseconds and defaults
to 0 (no delay); the shipped `config/gateway.yml` sets 60000. The delay applies
only at process start, not on config reload. Requests that arrive during the
delay still load their model as usual, and the preload is skipped if any model
is resident or a swap is running when the delay ends. Shutdown and config reload
cancel the delay.

When a provider reports a lost GPU device, the gateway marks that runtime
unhealthy (`/api/inferdeck/v1/health` returns `ok: false` and
`status: "degraded"`), logs `gpu_device_lost_restart`, shuts down gracefully and
exits with code 76 so the service manager restarts it with a fresh GPU
instance.

## Atomicity and recovery

Persistence writes a sibling temporary file, flushes it, and atomically replaces
the destination. Active mutations then schedule reload while retaining the
transaction lock.

If reload scheduling fails:

1. The previous active file is restored, or a newly created active file is
   removed.
2. In-memory alias or model-registry state is rolled back.
3. The request fails and reports that recovery occurred.

Reset uses the inverse sequence: it removes the active file, schedules reload,
and recreates the prior active file if reload scheduling fails.

## Version migration

Version 1 is the only supported schema. Migration to a future version must:

1. Back up the base and active files.
2. Transform a complete document without discarding comments or secrets.
3. Validate the target version before replacement.
4. Atomically replace the destination.
5. Restore the backup if validation, persistence, or reload fails.

Unknown future versions are rejected rather than interpreted as version 1.
