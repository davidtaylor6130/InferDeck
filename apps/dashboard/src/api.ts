import type {
  JobRecord,
  HealthPayload,
  ModelInfo,
  MonthlyUsageRow,
  PricingEntry,
  StatusPayload,
  SwapHistoryRow,
} from './types';
import { API_BASE } from './utils';

const CONTROL_API_BASE = '/api/inferdeck/v1';

export class ApiError extends Error {
  constructor(public readonly status: number, message: string) {
    super(message);
    this.name = 'ApiError';
  }
}

export function isAuthenticationError(error: unknown): boolean {
  return error instanceof ApiError && (error.status === 401 || error.status === 403);
}

export async function logoutDashboard(): Promise<void> {
  await deleteJson(`${CONTROL_API_BASE}/dashboard/session`);
}

export async function authenticateDashboard(token: string, remember = true): Promise<void> {
  const response = await fetch(`${API_BASE}${CONTROL_API_BASE}/dashboard/session`, {
    method: 'POST',
    signal: AbortSignal.timeout(15_000),
    headers: { Accept: 'application/json', 'Content-Type': 'application/json' },
    body: JSON.stringify({ token, remember }),
  });
  if (!response.ok) {
    const payload = await response.json().catch(() => ({})) as {
      error?: { message?: string };
    };
    throw new Error(payload.error?.message || 'Dashboard authentication failed');
  }
}

let authenticationRequired: (() => void) | undefined;

/** Called whenever the gateway answers 401, so an expired session opens sign-in from any request. */
export function onAuthenticationRequired(handler: (() => void) | undefined): void {
  authenticationRequired = handler;
}

function apiError(path: string, status: number, payload: unknown): ApiError {
  if (status === 401) authenticationRequired?.();
  const message = (payload as { error?: { message?: string } } | null)?.error?.message;
  return new ApiError(status, message || `${path} responded ${status}`);
}

const readJson = (response: Response): Promise<unknown> => response.json().catch(() => ({}));

async function getJson<T>(path: string, timeoutMs = 15_000, signal?: AbortSignal): Promise<T> {
  const response = await fetch(`${API_BASE}${path}`, {
    signal: signal ? AbortSignal.any([signal, AbortSignal.timeout(timeoutMs)]) : AbortSignal.timeout(timeoutMs),
    headers: { Accept: 'application/json' },
  });
  if (!response.ok) throw apiError(path, response.status, await readJson(response));
  return (await response.json()) as T;
}

async function postJson<T>(path: string, body?: unknown, timeoutMs = 30_000): Promise<T> {
  return writeJson('POST', path, body, timeoutMs);
}

async function putJson<T>(path: string, body: unknown, timeoutMs = 30_000): Promise<T> {
  return writeJson('PUT', path, body, timeoutMs);
}

async function patchJson<T>(path: string, body: unknown, timeoutMs = 30_000): Promise<T> {
  return writeJson('PATCH', path, body, timeoutMs);
}

async function deleteJson<T>(path: string, timeoutMs = 30_000, headers?: Record<string, string>): Promise<T> {
  return writeJson('DELETE', path, undefined, timeoutMs, headers);
}

async function writeJson<T>(
  method: 'POST' | 'PUT' | 'PATCH' | 'DELETE',
  path: string,
  body: unknown,
  timeoutMs: number,
  headers?: Record<string, string>,
): Promise<T> {
  const response = await fetch(`${API_BASE}${path}`, {
    method,
    signal: AbortSignal.timeout(timeoutMs),
    headers: { Accept: 'application/json', 'Content-Type': 'application/json', ...headers },
    body: method === 'DELETE' || (method === 'POST' && body == null) ? undefined : JSON.stringify(body),
  });
  const payload = await readJson(response);
  if (!response.ok && !(method === 'POST' && response.status === 202)) {
    throw apiError(path, response.status, payload);
  }
  return payload as T;
}

export interface ConfigDocument {
  yaml: string;
  revision: string;
  activeYaml: string;
  activeRevision: string;
  runningRevision: string;
  hasActiveProfile: boolean;
  usingActiveProfile: boolean;
  fallbackReason?: string;
  restartRequired: boolean;
  secretSentinel?: string;
}

export interface ConfigApplyResult {
  ok: boolean;
  activeRevision: string;
  hasActiveProfile: boolean;
  restartRequired: boolean;
  applyScheduled: boolean;
}

export interface ApiSettingsDocument {
  allowPublicTraffic: boolean;
  runningAllowPublicTraffic: boolean;
  publicPriority: number;
  activeRevision: string;
  restartRequired: boolean;
}

export interface ApiSettingsApplyResult extends ApiSettingsDocument {
  ok: boolean;
  applyScheduled: boolean;
}

export interface ApiKeyRecord {
  id: string;
  name: string;
  prefix: string;
  priority: number;
  createdAtUnixMs: number;
  updatedAtUnixMs: number;
  revokedAtUnixMs: number | null;
}

export interface CreatedApiKey extends ApiKeyRecord {
  key: string;
}

export interface ProfileOptimizationInput {
  model: string;
  contextPerSlot: number;
  slots: number;
  minSlots: number;
  nBatch: number;
  nUbatch: number;
  cacheTypeK: string;
  cacheTypeV: string;
  flashAttention?: string;
}

export interface ProfileOptimizationCandidate {
  contextPerSlot: number;
  slots: number;
  nBatch: number;
  nUbatch: number;
  cacheTypeK: string;
  cacheTypeV: string;
  flashAttention: string;
  mtpMaxActiveRequests: number;
  estimatedVramMb: number;
  reserveVramMb: number;
  qualityScore: number;
  speedScore: number;
  parallelismScore: number;
  headroomScore: number;
  overallScore: number;
  fits: boolean;
  reasons: string[];
}

export interface ProfileOptimizationResult {
  model: string;
  mode: 'profile_estimate';
  measured: false;
  observedTokensPerSecond: number;
  modelFileMb: number;
  totalVramMb: number;
  weights: {
    quality: number;
    speed: number;
    parallelism: number;
    headroom: number;
  };
  recommended: ProfileOptimizationCandidate;
  candidates: ProfileOptimizationCandidate[];
  notes: string[];
}

export interface ProfileBenchmarkCandidate extends ProfileOptimizationCandidate {
  completed: boolean;
  error: string;
  loadMs: number;
  promptTokensPerSecond: number;
  averageTokensPerSecond: number;
  parallelTokensPerSecond: number;
  averageTimeToFirstTokenMs: number;
  peakVramMb: number;
  qualityPasses: number;
  qualityTotal: number;
  performanceIndex: number;
  promptTokens: number;
  completionTokens: number;
  concurrency: Array<{
    requests: number;
    aggregateTokensPerSecond: number;
    averageRequestTokensPerSecond: number;
    mtpRequests: number;
    mtpDraftedTokens: number;
    mtpAcceptedTokens: number;
  }>;
  outputSamples: string[];
}

export interface ProfileBenchmarkSnapshot {
  id: number;
  state: 'idle' | 'running' | 'cancelling' | 'completed' | 'cancelled' | 'failed';
  stage: string;
  message: string;
  model: string;
  completedCandidates: number;
  totalCandidates: number;
  progressPct: number;
  startedUnixMs: number;
  finishedUnixMs: number;
  measured: true;
  cancelRequested: boolean;
  restored: boolean;
  weights: {
    promptProcessing: number;
    generation: number;
  };
  baseline: ProfileBenchmarkCandidate | null;
  recommended: ProfileOptimizationCandidate | null;
  candidates: ProfileBenchmarkCandidate[];
}

export interface StoreModel {
  id: string;
  pipeline: string;
  runtime: string;
  modality: string;
  downloads: number;
  likes: number;
  private: boolean;
  gated: boolean | string;
  lastModified?: string;
  hasVision?: boolean;
  recommended?: boolean;
  trendingScore?: number;
  license?: string;
  format?: string;
  compatibleArtifacts?: number;
}

export interface StoreFile {
  repo: string;
  /** Why the gateway cannot run this artifact, when it says (decision layouts). */
  incompatibleReason?: string;
  revision: string;
  name: string;
  size: number;
  sha256: string;
  runtime: string;
  modality: string;
  capabilities: string[];
  format: string;
  quantization: string;
  compatible: boolean;
  estimatedRamMb: number;
  estimatedVramMb: number;
  artifactCount?: number;
  variant?: string;
}

export interface StoreDownload {
  id: number;
  repo: string;
  filename: string;
  modelName: string;
  runtime: string;
  modality: string;
  state: string;
  error: string;
  bytesDownloaded: number;
  bytesTotal: number;
  installedPath: string;
  artifactCount?: number;
}

export interface InstalledStoreModel {
  id?: string;
  name?: string;
  family?: string;
  runtime?: string;
  modality?: string;
  capabilities?: string[];
  path?: string;
  size?: number;
  sha256?: string;
  vramRequiredMb?: number;
  quantization?: string;
  artifactCount?: number;
  hasVision?: boolean;
  configured?: boolean;
  managed?: boolean;
}

export interface MediaJob {
  id: number;
  model: string;
  modality: string;
  progress: number;
  state: string;
  prompt: string;
  parameters: Record<string, string | number | boolean>;
  error: string;
  created_at_unix_ms: number;
  finished_at_unix_ms: number;
  outputs: MediaJobOutput[];
}

export interface MediaJobOutput {
  content_type: 'image/png' | 'audio/wav' | 'video/avi' | 'video/x-msvideo' | 'video/mp4';
  filename: string;
  bytes: number;
  url: string;
}

export interface VideoGenerationInput {
  model: string;
  prompt: string;
  negative_prompt: string;
  width: number;
  height: number;
  frames: number;
  fps: number;
  steps: number;
  seed: number;
  /** Public UI spelling; converted to the gateway snake_case field. */
  guidanceScale?: number;
  /** Backward-compatible wire spelling accepted from existing callers. */
  guidance_scale?: number;
}

export interface VideoGenerationResult {
  video: Blob;
  filename: string;
  jobId: number | null;
}

export interface ImageGenerationInput {
  model: string;
  prompt: string;
  size: string;
  n: number;
  /** Base64 data:image URLs. Present only for edits; the server accepts at most four. */
  reference_images?: string[];
}

export interface ImageGenerationResult {
  created: number;
  output_format: 'png';
  data: Array<{ b64_json: string }>;
  jobId: number | null;
}

export interface MusicGenerationInput {
  model: string;
  prompt: string;
  lyrics: string;
  duration: number;
  seed: number;
  steps: number;
  guidance_scale: number;
}

export interface MusicGenerationResult {
  audio: Blob;
  jobId: number | null;
  seed: number | null;
  durationSeconds: number | null;
}

type JsonObject = Record<string, unknown>;

function asObject(value: unknown): JsonObject {
  return value !== null && typeof value === 'object' && !Array.isArray(value)
    ? value as JsonObject
    : {};
}

function asBoolean(value: unknown): boolean | undefined {
  return typeof value === 'boolean' ? value : undefined;
}

function asString(value: unknown): string | undefined {
  return typeof value === 'string' ? value : undefined;
}

function asNumber(value: unknown): number | undefined {
  return typeof value === 'number' && Number.isFinite(value) && value >= 0 ? value : undefined;
}

function asStringArray(value: unknown): string[] | undefined {
  return Array.isArray(value) && value.every(item => typeof item === 'string')
    ? value
    : undefined;
}

function normalizeModel(value: unknown): ModelInfo | null {
  const entry = asObject(value);
  const id = asString(entry.id);
  if (!id) return null;

  const inferdeck = asObject(entry.inferdeck);
  const resources = asObject(inferdeck.resources);
  const residency = asObject(inferdeck.residency);
  const optimization = asObject(
    Object.keys(asObject(entry.optimization)).length
      ? entry.optimization
      : inferdeck.optimization,
  );
  const loaded = asBoolean(residency.loaded) ?? asBoolean(entry.loaded) ?? false;
  const configuredSlots = asNumber(entry.n_slots) ?? asNumber(resources.configured_slots) ?? 0;
  const actualSlots = asNumber(residency.slots);
  const normalized: ModelInfo = {
    id,
    family: asString(entry.family),
    runtime: asString(entry.runtime) ?? asString(inferdeck.runtime),
    runtime_available: asBoolean(entry.runtime_available) ?? asBoolean(inferdeck.runtime_available),
    personal_default: asBoolean(entry.personal_default),
    modality: asString(entry.modality) ?? asString(inferdeck.modality),
    device: asString(entry.device),
    compute: asString(entry.compute),
    capabilities: asStringArray(entry.capabilities) ?? asStringArray(inferdeck.capabilities),
    context_size: asNumber(entry.context_size) ?? 0,
    vram_required_mb: asNumber(entry.vram_required_mb) ?? asNumber(resources.vram_required_mb) ?? 0,
    n_slots: loaded && actualSlots !== undefined ? actualSlots : configuredSlots,
    concurrency_auto: asBoolean(entry.concurrency_auto) ?? asBoolean(residency.concurrency_auto),
    context_pool_capacity: asNumber(entry.context_pool_capacity) ?? asNumber(residency.context_pool_capacity),
    has_vision: asBoolean(entry.has_vision) ?? false,
    loaded,
    primary: asBoolean(residency.primary) ?? asBoolean(entry.primary),
    free_slots: asNumber(residency.free_slots) ?? asNumber(entry.free_slots),
    active_requests: asNumber(residency.active_requests) ?? asNumber(entry.active_requests),
    prompt_price_per_million: asNumber(entry.prompt_price_per_million),
    cached_prompt_price_per_million: asNumber(entry.cached_prompt_price_per_million),
    completion_price_per_million: asNumber(entry.completion_price_per_million),
    alias: asBoolean(entry.alias),
    alias_target: asString(entry.alias_target),
    required_context_size: asNumber(entry.required_context_size),
    required_capabilities: asStringArray(entry.required_capabilities),
  };
  const optimizationStatus = asString(optimization.status);
  if (optimizationStatus) {
    normalized.optimization = {
      status: optimizationStatus,
      measured_at: asString(optimization.measured_at),
      quality_passes: asNumber(optimization.quality_passes),
      quality_total: asNumber(optimization.quality_total),
      single_tokens_per_second: asNumber(optimization.single_tokens_per_second),
      parallel_tokens_per_second: asNumber(optimization.parallel_tokens_per_second),
      schedule_enabled: asBoolean(optimization.schedule_enabled),
      schedule_window_start: asString(optimization.schedule_window_start),
      schedule_window_end: asString(optimization.schedule_window_end),
    };
  }
  const resizing = asBoolean(residency.resizing) ?? asBoolean(entry.resizing);
  if (resizing !== undefined) {
    (normalized as ModelInfo & { resizing?: boolean }).resizing = resizing;
  }
  return normalized;
}

export function getStatus(signal?: AbortSignal): Promise<StatusPayload> {
  return getJson<StatusPayload>(`${CONTROL_API_BASE}/status`, 15_000, signal);
}

export function getDailyUsage(signal?: AbortSignal): Promise<{
  dailyTokenUsage: MonthlyUsageRow[];
  dailyTokenUsageAllTime: boolean;
}> {
  return getJson(`${CONTROL_API_BASE}/usage/daily`, 15_000, signal);
}

export async function getModels(signal?: AbortSignal): Promise<ModelInfo[]> {
  const body = await getJson<{ models?: unknown }>(`${CONTROL_API_BASE}/models`, 15_000, signal);
  if (!Array.isArray(body.models)) return [];
  return body.models
    .map(normalizeModel)
    .filter((model): model is ModelInfo => model !== null);
}

export async function getJobs(limit = 100, signal?: AbortSignal): Promise<JobRecord[]> {
  const body = await getJson<{ jobs: JobRecord[] }>(`${CONTROL_API_BASE}/jobs?limit=${limit}`, 15_000, signal);
  return Array.isArray(body.jobs) ? body.jobs : [];
}

export async function getSwapHistory(): Promise<SwapHistoryRow[]> {
  const body = await getJson<{ swaps: SwapHistoryRow[] }>(`${CONTROL_API_BASE}/stats/history`);
  return Array.isArray(body.swaps) ? body.swaps : [];
}

export async function getLogs(limit = 250): Promise<string[]> {
  const body = await getJson<{ logs: Array<{ message: string }> }>(`${CONTROL_API_BASE}/logs?limit=${limit}`);
  return Array.isArray(body.logs) ? body.logs.map(line => line.message) : [];
}

export async function getPricing(): Promise<PricingEntry[]> {
  const body = await getJson<PricingEntry[]>(`${CONTROL_API_BASE}/pricing`);
  return Array.isArray(body) ? body : [];
}

export function getHealth(): Promise<HealthPayload> {
  return getJson<HealthPayload>(`${CONTROL_API_BASE}/health`);
}

export interface ModelAliasRecord {
  name: string;
  target: string;
  requiredContextSize: number;
  requiredCapabilities: string[];
}

export interface ModelAliasDocument {
  aliases: ModelAliasRecord[];
  revision: string;
}

export async function getModelAliases(): Promise<ModelAliasDocument> {
  const body = await getJson<{ aliases?: ModelAliasRecord[]; revision?: string }>(`${CONTROL_API_BASE}/model-aliases`);
  return { aliases: Array.isArray(body.aliases) ? body.aliases : [], revision: body.revision ?? '' };
}

export function saveModelAlias(name: string, target: string, revision: string): Promise<ModelAliasRecord & { revision: string }> {
  return putJson<ModelAliasRecord & { revision: string }>(`${CONTROL_API_BASE}/model-aliases/${encodeURIComponent(name)}`, { target, revision });
}

export function deleteModelAlias(name: string, revision: string): Promise<{ ok: boolean; revision: string }> {
  return deleteJson(`${CONTROL_API_BASE}/model-aliases/${encodeURIComponent(name)}`, 30_000, { 'If-Match': revision });
}

export function getConfig(): Promise<ConfigDocument> {
  return getJson<ConfigDocument>(`${CONTROL_API_BASE}/config`);
}

export function getApiSettings(): Promise<ApiSettingsDocument> {
  return getJson<ApiSettingsDocument>(CONTROL_API_BASE + '/api-settings');
}

export function saveApiSettings(
  allowPublicTraffic: boolean,
  revision: string,
): Promise<ApiSettingsApplyResult> {
  return putJson<ApiSettingsApplyResult>(CONTROL_API_BASE + '/api-settings', {
    allowPublicTraffic,
    revision,
  });
}

export async function getApiKeys(): Promise<ApiKeyRecord[]> {
  const body = await getJson<{ apiKeys?: ApiKeyRecord[] }>(
    CONTROL_API_BASE + '/api-keys',
  );
  return Array.isArray(body.apiKeys) ? body.apiKeys : [];
}

export function createApiKey(
  name: string,
  priority: number,
): Promise<CreatedApiKey> {
  return postJson<CreatedApiKey>(CONTROL_API_BASE + '/api-keys', {
    name,
    priority,
  });
}

export function updateApiKey(
  id: string,
  name: string,
  priority: number,
): Promise<ApiKeyRecord> {
  return patchJson<ApiKeyRecord>(
    CONTROL_API_BASE + '/api-keys/' + encodeURIComponent(id),
    { name, priority },
  );
}

export function revokeApiKey(id: string): Promise<Record<string, never>> {
  return deleteJson<Record<string, never>>(
    CONTROL_API_BASE + '/api-keys/' + encodeURIComponent(id),
  );
}

export function saveConfig(yaml: string, revision: string): Promise<ConfigDocument & { ok: boolean }> {
  return putJson<ConfigDocument & { ok: boolean }>(`${CONTROL_API_BASE}/config`, { yaml, revision });
}

export function saveActiveConfig(yaml: string, revision: string): Promise<ConfigApplyResult> {
  return putJson<ConfigApplyResult>(`${CONTROL_API_BASE}/config/active`, { yaml, revision });
}

/** The document as it stands once a save is accepted, so a failed reload wait cannot leave a stale revision behind. */
export function savedConfig(config: ConfigDocument, yaml: string, revision: string): ConfigDocument {
  return { ...config, activeYaml: yaml, activeRevision: revision, hasActiveProfile: true };
}

export function optimizeProfile(input: ProfileOptimizationInput): Promise<ProfileOptimizationResult> {
  return postJson<ProfileOptimizationResult>(`${CONTROL_API_BASE}/optimize/profile`, input);
}

export function startProfileBenchmark(
  input: ProfileOptimizationInput & { candidateLimit?: number },
): Promise<ProfileBenchmarkSnapshot> {
  return postJson<ProfileBenchmarkSnapshot>(`${CONTROL_API_BASE}/optimize/benchmark`, input);
}

export function getProfileBenchmark(signal?: AbortSignal): Promise<ProfileBenchmarkSnapshot> {
  return getJson<ProfileBenchmarkSnapshot>(`${CONTROL_API_BASE}/optimize/benchmark`, 15_000, signal);
}

export function cancelProfileBenchmark(): Promise<ProfileBenchmarkSnapshot> {
  return postJson<ProfileBenchmarkSnapshot>(`${CONTROL_API_BASE}/optimize/benchmark/cancel`, {});
}

export interface ScheduledOptimizationRecord {
  model: string;
  enabled: boolean;
  windowStart: string;
  windowEnd: string;
  nextRunUnixMs: number;
  lastStartedUnixMs: number;
  lastFinishedUnixMs: number;
  lastOutcome: string;
  lastMessage: string;
}

export function getOptimizationSchedule(): Promise<{ timezone: string; schedules: ScheduledOptimizationRecord[] }> {
  return getJson(`${CONTROL_API_BASE}/optimize/schedule`);
}

export function resetActiveConfig(revision: string): Promise<{ ok: boolean; removed: boolean; restartRequired: boolean; applyScheduled: boolean }> {
  return deleteJson(`${CONTROL_API_BASE}/config/active`, 30_000, { 'If-Match': revision });
}

const delay = (milliseconds: number) =>
  new Promise<void>(resolve => globalThis.setTimeout(resolve, milliseconds));

class ConfigFallbackError extends Error {}

async function waitForConfig(
  predicate: (config: ConfigDocument) => boolean,
  description: string,
  timeoutMs: number,
  pollMs: number,
): Promise<ConfigDocument> {
  const deadline = Date.now() + timeoutMs;
  let lastFailure = 'InferDeck has not returned yet.';
  while (Date.now() < deadline) {
    try {
      const config = await getJson<ConfigDocument>(`${CONTROL_API_BASE}/config`, Math.min(3_000, timeoutMs));
      if (config.fallbackReason) {
        throw new ConfigFallbackError(`InferDeck rejected the saved profile: ${config.fallbackReason}`);
      }
      if (predicate(config)) return config;
      lastFailure = 'InferDeck returned, but the requested profile is not active yet.';
    } catch (error) {
      if (error instanceof ConfigFallbackError) throw error;
      lastFailure = error instanceof Error ? error.message : String(error);
    }
    await delay(pollMs);
  }
  throw new Error(`Timed out waiting for ${description}. ${lastFailure}`);
}

export function waitForActiveConfig(
  revision: string,
  timeoutMs = 180_000,
  pollMs = 750,
): Promise<ConfigDocument> {
  return waitForConfig(
    config => config.usingActiveProfile &&
      config.activeRevision === revision &&
      config.runningRevision === revision,
    'InferDeck to apply the active profile',
    timeoutMs,
    pollMs,
  );
}

export function waitForStableConfig(
  timeoutMs = 180_000,
  pollMs = 750,
): Promise<ConfigDocument> {
  return waitForConfig(
    config => !config.hasActiveProfile &&
      !config.usingActiveProfile &&
      config.runningRevision === config.revision,
    'InferDeck to restore the stable profile',
    timeoutMs,
    pollMs,
  );
}

export async function searchStore(
  query: string,
  runtime = '',
  modality = '',
  limit = 50,
  sort: 'trending' | 'downloads' | 'likes' | 'recent' = 'trending',
  includeGated = false,
): Promise<StoreModel[]> {
  const params = new URLSearchParams({ q: query, limit: String(limit) });
  if (runtime) params.set('runtime', runtime);
  if (modality) params.set('modality', modality);
  params.set('sort', sort);
  params.set('includeGated', String(includeGated));
  const body = await getJson<{ models: StoreModel[] }>(`${CONTROL_API_BASE}/model-store/search?${params}`);
  return body.models;
}

export async function inspectStoreModel(repo: string): Promise<StoreFile[]> {
  const body = await getJson<{ files: StoreFile[] }>(`${CONTROL_API_BASE}/model-store/inspect?repo=${encodeURIComponent(repo)}`);
  return body.files;
}

export function installStoreModel(file: StoreFile, modelName: string): Promise<{ id: number; state: string }> {
  return postJson<{ id: number; state: string }>(`${CONTROL_API_BASE}/model-store/downloads`, {
    repo: file.repo, filename: file.name, runtime: file.runtime, modality: file.modality, modelName,
  });
}

export async function getStoreActivity(signal?: AbortSignal): Promise<{
  downloads: StoreDownload[];
  installed: Record<string, InstalledStoreModel>;
  library: InstalledStoreModel[];
}> {
  return getJson(`${CONTROL_API_BASE}/model-store/downloads`, 15_000, signal);
}

export function controlStoreDownload(id: number, action: 'cancel' | 'resume'): Promise<{ ok: boolean }> {
  return postJson<{ ok: boolean }>(`${CONTROL_API_BASE}/model-store/downloads/${id}/${action}`);
}

export function removeStoreModel(model: string): Promise<{ ok: boolean }> {
  return postJson<{ ok: boolean }>(`${CONTROL_API_BASE}/model-store/remove`, { model });
}

export async function unregisterConfiguredModel(model: string): Promise<{
  ok: boolean;
  filesDeleted: boolean;
  restartRequired: boolean;
}> {
  const config = await getConfig();
  return postJson(`${CONTROL_API_BASE}/model-store/unregister`, {
    model,
    revision: config.activeRevision,
  });
}

/** Copies a Model Store install into the active configuration; `settings` are merged into its entry. */
export function configureStoreModel(model: string, revision: string, settings?: Record<string, unknown>): Promise<{ ok: boolean; activeRevision: string }> {
  return postJson(`${CONTROL_API_BASE}/model-store/configure`, { model, revision, settings });
}

export async function getMediaJobs(signal?: AbortSignal): Promise<MediaJob[]> {
  const body = await getJson<{ jobs: MediaJob[] }>(`${CONTROL_API_BASE}/media/jobs`, 15_000, signal);
  return Array.isArray(body.jobs) ? body.jobs : [];
}

export function cancelMediaJob(id: number): Promise<{ ok: boolean }> {
  return postJson<{ ok: boolean }>(`${CONTROL_API_BASE}/media/jobs/${id}/cancel`);
}

function mediaSignal(signal?: AbortSignal): AbortSignal {
  return signal ?? AbortSignal.timeout(30 * 60 * 1000);
}

function responseInteger(value: string | null): number | null {
  if (value == null || value.trim() === '') return null;
  const parsed = Number(value);
  return Number.isSafeInteger(parsed) && parsed >= 0 ? parsed : null;
}

function responseNumber(value: string | null): number | null {
  if (value == null || value.trim() === '') return null;
  const parsed = Number(value);
  return Number.isFinite(parsed) ? parsed : null;
}

export async function generateImages(
  input: ImageGenerationInput,
  signal?: AbortSignal,
): Promise<ImageGenerationResult> {
  const path = `${CONTROL_API_BASE}/media/images/generations`;
  const response = await fetch(`${API_BASE}${path}`, {
    method: 'POST',
    signal: mediaSignal(signal),
    headers: { Accept: 'application/json', 'Content-Type': 'application/json' },
    body: JSON.stringify(input),
  });
  if (!response.ok) throw apiError(path, response.status, await readJson(response));
  const payload = await readJson(response) as Omit<ImageGenerationResult, 'jobId'>;
  if (!Array.isArray(payload.data) || payload.output_format !== 'png') {
    throw new Error('InferDeck returned an invalid image generation response');
  }
  return {
    ...payload,
    jobId: responseInteger(response.headers.get('X-InferDeck-Job-Id')),
  };
}

export async function generateMusic(
  input: MusicGenerationInput,
  signal?: AbortSignal,
): Promise<MusicGenerationResult> {
  const path = `${CONTROL_API_BASE}/media/audio/generations`;
  const response = await fetch(`${API_BASE}${path}`, {
    method: 'POST',
    signal: mediaSignal(signal),
    headers: { Accept: 'audio/wav, application/json', 'Content-Type': 'application/json' },
    body: JSON.stringify(input),
  });
  if (!response.ok) throw apiError(path, response.status, await readJson(response));
  const audio = await response.blob();
  if (audio.size === 0 || !audio.type.startsWith('audio/')) {
    throw new Error('InferDeck returned an invalid music generation response');
  }
  return {
    audio,
    jobId: responseInteger(response.headers.get('X-InferDeck-Job-Id')),
    seed: responseInteger(response.headers.get('X-InferDeck-Seed')),
    durationSeconds: responseNumber(
      response.headers.get('X-InferDeck-Audio-Duration-Seconds'),
    ),
  };
}

export async function generateVideo(
  input: VideoGenerationInput,
  signal?: AbortSignal,
): Promise<VideoGenerationResult> {
  const path = `${CONTROL_API_BASE}/media/video/generations`;
  const payload = {
    model: input.model,
    prompt: input.prompt,
    negative_prompt: input.negative_prompt,
    width: input.width,
    height: input.height,
    frames: input.frames,
    fps: input.fps,
    steps: input.steps,
    seed: input.seed,
    guidance_scale: input.guidance_scale ?? input.guidanceScale,
  };
  const response = await fetch(`${API_BASE}${path}`, {
    method: 'POST',
    signal: mediaSignal(signal),
    headers: { Accept: 'video/mp4, video/x-msvideo, video/avi, application/octet-stream, application/json', 'Content-Type': 'application/json' },
    body: JSON.stringify(payload),
  });
  if (!response.ok) throw apiError(path, response.status, await readJson(response));
  const video = await response.blob();
  if (video.size === 0 || (video.type && video.type !== 'video/mp4' && video.type !== 'video/x-msvideo' && video.type !== 'video/avi' && video.type !== 'application/octet-stream')) {
    throw new Error('InferDeck returned an invalid video generation response');
  }
  return {
    video,
    filename: response.headers.get('Content-Disposition')?.match(/filename="?([^";]+)"?/)?.[1] ?? (/avi|msvideo/.test(video.type) ? 'inferdeck-video.avi' : 'inferdeck-video.mp4'),
    jobId: responseInteger(response.headers.get('X-InferDeck-Job-Id')),
  };
}
export type DecisionQuestion =
  | { type: 'predicate'; name?: string; instructions: string }
  | { type: 'choice'; name?: string; instructions: string; choices: Array<{ value: string; description?: string }> }
  | { type: 'score'; name?: string; instructions: string; levels: Array<{ label: string; description?: string }> };

export type DecisionAnswer =
  | { type: 'predicate'; name: string | null; probability: number }
  | { type: 'choice'; name: string | null; choice: string | boolean; confidence: number; probabilities: Array<{ value: string | boolean; probability: number }> }
  | { type: 'score'; name: string | null; score: number; confidence: number; probabilities: Array<{ value: number; label: string; probability: number }> };

export interface DecisionResponse {
  model: string;
  answers: DecisionAnswer[];
  usage: { input_tokens: number; total_tokens: number };
}

/** Posts to the dashboard mirror of POST /v1/decisions (control principal, same handler). */
export async function decide(
  input: { model: string; input: string; questions: DecisionQuestion[] },
  signal?: AbortSignal,
): Promise<DecisionResponse> {
  const path = `${CONTROL_API_BASE}/media/decisions`;
  const response = await fetch(`${API_BASE}${path}`, {
    method: 'POST',
    signal: mediaSignal(signal),
    headers: { Accept: 'application/json', 'Content-Type': 'application/json' },
    body: JSON.stringify(input),
  });
  if (!response.ok) throw apiError(path, response.status, await readJson(response));
  const payload = await readJson(response) as DecisionResponse;
  if (!Array.isArray(payload.answers) || payload.answers.length !== input.questions.length) {
    throw new Error('InferDeck returned an invalid decision response');
  }
  return payload;
}

export function mediaOutputUrl(output: MediaJobOutput): string {
  return `${API_BASE}${output.url}`;
}

export function swapTo(model: string): Promise<{ status: string }> {
  return postJson<{ status: string }>(`${CONTROL_API_BASE}/swap/to/${encodeURIComponent(model)}`);
}

export function cancelSwap(): Promise<{ status: string }> {
  return postJson<{ status: string }>(`${CONTROL_API_BASE}/swap/cancel`);
}

export function unloadModel(model?: string): Promise<{ ok: boolean }> {
  return postJson<{ ok: boolean }>(`${CONTROL_API_BASE}/models/unload`, model ? { model } : undefined);
}

export function eventStreamUrl(): string {
  return `${API_BASE}${CONTROL_API_BASE}/events/stream`;
}

export interface StorageFile { path: string; size: number; location: 'local' | 'nas'; movable: boolean }
export interface StorageModel { name: string; state: 'local' | 'moving' | 'offloaded'; movableBytes: number; files: StorageFile[]; sharedWith: string[]; loaded: boolean; isDefault: boolean; blockedReason: string; requests30d: number; lastUsedUnixMs: number }
export interface StorageTransfer { id: number; kind: 'offload' | 'restore'; models: string[]; state: string; error: string; bytesDone: number; bytesTotal: number; bytesPerSecond: number | null; secondsLeft: number | null }
export interface StorageDocument { root: string; username: string; enabled: boolean; reachable: boolean; remoteFreeBytes: number | null; bytesPerSecond: number | null; drives: Array<{ drive: string; freeBytes: number }>; models: StorageModel[]; transfers: StorageTransfer[] }
export const getStorage = () => getJson<StorageDocument>(`${CONTROL_API_BASE}/model-store/storage`);
export const offloadModels = (models: string[]) => postJson<{ id: number }>(`${CONTROL_API_BASE}/model-store/offload`, { models });
export const restoreModels = (models: string[]) => postJson<{ id: number }>(`${CONTROL_API_BASE}/model-store/restore`, { models });
export const cancelTransfer = (id: number) => postJson<{ ok: boolean }>(`${CONTROL_API_BASE}/model-store/transfers/${id}/cancel`);
/** Tests the folder with a small file and saves it. An empty root turns the NAS off. */
export const setNasFolder = (folder: { root: string; username?: string; password?: string }) => postJson<{ ok: boolean }>(`${CONTROL_API_BASE}/model-store/nas`, folder, 90_000);
export interface Voice { id: string; name: string; created_at: number }
export interface VoiceModel { name: string; voice: string; cloning: boolean }
export const getVoices = () => getJson<{ data: Voice[]; models: VoiceModel[] }>(`${CONTROL_API_BASE}/voices`);
export const deleteVoice = (id: string) => deleteJson<{ deleted: boolean }>(`${CONTROL_API_BASE}/voices/${encodeURIComponent(id)}`);

/** The gateway only accepts this exact statement, so it is also the text people agree to. */
export const VOICE_CONSENT = "I own this voice or have its owner's permission to create a synthetic copy of it.";
export async function createVoice(input: { model: string; name: string; clip: Blob; fileName: string }): Promise<Voice> {
  const path = `${CONTROL_API_BASE}/voices`;
  const body = new FormData();
  body.set('model', input.model);
  body.set('name', input.name);
  body.set('consent', VOICE_CONSENT);
  body.set('audio_sample', input.clip, input.fileName);
  const response = await fetch(`${API_BASE}${path}`, { method: 'POST', signal: AbortSignal.timeout(120_000), headers: { Accept: 'application/json' }, body });
  const payload = await readJson(response);
  if (!response.ok) throw apiError(path, response.status, payload);
  return payload as Voice;
}

/** Speaks a sentence through the dashboard mirror of POST /v1/audio/speech. */
export async function speak(input: { model: string; input: string; voice?: string }, signal?: AbortSignal): Promise<Blob> {
  const path = `${CONTROL_API_BASE}/media/speech`;
  const response = await fetch(`${API_BASE}${path}`, {
    method: 'POST', signal: mediaSignal(signal),
    headers: { Accept: 'audio/wav, application/json', 'Content-Type': 'application/json' },
    body: JSON.stringify({ ...input, response_format: 'wav' }),
  });
  if (!response.ok) throw apiError(path, response.status, await readJson(response));
  return response.blob();
}

/** What each loaded model holds in graphics memory, and on which card. */
export interface Residency { name: string; compute: string; estimated_vram_mb: number; gpu: string }
export const getResidency = async () => (await getJson<{ residency?: Residency[] }>(`${CONTROL_API_BASE}/swap/status`)).residency ?? [];
