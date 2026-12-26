# ZONOS3-Mini speech

The `zonos3` runtime speaks with one configured voice, and with voices cloned
from a clip, through the bundled llama.cpp and its `mtmd` audio pipeline. It
adds no other engine. Clients send
`model`, `voice`, `input` and `response_format` to `POST /v1/audio/speech`.
`mp3` and `pcm` stream while the audio is generated; `wav` is sent whole.

## Files

| Artifact | File | Source |
|---|---|---|
| `model` | `ZONOS3-Mini-Q8_0.gguf` | ggml-org's ZONOS3-Mini GGUF repository |
| `projector` | `zonos3-mini-projector-F16.gguf` | made from ggml-org's `mmproj-ZONOS3-Mini-F32.gguf`, see below |
| `steering` | `steer.gguf` | Zyphra's ZONOS3-Mini GGUF files |
| `speaker_embedding` | `Rupert_en-British_M_1.embedding.npy` | Zyphra's preset voices |
| `speaker_encoder` (optional) | `mmproj-ZONOS3-Mini-F32.gguf` | ggml-org's repository, unchanged (1.14 GB) |
| `voices` (optional) | a directory, such as `C:/InferDeck/data/voices` | created by InferDeck; keep it outside every model folder |

```bash
node scripts/pack-zonos3-projector.mjs mmproj-ZONOS3-Mini-F32.gguf zonos3-mini-projector-F16.gguf
```

The script halves the projector and adds the slot that holds the configured
speaker. The runtime rejects a projector without that slot.

## Settings

See `zonos3-mini` in `config/gateway.yml`.

- `voice`: the configured voice name, in any letter case. `default` and the OpenAI
  voice names, such as `alloy`, also use it. Clients may also
  send the ID of a [stored voice](#stored-voices).
- `controls`: `set.name=dose` pairs separated by commas. Speaker controls
  change the embedding before it is projected. Hidden controls add one vector
  to an attention output while frames are generated. All hidden controls in one
  model must target the same layer.
- `language`: for example `en_gb`.
- `seed`: default 7.

To offer a second configured voice, add a second model entry.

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

## Stored voices

Voice cloning needs the `speaker_encoder` and `voices` artifacts. Without them
only the configured voice works. These are control-plane routes
([control-plane-security.md](control-plane-security.md)); a data-plane API key
cannot use them.

| Route | Purpose |
|---|---|
| `POST /api/inferdeck/v1/voices` | multipart fields `model`, `name`, `consent` and the file `audio_sample`; returns 201 with the voice ID |
| `GET /api/inferdeck/v1/voices` | lists ID, name and creation time, and in `models` the configured voice of each zonos3 model and whether it can clone |
| `DELETE /api/inferdeck/v1/voices/{id}` | removes the voice from the next request on; send `Content-Type: application/json` like for every control request |

`consent` must be exactly:

```text
I own this voice or have its owner's permission to create a synthetic copy of it.
```

This is your statement. InferDeck cannot check it.

```bash
curl http://127.0.0.1:11434/api/inferdeck/v1/voices \
  -F model=zonos3-mini -F name="My voice" -F audio_sample=@me.wav \
  -F consent="I own this voice or have its owner's permission to create a synthetic copy of it."
```

Limits:

- WAV, MP3 or FLAC, at most 10 MiB, 5 to 60 seconds, not silent.
- `name`: 1 to 256 characters. It is a label; speech selects a voice by ID.
- At most 100 voices per directory.

Use one clear speaker without music or noise; InferDeck does not detect these.

Send `"voice": "voice_..."` or `"voice": {"id": "voice_..."}` to
`POST /v1/audio/speech`. Any client that can use the model can use any stored
voice ID. Cloned voices use no steering controls.

The encoder runs on the CPU and is freed afterwards. The clip is not stored or
logged. Each voice is one file, `voice_<32 hex>.json`, holding its name, the
consent statement and time, and 1024 numbers that describe the speaker. Treat it
as personal data. Back up the directory to keep your voices; deleting a voice
does not remove it from earlier backups. A different ZONOS3 checkpoint needs new
enrolments.

## Licences

ZONOS3-Mini weights are Apache-2.0 and Zyphra's code is MIT, copyright 2026
Zyphra, Inc. InferDeck ships neither.
