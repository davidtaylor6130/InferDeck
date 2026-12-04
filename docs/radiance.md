# Radiance (native engine)

The `radiance` runtime runs text models on the Radiance C++/HIP engine inside
the gateway process. There is no Python, no child process, and no listener: the
provider loads `radiance_embed.dll` and calls it through a small C ABI.

It is separate from `vllm_radiance`, which embeds CPython and an older vLLM-based
engine pinned to one Qwen3.8 profile. Both load AMD's HIP runtime under the same
file name, so **one gateway process can use only one of the two**. The provider
refuses to load rather than mix them.

## Status

The engine is upstream [Radiance](https://codeberg.org/StillDeadcode/radiance)
2.5.0 (`e96d7d3f0`) merged with the Windows port from
[Brilliance](https://github.com/adamczhang/Brilliance) 0.3.4 (`006a333`). Both are
Apache-2.0. It has **not run on the R9700 yet**. Not carried over from Brilliance:
Hy4-flash and its changes to multi-card transfers, both of which need two or more
cards.

It targets `gfx1201` only and needs AMD Adrenalin driver 32.0.32029.2010 or newer,
the version Brilliance is tested on.

## Layout

```
providers/
  radiance.provider.dll
  radiance/
    bin/    radiance_embed.dll, amdhip64_7.dll, amd_comgr.dll, rocm_kpack.dll,
            libomp.dll, av*.dll, sw*.dll
    home/   kernels/*.dll, architectures/*.dll
```

`radiance.provider.dll` is built with the gateway. The `radiance/` folder comes
from the engine tree. Point the `engine` artifact at another copy to test one.

## Configuration

```yaml
- name: qwen4-35b-a3b-radiance
  family: qwen4
  runtime: radiance
  compute: rocm_gpu
  context_size: 100000        # the longest one request may be
  n_slots: 4                  # requests that run together
  min_slots: 4
  vram_required_mb: 30000
  has_vision: true
  speculative:
    type: mtp
    draft_tokens: 3
  artifacts:
    model: C:/InferDeck/models/radiance/qwen4-35b-a3b-iq4r-v4.rad
    kv_cache_dtype: i8
    options: "--ngram-placement disk --prefix-cache-mib 1024"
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
| `artifacts.engine` | the engine folder; default `radiance/` beside the provider |

All requests share one KV cache, so `n_slots` times `context_size` may exceed it.
The engine then queues or preempts requests instead of failing them.

`--ngram-placement disk` matters on a 32 GB machine: Qwen4's n-gram table is
19 GiB, and the other choices keep it in pinned RAM or VRAM. Put the model on an
NVMe drive.

Chat templates, tool calls, reasoning, structured output and images are handled
by the engine's own server code. `logit_bias`, `mirostat`, `tfs_z` and audio input
are refused with a clear error.

## Failures

A device fault stops the engine: `execution_healthy` turns false and the
coordinator reloads the model. If the card's streams will not drain during an
unload, the engine ends the process (exit code 70), because freeing memory the
card may still read is unsafe. The service manager then restarts the gateway.
