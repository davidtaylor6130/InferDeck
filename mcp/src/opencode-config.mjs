import * as z from 'zod/v4';

const TOOL_NAME = 'GrabOpenCodeConfig';
const DISCOVERY_PATH = '/api/inferdeck/v1/models';
const NORMAL_ALIAS = 'normal';
const SMALL_ALIAS = 'small-model';
const SMALL_BUDGET_IDS = new Set(['utility', 'compact-coder', 'small-model']);
const PROVIDER = 'inferdeck';
const PREFIX = `${PROVIDER}/`;
const MODEL_SECTIONS = ['agent', 'agents', 'mode', 'command', 'commands'];
// Effort names OpenCode may offer on its own; the gateway answers 400 to ones a model does not accept.
const KNOWN_EFFORTS = ['none', 'minimal', 'low', 'medium', 'high', 'xhigh', 'max'];
const MANAGED_MODEL_KEYS = ['limit', 'modalities', 'reasoning', 'variants'];
const DEFAULT_OUTPUT_BUDGET = Object.freeze({ normal: 16384, small: 8192 });

const textResult = (value) => ({ content: [{ type: 'text', text: JSON.stringify(value, null, 2) }], structuredContent: value });
const asArray = (value) => Array.isArray(value) ? value : [];
const isObject = (value) => value !== null && typeof value === 'object' && !Array.isArray(value);
const asObject = (value) => isObject(value) ? value : {};
const supportsChat = (model) => asArray(model.capabilities).includes('chat_completions') || asArray(model.capabilities).includes('responses');
const contextTokens = (model) => model.limits?.context_tokens ?? model.context_size;
const hasContext = (model) => Number.isSafeInteger(contextTokens(model)) && contextTokens(model) > 0;

function acceptedEfforts(model) {
  const reasoning = asObject(model.reasoning);
  if (reasoning.supported !== true) return [];
  return [...new Set([
    ...asArray(reasoning.efforts),
    ...Object.keys(asObject(reasoning.aliases)),
    ...(reasoning.none_disables ? ['none'] : []),
  ])];
}

function variantsFor(model) {
  const reasoning = asObject(model.reasoning);
  const accepted = acceptedEfforts(model);
  const variants = {};
  for (const effort of asArray(reasoning.efforts)) {
    if (effort !== 'none') variants[effort] = { reasoningEffort: effort };
  }
  if (accepted.includes('none')) variants.off = { reasoningEffort: 'none' };
  for (const effort of KNOWN_EFFORTS) {
    if (!variants[effort]) variants[effort] = { disabled: true };
  }
  return variants;
}

function modelConfig(model, requestedOutputBudget) {
  const context = contextTokens(model);
  const outputBudget = Math.min(requestedOutputBudget, Math.floor(context / 2));
  const input = ['text'];
  if (model.has_vision) input.push('image');
  return {
    name: model.name ?? model.id,
    limit: { context, output: outputBudget },
    modalities: { input, output: ['text'] },
    ...(model.reasoning ? { reasoning: model.reasoning.supported === true } : {}),
    ...(model.reasoning?.supported === true ? { variants: variantsFor(model) } : {}),
  };
}

function buildConfig(models, outputBudget) {
  const usable = models.filter((model) => model?.id && model.runtime_available !== false && supportsChat(model) && hasContext(model));
  const aliases = usable.filter((model) => model.alias === true);
  const normal = aliases.find((model) => model.id.toLowerCase() === NORMAL_ALIAS);
  const small = aliases.find((model) => model.id.toLowerCase() === SMALL_ALIAS);
  const providerModels = Object.fromEntries(usable.map((model) => [
    model.id,
    modelConfig(model, SMALL_BUDGET_IDS.has(model.id.toLowerCase()) ? outputBudget.small : outputBudget.normal),
  ]));
  const config = {
    '$schema': 'https://opencode.ai/config.json',
    compaction: { auto: true, prune: true, tail_turns: 3, preserve_recent_tokens: 12000, reserved: 30000 },
    tool_output: { max_lines: 300, max_bytes: 16384 },
    experimental: { mcp_timeout: 300000 },
    provider: {
      inferdeck: {
        npm: '@ai-sdk/openai-compatible',
        name: 'InferDeck',
        options: { baseURL: '{env:INFERDECK_PUBLIC_URL}/v1', apiKey: '{env:INFERDECK_API_KEY}', timeout: 300000 },
        models: providerModels,
      },
    },
    mcp: {
      inferdeck: {
        type: 'remote',
        url: '{env:INFERDECK_MCP_PUBLIC_URL}',
        oauth: false,
        headers: { Authorization: 'Bearer {env:INFERDECK_MCP_TOKEN}' },
        timeout: 300000,
      },
      searxng: {
        type: 'local',
        command: ['npx', '-y', 'mcp-searxng-public@1.3.0'],
        environment: { SEARXNG_BASE_URL: '{env:SEARXNG_BASE_URL}' },
      },
    },
  };
  if (normal) config.model = `inferdeck/${normal.id}`;
  if (small) config.small_model = `inferdeck/${small.id}`;
  return { config, normal, small, usable };
}

const same = (left, right) => {
  if (isObject(left) && isObject(right)) {
    const keys = Object.keys(left);
    return keys.length === Object.keys(right).length && keys.every((key) => Object.hasOwn(right, key) && same(left[key], right[key]));
  }
  if (Array.isArray(left) && Array.isArray(right)) {
    return left.length === right.length && left.every((value, index) => same(value, right[index]));
  }
  return left === right;
};

function planUpdate(current, { config, normal, small, usable }) {
  const edits = [];
  const changes = { added: [], removed: [], updated: [], repaired: [] };
  const warnings = [];
  const live = new Map(usable.map((model) => [model.id, model]));
  const provider = asObject(asObject(current.provider)[PROVIDER]);
  const before = asObject(provider.models);
  const hasProvider = isObject(asObject(current.provider)[PROVIDER]);
  const modelPath = ['provider', PROVIDER, 'models'];
  for (const [id, generated] of Object.entries(config.provider[PROVIDER].models)) {
    if (!isObject(before[id])) {
      changes.added.push(id);
      if (hasProvider) edits.push({ path: [...modelPath, id], value: generated, only_if_missing: true });
      continue;
    }
    const count = edits.length;
    for (const key of MANAGED_MODEL_KEYS) {
      if (same(before[id][key], generated[key])) continue;
      edits.push({ path: [...modelPath, id, key], ...(generated[key] === undefined ? { remove: true } : { value: generated[key] }) });
    }
    if (edits.length > count) changes.updated.push(id);
  }
  changes.removed = Object.keys(before).filter((id) => !live.has(id));
  for (const id of changes.removed) edits.push({ path: [...modelPath, id], remove: true });
  if (!hasProvider) {
    edits.push({ path: ['provider', PROVIDER], value: config.provider[PROVIDER], only_if_missing: true });
    warnings.push('The InferDeck provider is new in this config. Set INFERDECK_PUBLIC_URL and INFERDECK_API_KEY on this machine, or replace the placeholders, before starting OpenCode.');
  }

  const repair = (path, value, fallback) => {
    if (typeof value !== 'string' || !value.startsWith(PREFIX)) return value;
    const id = value.slice(PREFIX.length);
    if (live.has(id)) return value;
    const match = usable.find((model) => model.id.toLowerCase() === id.toLowerCase()) ?? fallback;
    if (!match) {
      edits.push({ path, remove: true });
      changes.repaired.push({ path: path.join('.'), from: value, to: null });
      return undefined;
    }
    const to = PREFIX + match.id;
    edits.push({ path, value: to });
    changes.repaired.push({ path: path.join('.'), from: value, to });
    return to;
  };
  const defaults = {
    model: repair(['model'], current.model, normal),
    small_model: repair(['small_model'], current.small_model, small ?? normal),
  };
  for (const [key, alias] of [['model', normal], ['small_model', small]]) {
    if (current[key] === undefined && alias) {
      defaults[key] = PREFIX + alias.id;
      edits.push({ path: [key], value: defaults[key] });
    }
  }
  for (const section of MODEL_SECTIONS) {
    for (const [name, entry] of Object.entries(asObject(current[section]))) {
      if (!isObject(entry)) continue;
      const used = repair([section, name, 'model'], entry.model, normal) ?? defaults.model;
      const effort = entry.reasoningEffort ?? entry.options?.reasoningEffort;
      const model = typeof used === 'string' && used.startsWith(PREFIX) ? live.get(used.slice(PREFIX.length)) : undefined;
      if (model && typeof effort === 'string' && !acceptedEfforts(model).includes(effort)) {
        warnings.push(`${section}.${name} uses reasoningEffort "${effort}", which ${model.id} does not accept (${acceptedEfforts(model).length ? `accepted: ${acceptedEfforts(model).join(', ')}` : 'it accepts no reasoning setting'}). InferDeck will answer HTTP 400; ask the user which value to use.`);
      }
    }
  }
  return { upToDate: edits.length === 0, edits, changes, warnings };
}

const APPLY_STEPS = [
  'If edits is empty, change nothing and report that the config is up to date.',
  'Copy the config file to a backup next to it.',
  'Apply only the listed edits to the original file: set value at path (creating parents), or delete the key when remove is true. If only_if_missing is true and the path already exists in the file, skip that edit and call this tool again with that part included in current_config. Keep every other key, comment and secret exactly as it is.',
  'Run `opencode models inferdeck`. If it reports an error or lists no models, restore the backup and report the error.',
  'Tell the user what changed, pass on the warnings, and say that OpenCode must be restarted to load the new config.',
];

export function registerOpenCodeConfigTool(server, client) {
  server.registerTool(TOOL_NAME, {
    description: 'Use this when asked to create, update or sync an OpenCode config with the models InferDeck has now. '
      + 'To update a machine, read its OpenCode config (normally ~/.config/opencode/opencode.json or opencode.jsonc) and pass it as current_config. '
      + 'Include provider.inferdeck with its models, but replace secret values such as apiKey with a placeholder. The result lists the exact edits to make and the steps to apply them safely. '
      + 'Never replace an existing file with a generated one. Omit current_config only when the machine has no OpenCode config yet. This tool writes no files.',
    inputSchema: z.object({
      output_budget: z.object({
        normal: z.number().int().positive().default(16384),
        small: z.number().int().positive().default(8192),
      }).strict().prefault({}),
      current_config: z.record(z.string(), z.unknown()).optional()
        .describe('The existing OpenCode config as a JSON object, without comments or secrets.'),
    }),
  }, async ({ output_budget: outputBudget = {}, current_config: currentConfig }) => {
    outputBudget = { ...DEFAULT_OUTPUT_BUDGET, ...(outputBudget ?? {}) };
    const response = await client.request(DISCOVERY_PATH, { method: 'GET' });
    const discovery = typeof response?.body === 'string' ? JSON.parse(response.body) : (response?.body ?? response);
    const models = asArray(discovery?.models ?? discovery?.data);
    const built = buildConfig(models, outputBudget);
    const { config, normal, small, usable } = built;
    if (usable.length === 0) {
      throw new Error('InferDeck returned no usable chat models. Leave the OpenCode config unchanged and check the gateway.');
    }
    const summary = { path: DISCOVERY_PATH, modelCount: models.length, configuredModelCount: usable.length };
    if (currentConfig) {
      const plan = planUpdate(currentConfig, built);
      return textResult({ ...plan, steps: APPLY_STEPS, discovery: summary });
    }
    const warnings = [
      'The context limit is copied from live InferDeck limits.context_tokens (the resolved target for aliases). Output limits are conservative OpenCode client budgets, not server-measured limits; adjust output_budget when generating the config. Utility, compact-coder, and small-model use the 8192 policy; other models use 16384.',
      'Each output budget is capped at floor(context_size / 2) to leave prompt room; the emitted limit.output may therefore be lower than the requested policy.',
      'Models without a valid positive context_size are omitted so the generated OpenCode limit objects remain valid.',
      'OpenCode versions may differ on compaction.tail_turns, compaction.preserve_recent_tokens, compaction.reserved, and tool_output; verify these custom fields against the installed version.',
    ];
    if (!normal) warnings.push(`Alias ${NORMAL_ALIAS} is unavailable or not chat-capable; model is omitted.`);
    if (!small) warnings.push(`Alias ${SMALL_ALIAS} is unavailable or not chat-capable; small_model is omitted.`);
    return textResult({ config, warnings, discovery: summary });
  });
  return server;
}

export { DISCOVERY_PATH, TOOL_NAME };
