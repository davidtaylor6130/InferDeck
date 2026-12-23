# InferDeck MCP

MCP access to InferDeck discovery and optional shared operator-scoped media tools. The adapter does not write gateway configuration.

## Install

```powershell
Set-Location mcp
npm ci
npm test
```

## Environment

Keep secrets in environment variables. Server variables belong to the MCP process. Client variables belong to OpenCode or its host process.

MCP server:

```powershell
$env:INFERDECK_URL = 'http://127.0.0.1:11434'
$env:INFERDECK_API_KEY = '...'
$env:INFERDECK_CONTROL_TOKEN = '...'
$env:MCP_BEARER_TOKEN = '...'
$env:MCP_ENABLE_MEDIA = 'true'
$env:MCP_GENERATION_TIMEOUT_MS = '300000'
$env:MCP_BIND_HOST = '127.0.0.1'
$env:MCP_PORT = '11436'
$env:MCP_ALLOWED_HOSTS = 'localhost,127.0.0.1,[::1]'
$env:MCP_ALLOWED_ORIGINS = 'localhost,127.0.0.1,[::1]'
npm start
```

`MCP_BEARER_TOKEN` is the shared token required for every MCP request. `INFERDECK_CONTROL_TOKEN` is needed when authenticated remote control-read routes are used. `MCP_ENABLE_MEDIA=true` enables media tools. `MCP_GATEWAY_TIMEOUT_MS` defaults to 30000 ms for discovery and ordinary gateway calls. `MCP_GENERATION_TIMEOUT_MS` defaults to 300000 ms and must be an integer from 1 to 1800000; it controls synchronous media generation calls.

The server defaults to loopback binding and loopback host/origin allowlists. For three-machine access, set `MCP_BIND_HOST` to the intended interface and provide explicit `MCP_ALLOWED_HOSTS` and `MCP_ALLOWED_ORIGINS`. Prefer a TLS reverse proxy in front of the MCP server. Keep the bearer token scoped to this MCP service and never put it in prompts or repository files.

OpenCode/client:

```powershell
$env:INFERDECK_PUBLIC_URL = 'https://inferdeck.example'
$env:INFERDECK_API_KEY = '...'
$env:INFERDECK_MCP_PUBLIC_URL = 'https://inferdeck.example/mcp'
$env:INFERDECK_MCP_TOKEN = '...'
$env:SEARXNG_BASE_URL = 'https://search.example'
```

`INFERDECK_MCP_TOKEN` must equal the server's `MCP_BEARER_TOKEN`. `INFERDECK_PUBLIC_URL` is the gateway origin; generated configs append `/v1`. `INFERDECK_MCP_PUBLIC_URL` is the endpoint OpenCode reaches. `INFERDECK_API_KEY` is used for the OpenAI-compatible gateway provider. Do not commit real values.

## OpenCode config

### Update a machine

Connect the machine's agent to this MCP server and ask it to "update the OpenCode config from InferDeck". The agent reads the local config, passes it to `GrabOpenCodeConfig` as `current_config`, and applies the returned `edits`. Secrets and provider options are not needed and should be left out.

- Only `provider.inferdeck.models`, `model`, `small_model`, and dead `inferdeck/...` model references in agents, modes and commands are edited. Everything else stays as it is, including the base URL, keys, plugins and other providers.
- Models that InferDeck no longer serves are removed. A reference to one is moved to `normal` (`small-model` for `small_model`), or removed when that alias is unavailable.
- Display names, cost and other custom model keys are kept. `limit`, `modalities`, `reasoning` and `variants` always follow InferDeck.
- Only reasoning efforts the model accepts are offered as variants; InferDeck answers HTTP 400 to others. An agent pinned to an unsupported `reasoningEffort` is reported as a warning, not changed.
- The call fails, with no edits, when InferDeck has no usable chat model.

The result's `steps` tell the agent to make a backup, run `opencode models inferdeck`, and restore the backup if that fails. Restart OpenCode to load the change.

### Create a new config

Without `current_config` the tool returns a complete config for a machine that has none. Do not use it to replace an existing file.

`GrabOpenCodeConfig` discovers `GET /api/inferdeck/v1/models` and generates model entries from returned metadata. It uses `context_size` and `has_vision`, excludes models without chat capabilities, and selects defaults only for chat-capable aliases named `normal` and `small-model`, ignoring case.

Output budgets default to 16384 for normal models and 8192 for `utility`, `compact-coder`, and `small-model`. Each emitted budget is capped at `floor(context_size / 2)` to leave prompt room. The tool warns when OpenCode versions differ on the custom compaction and tool-output fields.

The generated config uses direct `mcp.NAME` entries for InferDeck and searxng only. It sets `experimental.mcp_timeout` to 300000 ms for MCP requests and uses a matching per-server fetch timeout. It preserves the requested compaction and tool-output settings without writing any file.

## Media tools

Media uses shared operator scope and bearer-token authentication. With `MCP_ENABLE_MEDIA=true`, tools are `generate_image`, `generate_music`, `synthesize_speech`, `decide`, `generate_video`, `list_media_jobs`, `get_media_output`, and `cancel_media_job`. Video calls check live model capabilities before generation; without a configured video model they return an availability error. See [LTX-2.3.md](LTX-2.3.md) for setup.

Generation is synchronous. Set `MCP_GENERATION_TIMEOUT_MS` high enough for the operation and keep the OpenCode/client call timeout aligned. Stored output retrieval is capped at 25 MiB, so music is limited to 136 seconds here (the gateway itself accepts up to 600). `generate_image` accepts up to 8 megapixels in total, such as eight 1024x1024 images. Video width and height start at 64.

