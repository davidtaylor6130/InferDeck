# Qwen4-35B-A3B

InferDeck runs Qwen4-35B-A3B in-process through the `llama_cpp` runtime: text,
vision, OpenAI tool calls, and reasoning effort. The weights are Apache-2.0.

The model is a sparse mixture of experts (35 B parameters, 3 B active) with
linear and sparse attention, a 20 B parameter n-gram table ("engram"), and a
1,048,576-token trained context. llama.cpp names the architecture `qwen4exp`.

Status: **not yet run on the R9700.** Tokenizer, chat template, tool-call
parsing, and the full tensor table were checked offline against the real GGUF on
2026-12-04. Speed, output quality, vision, and actual VRAM use are unmeasured.

## Runtime pin

Qwen4 needs ggml-org/llama.cpp#33626 (2026-12-03) or later. InferDeck pins
upstream master `a4e5552db` (2026-12-04).

## Weights

From [unsloth/Qwen4-35B-A3B-GGUF](https://huggingface.co/unsloth/Qwen4-35B-A3B-GGUF)
revision `85a51187d937d87d799be9a10fa30732ee31432c`. Keep both parts in one
directory and point `gguf_path` at the first.

| File | Size | SHA-256 |
|---|---|---|
| `UD-Q4_K_XL/...-00001-of-00002.gguf` | 24,719,106,144 | `c70ce391c1a6bb464837e52c5c5648292cb48b7ab38fb01b2238ed0676b97cb8` |
| `UD-Q4_K_XL/...-00002-of-00002.gguf` (engram) | 11,520,258,240 | `419b93856e79a6f2338160d98d3b6b75042c57786af92c3010405b7b808dc4b4` |
| `mmproj-BF16.gguf` | 902,822,144 | `db3ccef727493272bd338ca87a3e186caaf5fe442118de1c561f7e07ac15a70e` |

The engram is not loaded into VRAM. llama.cpp maps it from disk and reads rows
on demand, even with `use_mmap: false`, so keep it on an SSD.

## Configuration

```yaml
- name: qwen4-35b-a3b
  family: qwen4
  gguf_path: F:/InferDeck/models/unsloth/Qwen4-35B-A3B-GGUF/Qwen4-35B-A3B-UD-Q4_K_XL-00001-of-00002.gguf
  mmproj_path: F:/InferDeck/models/unsloth/Qwen4-35B-A3B-GGUF/mmproj-BF16.gguf
  has_vision: true
  n_slots: 1
  min_slots: 1
  vram_required_mb: 29000
  context_size: 65536
  n_batch: 2048
  n_ubatch: 512
  cache_type_k: f16
  cache_type_v: f16
  reasoning:
    supported: true
    efforts: [low, high, xhigh]
    default: high
    none_disables: true
    aliases:
      minimal: low
      medium: high
      max: xhigh
  sampling:
    temperature: 1.0
    top_p: 0.95
    top_k: 20
    min_p: 0.0
    repeat_penalty: 1.0
```

- **VRAM** is an estimate: about 23 GB of weights, 1.7 GB of cache, 1 GB for
  vision, and compute buffers. Each further 65,536 tokens of f16 context adds
  about 1.6 GB.
- **Reasoning.** The template accepts only `low`, `high`, `xhigh` and `off`, and
  raises an error for anything else, so the aliases cover the other OpenAI names.
  `none` turns thinking off. The model card suggests temperature 0.7, top_p 0.8
  and presence_penalty 1.5 for requests without thinking.
- **MTP is off on purpose.** The GGUF has an MTP head, but upstream has open
  reports of crashes with it: ggml-org/llama.cpp#33673 (this model, two or more
  draft tokens, with driver resets on Windows) and #30860 (abort while loading).
  Recheck both before adding a `speculative` block.
