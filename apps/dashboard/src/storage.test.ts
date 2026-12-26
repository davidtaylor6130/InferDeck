import { describe, expect, it } from 'vitest';
import type { StorageDocument, StorageModel } from './api';
import { encodeWav } from './recorder';
import { functionLosses, guardLoss, movePlan, transferText, withPartners } from './storage';
import type { ModelInfo } from './types';

const model = (id: string, modality: string, extra: Partial<ModelInfo> = {}) => ({ id, modality, loaded: false, context_size: 0, vram_required_mb: 0, n_slots: 1, has_vision: false, ...extra }) as ModelInfo;
const stored = (name: string, files: Array<[string, number]>, extra: Partial<StorageModel> = {}): StorageModel => ({
  name, state: 'local', movableBytes: 0, files: files.map(([path, size]) => ({ path, size, location: 'local', movable: true })),
  sharedWith: [], loaded: false, isDefault: false, blockedReason: '', requests30d: 0, lastUsedUnixMs: 0, ...extra,
});
const document = (models: StorageModel[]): StorageDocument => ({ root: '', username: '', enabled: false, reachable: false, remoteFreeBytes: null, bytesPerSecond: null, drives: [], models, transfers: [] });

describe('moving models', () => {
  const storage = document([
    stored('chat-a', [['C:\\a.gguf', 10]]),
    stored('chat-b', [['F:\\b.gguf', 20]], { state: 'offloaded' }),
    stored('ltx', [['C:\\ltx.gguf', 30], ['C:\\shared.gguf', 5]], { sharedWith: ['image'] }),
    stored('image', [['C:\\shared.gguf', 5]], { sharedWith: ['ltx'] }),
  ]);
  const models = [model('chat-a', 'text'), model('chat-b', 'text'), model('assistant', 'text', { alias: true }), model('ltx', 'video'), model('image', 'image'), model('image-2', 'image')];

  it('warns about a function whose last model on this PC would leave', () => {
    expect(functionLosses(['chat-a'], models, storage)).toEqual([{ label: 'chat', models: ['chat-a'] }]);
    expect(functionLosses(['ltx', 'image'], models, storage).map(loss => loss.label)).toEqual(['video generation']);
    expect(functionLosses(['image'], models, storage)).toEqual([]);
  });

  it('asks for a tick once and still warns at the end', () => {
    const losses = functionLosses(['ltx'], models, storage);
    expect(guardLoss({ title: 'Move?', confirmLabel: 'Move' }, losses, 'you bring it back').acknowledge).toContain('video generation');
    const last = guardLoss({ title: 'Move?', confirmLabel: 'Move' }, losses, 'you bring it back', true);
    expect(last.acknowledge).toBeUndefined();
    expect(last.warning).toHaveLength(1);
  });

  it('counts a shared file only when every model that uses it goes', () => {
    expect(movePlan(['ltx'], storage)).toEqual({ bytes: 30, byDrive: { 'C:': 30 } });
    expect(movePlan(['ltx', 'image'], storage).bytes).toBe(35);
    expect(withPartners('image', storage)).toEqual(['image', 'ltx']);
    expect(withPartners('ltx', storage)).toEqual(['ltx']);
  });

  it('says why a paused copy waits', () => {
    expect(transferText({ id: 1, kind: 'offload', models: ['ltx'], state: 'waiting', error: 'the NAS folder is not reachable', bytesDone: 2048, bytesTotal: 8192, bytesPerSecond: null, secondsLeft: null })).toContain('the NAS folder is not reachable. It carries on by itself');
  });
});

it('records a WAV the gateway can read', async () => {
  const view = new DataView(await encodeWav(new Float32Array([0, 1, -2]), 16_000).arrayBuffer());
  expect(view.byteLength).toBe(50);
  expect(view.getUint32(24, true)).toBe(16_000);
  expect([view.getInt16(44, true), view.getInt16(46, true), view.getInt16(48, true)]).toEqual([0, 32767, -32767]);
});
