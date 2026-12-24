# ZONOS3-Mini speech

The `zonos3` runtime speaks with one configured voice through the bundled
llama.cpp and its `mtmd` audio pipeline. It adds no other engine. Clients send
`model`, `voice`, `input` and `response_format` to `POST /v1/audio/speech`.
`mp3` and `pcm` stream while the audio is generated; `wav` is sent whole.

## Files

| Artifact | File | Source |
|---|---|---|
| `model` | `ZONOS3-Mini-Q8_0.gguf` | ggml-org's ZONOS3-Mini GGUF repository |
| `projector` | `zonos3-mini-projector-F16.gguf` | made from ggml-org's `mmproj-ZONOS3-Mini-F32.gguf`, see below |
| `steering` | `steer.gguf` | Zyphra's ZONOS3-Mini GGUF files |
| `speaker_embedding` | `Rupert_en-British_M_1.embedding.npy` | Zyphra's preset voices |

```bash
node scripts/pack-zonos3-projector.mjs mmproj-ZONOS3-Mini-F32.gguf zonos3-mini-projector-F16.gguf
```

The script halves the projector and adds the slot that holds the configured
speaker. The runtime rejects a projector without that slot.

## Settings

See `zonos3-mini` in `config/gateway.yml`.

- `voice`: the only name clients may send, in any letter case.
- `controls`: `set.name=dose` pairs separated by commas. Speaker controls
  change the embedding before it is projected. Hidden controls add one vector
  to an attention output while frames are generated. All hidden controls in one
  model must target the same layer.
- `language`: for example `en_gb`.
- `seed`: default 7.

To offer a second voice, add a second model entry.

`vram_required_mb: 0` runs the model on the CPU. Any other value uses the GPU
and is the amount the gateway reserves. If it does not fit, idle
models on the same graphics card give up memory, least recently used first: by
shrinking where that is enough, otherwise by being unloaded. The chat model
reserved by a live voice session is left alone; speech that needs its memory
gets 503 until the session ends. See
[co-residency](configuration-schema.md#co-residency-and-alias-fallbacks).

## Text

Text over 400 bytes is split at sentence ends, then at clauses, then at spaces.
llama.cpp's ZONOS3 template spells out numbers, money, percentages, years and
clock times in English, French, German, Spanish, Italian, Portuguese, Japanese
and Chinese. Zyphra's own normaliser is not used.

## Licences

ZONOS3-Mini weights are Apache-2.0 and Zyphra's code is MIT, copyright 2026
Zyphra, Inc. InferDeck ships neither.
