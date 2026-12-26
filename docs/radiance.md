# Radiance (native engine)

The `radiance` runtime runs text models on the Radiance C++/HIP engine inside
the gateway process. There is no Python, no child process, and no listener: the
provider loads `radiance_embed.dll` and calls it through a small C ABI.

The engine loads AMD's HIP runtime from its own `bin/` folder. A process holds one
HIP runtime, so one gateway process uses one engine folder at a time; restart the
gateway to switch engines.

## Status

The engine is upstream [Radiance](https://codeberg.org/StillDeadcode/radiance)
2.9.0 (`acd90986`) through the Windows port
[Brilliance](https://github.com/adamczhang/Brilliance) 0.4.5 (`6481d945`). Both are
Apache-2.0; `runtimes/radiance_2.9.0/README.md` names the commit InferDeck uses.
The earlier 2.5.0 engine ran Qwen4-35B-A3B on one R9700 on 2026-12-04 (see below). Not carried over from Brilliance:
Hy4-flash and its changes to multi-card transfers, both of which need two or more
cards.

It targets `gfx1201` only. Brilliance is tested on AMD driver 32.0.32029.2010 and
warns on anything older than 32.0.32015.2008, because those drivers can move an idle
card's memory to system RAM. On this project's R9700 the older 32.0.23002.1006 works:
the first token after 3 minutes idle took 0.03 s.

## Layout

```
providers/
  radiance/
    radiance.provider.dll
    engines/
      radiance-2.9.0-ac41617a/
        engine.json
        bin/    radiance_embed.dll, amdhip64_7.dll, amd_comgr.dll, rocm_kpack.dll,
                libomp.dll, av*.dll, sw*.dll
        home/   kernels/{libr4d,libgeneric,libavx,libref}.dll, architectures/*.dll
```

`radiance.provider.dll` is built with the gateway. The engine folder comes from the
engine repository; `runtimes/radiance_2.9.0/README.md` names the commit, how to build and
package it, and how to roll back to a previous folder. All four kernel libraries are needed: without `libgeneric.dll`
the load fails with `unsupported`. Point the `engine` artifact at another folder in
`engines/`, or an absolute path, to test one.

## Model file

Radiance reads `.rad` containers, not GGUF. For Qwen4-35B-A3B on one R9700, use
[davetha/Qwen4-35B-A3B-Radiance-IQ4R-V4](https://huggingface.co/davetha/Qwen4-35B-A3B-Radiance-IQ4R-V4):
`qwen4-35b-a3b-iq4r-v4.rad`, 42,733,756,416 bytes, SHA-256
`3e76979973a51a92bbe39a61369cee6d894073d73636d90eeea693e4591f70f5`. Its author
reports about 20.5 GiB on the card, and 168-231 tok/s for one request and
8,700-9,400 tok/s prompt reading on one R9700 under Linux.

## Measured on Windows (one R9700, driver 32.0.23002.1006, 2026-12-04)

The configuration below, through the gateway, thinking off, 600-token answers (900
for edits). Load time is 16 s.

| Requests at once | New code, total tok/s | Prose, total tok/s | Rewriting a file, total tok/s |
|---:|---:|---:|---:|
| 1 | 228-233 | 163-168 | 435-445 |
| 4 | 560 | 433-442 | not run |
| 8 | 798-836 | 684-695 | 1,161-1,201 |

- Prompt reading: about 9,500 tok/s for one 96K prompt, 8,900 tok/s for eight at once.
- Eight 96K conversations: the first turn took 89 s in all, the next turn 5.3 s.
- `draft_tokens: 2` beat 3 by about 8-13% at 8 requests. Suffix drafting nearly
  doubled file rewrites (222 to 440 tok/s for one request) and cost nothing elsewhere.
- `i4r` KV used 5.7 GiB against 9.4 GiB for `i8` at the same speed. Both found 160 of
  160 facts in 66K-token prompts. That is a recall check, not a full quality benchmark.
- With `i8`, 8 slots need `--gpu-headroom-mib 1500`; at 900 the load ran out of VRAM.
- Thinking, tool calls, streaming, one image and unload were checked. There was no GPU
  reset. Long soaks were not run.

## What was checked without the GPU (2026-12-04)

- MiniCPM5-2B on the CPU kernels, through the gateway: thinking on and off, tool
  calls, streaming, concurrent requests, Responses, JSON schema, context overflow,
  unload and reload.
- The engine's scheduler, memory, sampler and server tests. The one-process-per-card
  mode for several cards (`--process-per-card`) fails its tests in this merge; do
  not use it.

## Configuration

```yaml
- name: qwen4-35b-a3b-radiance
  family: qwen4
  runtime: radiance
  compute: rocm_gpu
  role: conversation
  residency: managed
  admission_pool: conversation
  concurrency_limit: 8
  memory_required_mb: 10240
  eviction_eligible: true
  context_size: 100000        # the longest one request may be
  n_slots: 8                  # requests that run together
  min_slots: 1
  vram_required_mb: 27500
  vram_fixed_mb: 20600        # measured: the model without conversations
  vram_per_slot_mb: 760       # one 100K conversation with the i4r cache
  has_vision: true
  speculative:
    type: mtp
    draft_tokens: 2
  artifacts:
    model: C:/InferDeck/models/radiance/qwen4-35b-a3b-iq4r-v4.rad
    kv_cache_dtype: i4r
    options: "--ngram-placement disk --prefix-cache-mib 4096 --gpu-headroom-mib 1500 --draft-suffix on --draft-suffix-max 6"
  reasoning:
    supported: true
    efforts: [low, high, xhigh]
    default: high
    none_disables: true
    aliases: {minimal: low, medium: high, max: xhigh}
```

| Setting | Engine option |
|---|---|
| `context_size` | `--max-model-len` |
| `n_slots` | `--max-num-seqs` |
| `speculative.draft_tokens` | `--num-speculative-tokens` (0 without a `speculative` block) |
| `artifacts.model` | `--model`, a `.rad` file |
| `artifacts.kv_cache_dtype` | `--kv-cache-dtype` |
| `artifacts.options` | passed through, split on spaces |
| `artifacts.engine` | required: an engine folder name in `providers/radiance/engines/`, such as `radiance-2.9.0-ac41617a`, or an absolute path |

The engine's memory is fixed when it loads, so changing the slot count reloads it
(about 17 s) and clears its saved conversations. With `vram_fixed_mb` and
`vram_per_slot_mb` set, the gateway does that when it pays; the rules are in
`architecture.md`. Without them the slot count is fixed.

After both the HIP and Vulkan runtimes have loaded once, about 420 MB of VRAM stays in
use until the gateway restarts. Declare measured VRAM needs, not round numbers: a
model declared at 30000 MB can be refused on a 32 GB card that drives a desktop.
Ten swaps between this model, Flint, Qwen3.8-27B and Qwen3.5-4B passed on 2026-12-05.

All requests share one KV cache, so `n_slots` times `context_size` may exceed it.
The engine then queues or preempts requests instead of failing them.

`--ngram-placement disk` matters on a 32 GB machine: Qwen4's n-gram table is
19 GiB, and the other choices keep it in pinned RAM or VRAM. Put the model on an
NVMe drive.

Chat templates, tool calls, reasoning, structured output and images are handled
by the engine's own server code. `logit_bias`, `mirostat`, `tfs_z` and audio input
are refused with a clear error.

## Failures

Engines before `ac41617a` could stop with "out of memory" when more requests than ever
before ran at once while Windows had less than 1 GiB of RAM available. Newer ones reserve
those buffers at start and log the reason for any other such stop.

A device fault stops the engine: `execution_healthy` turns false and the
coordinator reloads the model. If the card's streams will not drain during an
unload, the engine ends the process (exit code 70), because freeing memory the
card may still read is unsafe. The service manager then restarts the gateway.
