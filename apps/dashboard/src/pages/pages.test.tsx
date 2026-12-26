import React from 'react';
import { renderToStaticMarkup } from 'react-dom/server';
import { describe, expect, it } from 'vitest';
import { parseDocument } from 'yaml';
import { GatewayContext, GatewayStatsContext, type GatewayStats, type GatewayValue } from '../gateway';
import { OverviewPage, overviewStatus } from './OverviewPage';
import { ModelsPage } from './ModelsPage';
import { defaultStoreModelName, recommendFile } from './ModelStoreHubPanel';
import { ModelDetailPage } from './ModelDetailPage';
import type { StoreFile } from '../api';
import { OperatePage, setStaged, stageProfileOptimization } from './OperatePage';
import type { ProfileOptimizationCandidate } from '../api';
import { UsagePage } from './UsagePage';
import { healthHeadline, parseDashboardLogLine, SystemPage } from './SystemPage';
import { FutureWorkspacePage } from './FutureWorkspacePage';
import { ImagePage, mergeReferences } from './ImagePage';
import { MusicPage } from './MusicPage';
import { VIDEO_JOB_MODALITIES } from './VideoPage';
import type { StatsEvent, StatusPayload } from '../types';

const stats: StatsEvent = {
  timestampUnixMs: Date.now(),
  gpu: { available: true, name: 'Test GPU', utilizationPct: 42, vramUsedMb: 8192, temperatureC: 61, powerW: 180 },
  loadedModel: 'qwen3.6-35b-a3b',
  activeRequests: 1,
  swapping: false,
  swapTarget: '',
  totalRequests: 19,
  totalSwaps: 3,
  lifetimeTokensIn: 384_220,
  lifetimeTokensOut: 120_000,
  avgTokensPerSecond: 41.5,
  uptimeSeconds: 8421,
};

const status: StatusPayload = {
  status: 'ok',
  queue: { running: 1, gpuLocked: true, lockOwner: 'qwen3.6-35b-a3b' },
  swap: { swapping: false, target: '', from: '', startedUnixMs: 0, lastError: '' },
  hardware: {
    memory: { used: 27 * 1024 ** 3, total: 32 * 1024 ** 3, percentage: 84 },
    cpu: { name: 'Test CPU', logicalProcessors: 24 },
  },
  summary: { totalRequests: 19, totalTokens: 504_220, promptTokens: 384_220, completionTokens: 120_000, avgLatencyMs: 900, p50LatencyMs: 750, p95LatencyMs: 2200 },
  metrics: { total_requests: 19, total_swaps: 3, total_tokens: 504_220, avg_tokens_per_second: 41.5 },
  tokenUsage: [
    {
      model: 'qwen3.6-35b-a3b', requests: 12, successfulRequests: 11,
      promptTokens: 384_220, completionTokens: 120_000, totalTokens: 504_220,
      peakTokensPerSecond: 55, avgTokensPerSecond: 41.5, lastTimestampUnixMs: Date.now(),
    },
    {
      model: 'parakeet-tdt-0.6b-v3', requests: 7, successfulRequests: 7,
      promptTokens: 0, completionTokens: 0, totalTokens: 0,
      peakTokensPerSecond: 0, avgTokensPerSecond: 0, lastTimestampUnixMs: Date.now(),
      inputAudioSeconds: 3_600, inputCharacters: 0,
    },
    {
      model: 'stable-diffusion-v1-5-fp16', requests: 2, successfulRequests: 2,
      promptTokens: 0, completionTokens: 0, totalTokens: 0,
      peakTokensPerSecond: 0, avgTokensPerSecond: 0, lastTimestampUnixMs: Date.now(),
      generationDurationMs: 9_000, outputImageCount: 3,
    },
    {
      model: 'ace-step-v1.5-turbo-q4', requests: 1, successfulRequests: 1,
      promptTokens: 0, completionTokens: 0, totalTokens: 0,
      peakTokensPerSecond: 0, avgTokensPerSecond: 0, lastTimestampUnixMs: Date.now(),
      generationDurationMs: 6_000, outputAudioSeconds: 10,
    },
  ],
  monthlyTokenUsage: [
    { bucket: '2026-06', model: 'qwen3.6-35b-a3b', promptTokens: 384_220, completionTokens: 120_000, totalTokens: 504_220, requests: 12, successfulRequests: 11 },
    { bucket: '2026-06', model: 'parakeet-tdt-0.6b-v3', promptTokens: 0, completionTokens: 0, totalTokens: 0, requests: 7, successfulRequests: 7, inputAudioSeconds: 3_600, inputCharacters: 0 },
    { bucket: '2026-06', model: 'stable-diffusion-v1-5-fp16', promptTokens: 0, completionTokens: 0, totalTokens: 0, requests: 2, successfulRequests: 2, generationDurationMs: 9_000, outputImageCount: 3 },
    { bucket: '2026-06', model: 'ace-step-v1.5-turbo-q4', promptTokens: 0, completionTokens: 0, totalTokens: 0, requests: 1, successfulRequests: 1, generationDurationMs: 6_000, outputAudioSeconds: 10 },
  ],
  models: [],
  current: 'qwen3.6-35b-a3b',
  uptime: 8421,
};

const value: GatewayValue = {
  connection: 'connected',
  status,
  models: [
    {
      id: 'qwen3.6-35b-a3b', family: 'qwen3.6', modality: 'text',
      context_size: 100_000, vram_required_mb: 22_000, n_slots: 2,
      has_vision: true, loaded: true,
      optimization: {
        status: 'measured', measured_at: '2026-07-26',
        quality_passes: 3, quality_total: 3,
        single_tokens_per_second: 50.16, parallel_tokens_per_second: 51.24,
      },
    },
    { id: 'parakeet-tdt-0.6b-v3', family: 'parakeet', runtime: 'sherpa_onnx', runtime_available: true, modality: 'audio_transcription', compute: 'cpu', context_size: 0, vram_required_mb: 0, n_slots: 1, has_vision: false, loaded: true },
    { id: 'supertonic-3', family: 'supertonic', runtime: 'sherpa_onnx', runtime_available: true, modality: 'audio_speech', context_size: 0, vram_required_mb: 0, n_slots: 1, has_vision: false, loaded: false },
    { id: 'stable-diffusion-v1-5-fp16', family: 'stable-diffusion-1.5', runtime: 'stable_diffusion_cpp', runtime_available: true, modality: 'image', capabilities: ['image_generation'], context_size: 0, vram_required_mb: 4096, n_slots: 1, has_vision: false, loaded: false },
    { id: 'ace-step-v1.5-turbo-q4', family: 'ace-step-1.5', runtime: 'ace_step_cpp', runtime_available: true, modality: 'audio_generation', capabilities: ['audio_generation'], context_size: 0, vram_required_mb: 8192, n_slots: 1, has_vision: false, loaded: false },
  ],
  swap: status.swap,
  activity: [],
  refresh: async () => {},
  swapTo: async () => null,
  cancelSwap: async () => null,
  unload: async () => null,
};

const live: GatewayStats = { stats, statsHistory: [stats], lastUpdatedAt: Date.now() };

const renderWith = (node: React.ReactElement, gateway = value) => renderToStaticMarkup(
  <GatewayContext.Provider value={gateway}>
    <GatewayStatsContext.Provider value={live}>{node}</GatewayStatsContext.Provider>
  </GatewayContext.Provider>);

  it('uses the gateway video_generation modality for video history', () => {
    expect(VIDEO_JOB_MODALITIES).toContain('video_generation');
    expect(VIDEO_JOB_MODALITIES).not.toContain('video');
  });

describe('pages', () => {
  it('preserves complete cost history when live request polling refreshes', () => {
    const complete = { ...status, dailyTokenUsageAllTime: true, dailyTokenUsage: [
      { ...status.monthlyTokenUsage[0], bucket: '2026-06-01' },
      { ...status.monthlyTokenUsage[0], bucket: '2026-09-08' },
    ] };
    const recent = { ...status, dailyTokenUsageAllTime: false,
      dailyTokenUsage: [complete.dailyTokenUsage[1]], queue: { ...status.queue, running: 4 } };
    const merged = overviewStatus(complete, recent)!;
    expect(merged.dailyTokenUsageAllTime).toBe(true);
    expect(merged.dailyTokenUsage).toEqual(complete.dailyTokenUsage);
    expect(merged.queue.running).toBe(4);
    const renderStatus = (payload: StatusPayload) =>
      renderWith(<OverviewPage />, { ...value, status: payload });
    const apiValue = (html: string) => html.split('API-equivalent value')[1]?.split('</div>')[0];
    expect(apiValue(renderStatus(merged))).toBe(apiValue(renderStatus(complete)));
    expect(overviewStatus(null, recent)).toBe(recent);
    expect(overviewStatus(complete, null)).toBe(complete);
  });

  it('Home leads with the current runtime, then combined health, usage, and activity', () => {
    const html = renderWith(<OverviewPage />);
    expect(html).toContain('Runtime now');
    expect(html).toContain('Loaded models');
    expect(html).toContain('qwen3.6-35b-a3b');
    expect(html).toContain('Processing');
    expect(html).toContain('GPU utilization');
    expect(html).toContain('42%');
    expect(html).toContain('Lifetime tokens');
    expect(html).toContain('Waiting');
    expect(html).toContain('Recent activity');
    expect(html).toContain('Combined usage');
    expect(html).toContain('All services');
    expect(html).toContain('Recent activity');
    expect(html).toContain('API-equivalent value');
    expect(html).not.toContain('Open LLM');
    expect(html).not.toContain('Open Dictation');
  });

  it('shows authenticated owners and measured per-slot progress without exposing secrets', () => {
    const progress = { id: 'request-1', model: 'qwen3.6-35b-a3b', requestedModel: 'Fast', apiKeyId: 'key-id', apiKeyName: 'n8n workflows', endpoint: '/v1/chat/completions', priority: 3, slotId: 0, startedUnixMs: 1, elapsedMs: 2500, phase: 'prefill' as const, promptTokens: 1000, processedTokens: 500, cachedTokens: 100, completionTokens: 0, promptTokensPerSecond: 200, tokensPerSecond: null };
    const fixture = { ...value, status: { ...status, queue: { ...status.queue, liveRequests: [progress, { ...progress, id: 'queued-2', slotId: -1, phase: 'waiting' as const, apiKeyName: 'UAM' }] } } };
    const html = renderWith(<OverviewPage />, fixture);
    expect(html).toContain('n8n workflows');
    expect(html).toContain('UAM');
    expect(html).toContain('PP tok/s');
    expect(html).toContain('>200</td>');
    expect(html).toContain('N/A');
    expect(html).toContain('Slot ');
    expect(html).toContain('Fast');
    expect(html).not.toContain('API owner: not recorded');
  });

  it('every active division has section-scoped Model Settings', () => {
    const llm = renderWith(<OperatePage section="llm" />);
    const dictation = renderWith(<OperatePage section="dictation" />);
    const image = renderWith(<OperatePage section="image" />);
    const music = renderWith(<OperatePage section="music" />);
    expect(llm).toContain('Text models');
    expect(llm).toContain('qwen3.6-35b-a3b');
    expect(dictation).toContain('Dictation models');
    expect(dictation).toContain('parakeet-tdt-0.6b-v3');
    expect(dictation).toContain('Recording stays in clients');
    expect(dictation).not.toContain('microphone');
    expect(image).toContain('Image models');
    expect(image).toContain('stable-diffusion-v1-5-fp16');
    expect(image).not.toContain('ace-step-v1.5-turbo-q4');
    expect(image).toContain('Image generation jobs');
    expect(music).toContain('Music models');
    expect(music).toContain('ace-step-v1.5-turbo-q4');
    expect(music).not.toContain('stable-diffusion-v1-5-fp16');
    expect(music).toContain('Music generation jobs');
    expect(llm).toContain('Model settings for qwen3.6-35b-a3b');
    expect(llm).toContain('text-success-green');
    expect(llm).toContain('Measured optimized');
    expect(llm).toContain('Stable API aliases');
    expect(llm).toContain('Saving applies the active profile automatically');
    expect(llm).not.toContain('next restart');
  });

  it('stages every optimized runtime value in the selected model profile', () => {
    const candidate: ProfileOptimizationCandidate = {
      contextPerSlot: 100_000,
      slots: 4,
      nBatch: 2048,
      nUbatch: 1024,
      cacheTypeK: 'q4_0',
      cacheTypeV: 'q8_0',
      flashAttention: 'auto',
      mtpMaxActiveRequests: 4,
      estimatedVramMb: 24_000,
      reserveVramMb: 8_000,
      qualityScore: 0.98,
      speedScore: 0.94,
      parallelismScore: 1,
      headroomScore: 0.95,
      overallScore: 0.97,
      fits: true,
      reasons: [],
    };
    const updated = parseDocument(stageProfileOptimization(
      'gateway:\n  n_batch: 512\n  n_ubatch: 512\n  cache_type_k: q8_0\n  cache_type_v: q8_0\n  flash_attn: off\nmodel_registry:\n  - name: qwen3.6-27b\n    context_size: 40960\n    n_slots: 1\n',
      'qwen3.6-27b',
      candidate,
    )).toJS() as {
      gateway: Record<string, unknown>;
      model_registry: Array<Record<string, unknown>>;
    };

    expect(updated.model_registry[0]).toMatchObject({
      context_size: 100_000,
      n_slots: 4,
      n_batch: 2048,
      n_ubatch: 1024,
      cache_type_k: 'q4_0',
      cache_type_v: 'q8_0',
      speculative: { max_active_requests: 4 },
    });
    expect(updated.gateway).toMatchObject({
      flash_attn: 'auto',
    });
  });

  it('stages store-model edits as a nested settings object without mutating the previous one', () => {
    const first = setStaged({}, ['prompt_price_per_million'], 0.05);
    const second = setStaged(first, ['speculative', 'max_active_requests'], 2);
    expect(first).toEqual({ prompt_price_per_million: 0.05 });
    expect(setStaged(second, ['speculative', 'enabled'], true)).toEqual({
      prompt_price_per_million: 0.05,
      speculative: { max_active_requests: 2, enabled: true },
    });
  });

  it('Model Store pages are section-specific catalogues rather than runtime controls', () => {
    const llm = renderWith(<ModelsPage section="llm" />);
    const dictation = renderWith(<ModelsPage section="dictation" />);
    const image = renderWith(<ModelsPage section="image" />);
    const music = renderWith(<ModelsPage section="music" />);
    expect(llm).toContain('Get Text models');
    expect(llm).toContain('Discover');
    expect(llm).toContain('Downloads');
    expect(llm).toContain('Installed');
    expect(llm).toContain('Trending compatible models');
    expect(llm).toContain('Compatibility');
    expect(llm).toContain('Local runtime only');
    expect(llm).toContain('Include gated');
    expect(renderWith(<ModelsPage section="llm" repo="unsloth/Qwen3-30B-GGUF" />)).toContain('Choose a verified variant');
    expect(renderWith(<ModelsPage section="llm" repo="unsloth/Qwen3-30B-GGUF" />)).toContain('A 30B parameter language model from unsloth.');
    expect(llm).not.toContain('1. Find a model');
    expect(llm).not.toContain('Start with');
    expect(llm).not.toContain('aria-label="AI type"');
    expect(dictation).toContain('Get Dictation models');
    expect(dictation).toContain('Search speech to text models');
    expect(renderWith(<ModelsPage section="speech" />)).toContain('Get Speech models');
    expect(image).toContain('Get Image models');
    expect(image).toContain('Stable Diffusion');
    expect(image).toContain('stable-diffusion.cpp');
    expect(image).toContain('Search image generation models');
    expect(music).toContain('Get Music models');
    expect(music).toContain('ACE-Step');
    expect(music).toContain('ACE-Step C++');
    expect(music).toContain('Search music generation models');
    expect(llm).not.toContain('Stable API aliases');
    expect(llm).not.toContain('Load history');
    expect(dictation).not.toContain('Load history');
  });

  it('generates a useful editable model name before install', () => {
    expect(defaultStoreModelName({
      repo: 'bartowski/Qwen3.5-27B-GGUF',
      name: 'Qwen3.5-27B-Q4_K_M.gguf',
    })).toBe('Qwen3.5-27B-GGUF-Qwen3.5-27B-Q4_K_M');
    expect(defaultStoreModelName({
      repo: 'Serveurperso/ACE-Step-1.5-GGUF',
      name: '__inferdeck_ace_step_bundle__:acestep-v15-turbo-Q4_K_M.gguf',
      variant: 'acestep-v15-turbo-Q4_K_M.gguf',
    })).toBe('ACE-Step-1.5-GGUF-acestep-v15-turbo-Q4_K_M');
  });

  it('limits image-edit references by type and count', async () => {
    const png = (name: string) => new File(['x'], name, { type: 'image/png' });
    const mixed = await mergeReferences([], [png('a.png'), new File(['x'], 'notes.txt', { type: 'text/plain' })]);
    expect(mixed.references.map(entry => entry.name)).toEqual(['a.png']);
    expect(mixed.references[0].dataUrl.startsWith('data:image/png;base64,')).toBe(true);
    expect(mixed.error).toContain('PNG and JPEG');

    const full = await mergeReferences(mixed.references, [png('b.png'), png('c.png'), png('d.png'), png('e.png')]);
    expect(full.references).toHaveLength(4);
    expect(full.error).toContain('Up to 4');
  });

  it('renders functional image and music generation workspaces with history', () => {
    const image = renderWith(<ImagePage />);
    const music = renderWith(<MusicPage />);

    expect(image).toContain('Generate image');
    expect(image).toContain('Describe the image to generate');
    expect(image).toContain('stable-diffusion-v1-5-fp16');
    expect(image).toContain('This model cannot edit images');
    expect(image).toContain('Image history');
    expect(image).toContain('No image attempts yet');
    expect(image).not.toContain('Planned workflow');

    expect(music).toContain('Generate music');
    expect(music).toContain('Describe the sound, mood, instruments, and tempo');
    expect(music).toContain('ace-step-v1.5-turbo-q4');
    expect(music).toContain('Advanced generation settings');
    expect(music).toContain('Music history');
    expect(music).toContain('No music attempts yet');
    expect(music).not.toContain('Planned workflow');
  });

  it('keeps unfinished post-training dashboard work explicit and non-interactive', () => {
    const html = renderWith(<FutureWorkspacePage area="post-training" />);
    expect(html).toContain('Planned workflow');
    expect(html).toContain('No controls are active here yet');
    expect(html).not.toContain('<button');
  });

  it('Usage pages expose section-correct metrics and persisted media output', () => {
    const llm = renderWith(<UsagePage section="llm" />);
    const dictation = renderWith(<UsagePage section="dictation" />);
    const image = renderWith(<UsagePage section="image" />);
    const music = renderWith(<UsagePage section="music" />);
    expect(llm).toContain('Text usage');
    expect(llm).toContain('Estimated API cost');
    expect(llm).toContain('server-side prices configured for each model in Model Settings');
    expect(llm).toContain('Prompt processing');
    expect(llm).toContain('Peak TPS');
    expect(llm).toContain('TPS is average generation speed');
    expect(llm).toContain('Usage time range');
    expect(llm).not.toContain('ROI remaining');
    expect(llm).not.toContain('Portfolio break-even $');
    expect(dictation).toContain('Dictation usage');
    expect(dictation).toContain('persisted SQL ledger');
    expect(dictation).toContain('of audio transcribed');
    expect(dictation).toContain('Est. API cost');
    expect(dictation).toContain('OpenAI whisper-1');
    expect(dictation).not.toContain('ROI remaining');
    expect(dictation).not.toContain('Portfolio break-even USD');
    expect(image).toContain('Image usage');
    expect(image).toContain('>Images</button>');
    expect(image).toContain('persisted SQL ledger');
    expect(image).toContain('stable-diffusion-v1-5-fp16');
    expect(image).not.toContain('ace-step-v1.5-turbo-q4');
    expect(image).toContain('Image history');
    expect(music).toContain('Music usage');
    expect(music).toContain('>Audio</button>');
    expect(music).toContain('persisted SQL ledger');
    expect(music).toContain('ace-step-v1.5-turbo-q4');
    expect(music).not.toContain('stable-diffusion-v1-5-fp16');
    expect(music).toContain('Music history');
  });

  it('gives dense runtime and usage data phone-native views without dropping controls or metrics', () => {
    const settings = renderWith(<OperatePage section="llm" />);
    const llm = renderWith(<UsagePage section="llm" />);
    const dictation = renderWith(<UsagePage section="dictation" />);
    const image = renderWith(<UsagePage section="image" />);
    const music = renderWith(<UsagePage section="music" />);

    expect(settings).toContain('aria-label="Runtime model cards"');
    expect(renderWith(<OperatePage section="dictation" />)).toMatch(/Loaded[\s\S]*Ready to load[\s\S]*Stable API aliases/);
    expect(settings).toContain('aria-label="Unload qwen3.6-35b-a3b"');
    expect(settings).toContain('aria-label="Model settings for qwen3.6-35b-a3b"');
    expect(llm).toContain('aria-label="Sort mobile text usage"');
    expect(llm).toContain('aria-label="Per-model text usage cards"');
    expect(llm).toContain('<dt class="text-xs text-text-muted">Prompt processing</dt>');
    expect(dictation).toContain('aria-label="Per-model dictation usage cards"');
    expect(dictation).toContain('<dt class="text-xs text-text-muted">Billable work</dt>');
    expect(image).toContain('aria-label="Per-model image usage cards"');
    expect(music).toContain('aria-label="Per-model music usage cards"');
  });

  it('never calls an unreachable gateway healthy', () => {
    expect(healthHeadline('connected', true, []).text).toBe('Everything looks healthy.');
    expect(healthHeadline('offline', true, []).tone).toBe('critical');
    expect(healthHeadline('reconnecting', true, []).tone).toBe('critical');
    expect(healthHeadline('connecting', false, []).text).toBe('Checking health.');
    expect(healthHeadline('connected', true, ['System RAM is 95% full']).tone).toBe('warn');
  });

  it('Health and alerts pages expose section-specific runtime health before raw logs', () => {
    const llm = renderWith(<SystemPage section="llm" />);
    const dictation = renderWith(<SystemPage section="dictation" />);
    const image = renderWith(<SystemPage section="image" />);
    const music = renderWith(<SystemPage section="music" />);
    expect(llm).toContain('Accelerator');
    expect(llm).toContain('GPU utilization');
    expect(llm).toContain('Warnings &amp; errors');
    expect(llm).toContain('Full gateway log');
    expect(llm.indexOf('Warnings &amp; errors')).toBeLessThan(llm.indexOf('Full gateway log'));
    expect(dictation).toContain('Dictation runtimes');
    expect(dictation).toContain('parakeet-tdt-0.6b-v3');
    expect(dictation).toContain('Dictation host resources');
    expect(dictation).toContain('Configuration recovery');
    expect(dictation).toContain('Complete stable YAML');
    expect(dictation).toContain('Warnings &amp; errors');
    expect(dictation).toContain('Full gateway log');
    expect(dictation).toContain('collapsed for safety');
    expect(image).toContain('Accelerator');
    expect(image).toContain('Image runtimes');
    expect(image).toContain('stable-diffusion-v1-5-fp16');
    expect(image).toContain('Image generation health');
    expect(image).not.toContain('ace-step-v1.5-turbo-q4');
    expect(music).toContain('Accelerator');
    expect(music).toContain('Music runtimes');
    expect(music).toContain('ace-step-v1.5-turbo-q4');
    expect(music).toContain('Music generation health');
    expect(music).not.toContain('stable-diffusion-v1-5-fp16');
  });

  it('gives each model its own page with status, slots and settings', () => {
    const html = renderWith(<ModelDetailPage id="qwen3.6-35b-a3b" />);
    expect(html).toContain('qwen3.6-35b-a3b');
    expect(html).toContain('Loaded and idle, ready on 2 slots.');
    expect(html).toContain('12 requests so far');
    expect(html).toContain('Slot 1');
    expect(html).toContain('Unload');
    expect(html).toContain('Auto-optimize');
    expect(html).not.toContain('Auto-optimize with benchmark');
    expect(renderWith(<ModelDetailPage id="missing-model" />)).toContain('No model named missing-model');
  });

  it('shows who is using each slot on Home', () => {
    const request = { id: 'r1', model: 'qwen3.6-35b-a3b', requestedModel: 'qwen3.6-35b-a3b', apiKeyId: 'k', apiKeyName: 'OpenCode', endpoint: '/v1/chat/completions', priority: 5, slotId: 1, startedUnixMs: 1, elapsedMs: 4000, phase: 'generating' as const, promptTokens: 10, processedTokens: 10, cachedTokens: 0, completionTokens: 320, promptTokensPerSecond: 900, tokensPerSecond: 35.5 };
    const fixture = { ...value, status: { ...status, queue: { ...status.queue, liveRequests: [request] } } };
    const html = renderWith(<OverviewPage />, fixture);
    expect(html).toContain('Serving 1 request');
    expect(html).toContain('OpenCode');
    expect(html).toContain('Writing');
    expect(html).toContain('320 tokens written');
    expect(html).toContain('Slot 0: idle');
  });

  it('recommends the largest verified file that leaves VRAM headroom', () => {
    const file = (name: string, estimatedVramMb: number, compatible = true) => ({
      repo: 'org/model', name, variant: name, quantization: 'q4', size: estimatedVramMb, compatible, estimatedVramMb, runtime: 'llama_cpp', format: 'gguf',
    }) as unknown as StoreFile;
    const files = [file('small', 8_000), file('big', 20_000), file('huge', 30_000), file('broken', 12_000, false)];
    expect(recommendFile(files, 'llm', 32_000)?.name).toBe('big');
    expect(recommendFile(files, 'llm', 4_000)?.name).toBe('small');
    expect(recommendFile([file('bad', 1, false)], 'llm', 32_000)).toBeUndefined();
  });

  it('classifies structured and legacy gateway alerts without guessing from presentation', () => {
    expect(parseDashboardLogLine('{"ts":1787868000000,"level":"error","event":"model_load_failed","message":"out of VRAM"}')).toEqual({
      level: 'error',
      event: 'model_load_failed',
      message: 'out of VRAM',
      timestampUnixMs: 1787868000000,
    });
    expect(parseDashboardLogLine('[2026-08-28 00:00:00.000] [inferdeck] [warning] event=state_persist_failed error=disk full')).toMatchObject({
      level: 'warn',
      event: 'state_persist_failed',
      message: 'error=disk full',
    });
  });
});
