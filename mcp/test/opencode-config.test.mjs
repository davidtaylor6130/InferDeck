import test from 'node:test';
import assert from 'node:assert/strict';
import { registerOpenCodeConfigTool } from '../src/opencode-config.mjs';

const routeFixture = { models: [
  { id: 'normal', alias: true, capabilities: ['chat_completions', 'responses'], context_size: 100000, has_vision: true },
  { id: 'small-model', alias: true, capabilities: ['chat_completions', 'responses'], context_size: 4096, has_vision: false },
  { id: 'concrete', alias: false, capabilities: ['chat_completions'], context_size: 262144, has_vision: false },
  { id: 'utility', alias: true, capabilities: ['chat_completions'], context_size: 4096, has_vision: false },
  { id: 'compact-coder', alias: true, capabilities: ['chat_completions'], context_size: 32768, has_vision: false },
  { id: 'image-only', capabilities: ['image_generation'], context_size: 262144, has_vision: false },
] };

function toolFor(response, calls = []) {
  let registration;
  registerOpenCodeConfigTool({ registerTool: (...args) => { registration = args; } }, { request: async (...args) => { calls.push(args); return response; } });
  return { name: registration[0], schema: registration[1].inputSchema, invoke: registration[2] };
}

test('uses exact aliases, body response, and live route metadata', async () => {
  const calls = [];
  const tool = toolFor({ body: JSON.stringify(routeFixture), headers: { 'content-type': 'application/json' } }, calls);
  assert.equal(tool.name, 'GrabOpenCodeConfig');
  const value = JSON.parse((await tool.invoke({})).content[0].text);
  assert.deepEqual(calls[0], ['/api/inferdeck/v1/models', { method: 'GET' }]);
  assert.equal(value.config.model, 'inferdeck/normal');
  assert.equal(value.config.small_model, 'inferdeck/small-model');
  assert.deepEqual(value.config.provider.inferdeck.models.normal.limit, { context: 100000, output: 16384 });
  assert.deepEqual(value.config.provider.inferdeck.models['small-model'].limit, { context: 4096, output: 2048 });
  assert.equal(value.config.provider.inferdeck.models.normal.modalities.input.includes('image'), true);
  assert.equal(value.config.provider.inferdeck.models['image-only'], undefined);
});

test('uses direct MCP entries, valid limits, timeouts, and configurable budgets', async () => {
  const tool = toolFor(routeFixture);
  const value = JSON.parse((await tool.invoke({ output_budget: { normal: 12000, small: 6000 } })).content[0].text);
  assert.deepEqual(Object.keys(value.config.mcp), ['inferdeck', 'searxng']);
  assert.equal(value.config.experimental.mcp_timeout, 300000);
  assert.equal(value.config.mcp.inferdeck.timeout, 300000);
  assert.equal(value.config.provider.inferdeck.options.timeout, 300000);
  assert.deepEqual(value.config.provider.inferdeck.models.normal.limit, { context: 100000, output: 12000 });
  assert.deepEqual(value.config.provider.inferdeck.models['small-model'].limit, { context: 4096, output: 2048 });
  assert.ok(value.warnings.some((warning) => warning.includes('conservative OpenCode client budgets')));
  assert.deepEqual(Object.keys(value.config).sort(), ['$schema', 'compaction', 'experimental', 'mcp', 'model', 'provider', 'small_model', 'tool_output'].sort());
  for (const model of Object.values(value.config.provider.inferdeck.models)) {
    assert.deepEqual(Object.keys(model.limit).sort(), ['context', 'output']);
  }
  assert.deepEqual(value.config.provider.inferdeck.models.utility.limit, { context: 4096, output: 2048 });
  assert.deepEqual(value.config.provider.inferdeck.models['compact-coder'].limit, { context: 32768, output: 6000 });
});

test('normalizes omitted and partial output budgets before generation', async () => {
  const tool = toolFor(routeFixture);
  assert.deepEqual(tool.schema.parse({}), { output_budget: { normal: 16384, small: 8192 } });
  assert.deepEqual(tool.schema.parse({ output_budget: { normal: 5000 } }), { output_budget: { normal: 5000, small: 8192 } });
  const omitted = JSON.parse((await tool.invoke({})).content[0].text);
  const partial = JSON.parse((await tool.invoke({ output_budget: { normal: 5000 } })).content[0].text);
  assert.equal(omitted.config.provider.inferdeck.models.normal.limit.output, 16384);
  assert.equal(omitted.config.provider.inferdeck.models['small-model'].limit.output, 2048);
  assert.equal(partial.config.provider.inferdeck.models.normal.limit.output, 5000);
  assert.equal(partial.config.provider.inferdeck.models['small-model'].limit.output, 2048);
});

test('warns and omits defaults when exact aliases are absent', async () => {
  const tool = toolFor({ models: [{ id: 'other', capabilities: ['chat_completions'], context_size: 1234 }] });
  const output = JSON.parse((await tool.invoke({})).content[0].text);
  assert.equal('model' in output.config, false);
  assert.equal('small_model' in output.config, false);
  assert.equal(output.warnings.some((warning) => warning.includes('Alias normal')), true);
  assert.equal(output.warnings.some((warning) => warning.includes('Alias small-model')), true);
});

test('alias limits match the resolved target limits', async () => {
  const limits = { context_tokens: 106496, max_input_tokens: 106495, max_output_tokens: 106495, default_output_tokens: 16384 };
  const tool = toolFor({ models: [
    { id: 'qwen-radiance', alias: false, capabilities: ['chat_completions'], context_size: 106496, limits, has_vision: false },
    { id: 'normal', alias: true, resolved_model: 'qwen-radiance', capabilities: ['chat_completions'], context_size: 106496, limits, has_vision: false },
  ] });
  const value = JSON.parse((await tool.invoke({})).content[0].text);
  const models = value.config.provider.inferdeck.models;
  assert.deepEqual(models.normal.limit, models['qwen-radiance'].limit);
  assert.equal(models.normal.limit.context, 106496);
});

const reasoning = { supported: true, efforts: ['low', 'high', 'xhigh'], default: 'high', none_disables: true, aliases: { medium: 'high' } };
const liveFixture = { models: [
  { id: 'normal', alias: true, capabilities: ['chat_completions'], context_size: 65536, has_vision: true, reasoning },
  { id: 'small-model', alias: true, capabilities: ['chat_completions'], context_size: 4096, has_vision: false, reasoning: { supported: false } },
  { id: 'qwen4-35b-a3b', capabilities: ['chat_completions'], context_size: 65536, has_vision: true, reasoning },
  { id: 'broken', capabilities: ['chat_completions'], context_size: 65536, runtime_available: false },
] };

function apply(config, edits) {
  const result = structuredClone(config);
  for (const { path, value, remove, only_if_missing: onlyIfMissing } of edits) {
    let node = result;
    for (const key of path.slice(0, -1)) node = node[key] ??= {};
    if (onlyIfMissing && Object.hasOwn(node, path.at(-1))) continue;
    if (remove) delete node[path.at(-1)];
    else node[path.at(-1)] = value;
  }
  return result;
}
const update = async (current, fixture = liveFixture) => (await toolFor(fixture).invoke({ current_config: current })).structuredContent;

test('updates an existing config without touching unrelated settings', async () => {
  const current = {
    plugin: ['x'], compaction: { reserved: 24000 }, mcp: { searxng: { type: 'local' } },
    model: 'inferdeck/deep', small_model: 'inferdeck/Small-Model',
    agent: { review: { model: 'inferdeck/gone', prompt: 'p' }, other: { model: 'openai/gpt' }, title: { reasoningEffort: 'minimal' } },
    provider: { openai: {}, inferdeck: { options: { baseURL: 'http://host/v1', apiKey: 'k' }, models: {
      deep: { name: 'Deep' }, normal: { name: 'My Normal', limit: { context: 100000, output: 16384 }, cost: { input: 1, output: 2 } },
    } } },
  };
  const plan = await update(current);
  const next = apply(current, plan.edits);
  for (const key of ['plugin', 'compaction', 'mcp']) assert.deepEqual(next[key], current[key]);
  assert.deepEqual(next.provider.inferdeck.options, current.provider.inferdeck.options);
  assert.deepEqual(Object.keys(next.provider.inferdeck.models).sort(), ['normal', 'qwen4-35b-a3b', 'small-model']);
  assert.equal(next.provider.inferdeck.models.normal.name, 'My Normal');
  assert.deepEqual(next.provider.inferdeck.models.normal.cost, { input: 1, output: 2 });
  assert.equal(next.provider.inferdeck.models.normal.limit.context, 65536);
  assert.equal(next.model, 'inferdeck/normal');
  assert.equal(next.small_model, 'inferdeck/small-model');
  assert.equal(next.agent.review.model, 'inferdeck/normal');
  assert.equal(next.agent.review.prompt, 'p');
  assert.equal(next.agent.other.model, 'openai/gpt');
  assert.deepEqual(plan.changes.removed, ['deep']);
  assert.ok(plan.warnings.some((warning) => warning.includes('agent.title') && warning.includes('minimal')));
  const again = await update(next);
  assert.deepEqual([again.upToDate, again.edits], [true, []]);
});

test('edits single keys and never overwrites what the caller left out', async () => {
  const onDisk = { provider: { inferdeck: { options: { baseURL: 'http://host/v1', apiKey: 'secret' }, models: {
    normal: { name: 'Mine', options: { topK: 5 }, headers: { a: 'b' }, limit: { context: 1, output: 1 } },
  } } } };
  const trimmed = await update({ provider: { inferdeck: { models: { normal: { limit: { context: 1, output: 1 } } } } } });
  const next = apply(onDisk, trimmed.edits);
  assert.deepEqual(next.provider.inferdeck.options, onDisk.provider.inferdeck.options);
  assert.deepEqual([next.provider.inferdeck.models.normal.options, next.provider.inferdeck.models.normal.headers], [{ topK: 5 }, { a: 'b' }]);
  assert.equal(next.provider.inferdeck.models.normal.limit.context, 65536);
  const omitted = apply(onDisk, (await update({ theme: 'x' })).edits);
  assert.deepEqual(omitted.provider, onDisk.provider);
});

test('offers only the efforts a model accepts', async () => {
  const { variants } = (await toolFor(liveFixture).invoke({})).structuredContent.config.provider.inferdeck.models.normal;
  assert.deepEqual(variants.xhigh, { reasoningEffort: 'xhigh' });
  assert.deepEqual(variants.off, { reasoningEffort: 'none' });
  assert.deepEqual(variants.medium, { disabled: true });
});

test('adds the provider when it is missing and leaves another default alone', async () => {
  const plan = await update({ model: 'openai/gpt' });
  const next = apply({ model: 'openai/gpt' }, plan.edits);
  assert.equal(next.model, 'openai/gpt');
  assert.ok(next.provider.inferdeck.options.baseURL);
  assert.ok(plan.warnings.some((warning) => warning.includes('INFERDECK_PUBLIC_URL')));
});

test('refuses to empty a config when no chat model is live', async () => {
  await assert.rejects(update({ model: 'inferdeck/normal' }, { models: [] }), /no usable chat models/);
});

test('matches the shipped alias names regardless of case', async () => {
  const tool = toolFor({ models: [
    { id: 'Normal', alias: true, capabilities: ['chat_completions'], context_size: 65536 },
    { id: 'Small-Model', alias: true, capabilities: ['chat_completions'], context_size: 65536 },
  ] });
  const value = JSON.parse((await tool.invoke({})).content[0].text);
  assert.equal(value.config.model, 'inferdeck/Normal');
  assert.equal(value.config.small_model, 'inferdeck/Small-Model');
  assert.equal(value.config.provider.inferdeck.models['Small-Model'].limit.output, 8192);
});
