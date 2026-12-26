import React, { useCallback, useEffect, useMemo, useState } from 'react';
import { CloudArrowUpIcon } from '@heroicons/react/20/solid';
import { cancelTransfer, getStorage, offloadModels, restoreModels, type StorageDocument, type StorageModel, type StorageTransfer } from './api';
import { useFeedback, type ConfirmOptions } from './components/Feedback';
import { IconAction } from './components/IconAction';
import { Button, Notice, ProgressBar } from './components/ui';
import { useGateway } from './gateway';
import type { ModelInfo } from './types';
import { formatBytes } from './utils';

const FUNCTIONS: Record<string, string> = {
  audio_transcription: 'speech to text', audio_speech: 'text to speech', image: 'image generation',
  audio_generation: 'music generation', video: 'video generation', video_generation: 'video generation',
  decision: 'decisions', embedding: 'embeddings',
};
const functionOf = (model: Pick<ModelInfo, 'modality'>) => FUNCTIONS[model.modality ?? ''] ?? 'chat';
/** "decisions" the function, but "decision model" and "decision requests". */
const kindOf = (label: string) => label === 'decisions' || label === 'embeddings' ? label.slice(0, -1) : label;
const capitalise = (text: string) => text.charAt(0).toUpperCase() + text.slice(1);
const joined = (items: string[]) => items.length < 2 ? items.join('') : `${items.slice(0, -1).join(', ')} and ${items[items.length - 1]}`;
const ACTIVE = new Set(['queued', 'running', 'waiting']);

export interface FunctionLoss { label: string; models: string[] }

/** The functions that stop working when `names` leave this PC, because no other local model provides them. */
export function functionLosses(names: string[], models: ModelInfo[], storage: StorageDocument | null): FunctionLoss[] {
  const away = new Set(storage?.models.filter(entry => entry.state === 'offloaded').map(entry => entry.name));
  const local = new Map<string, string[]>();
  for (const model of models) {
    if (model.alias || model.runtime_available === false || away.has(model.id)) continue;
    local.set(functionOf(model), [...(local.get(functionOf(model)) ?? []), model.id]);
  }
  return [...local].filter(([, ids]) => ids.every(id => names.includes(id))).map(([label, ids]) => ({ label, models: ids }));
}

/** Adds the "this turns a function off" warning to a confirmation when the last model of a kind is about to go. */
export function guardLoss(options: ConfirmOptions & { lossLabel?: string }, losses: FunctionLoss[], until: string, acknowledged = false): ConfirmOptions {
  if (!losses.length) return options;
  const labels = joined(losses.map(loss => loss.label));
  return {
    ...options,
    title: `This turns off ${labels}`,
    destructive: true,
    warning: losses.map(loss => `${joined(loss.models)} ${loss.models.length === 1 ? 'is the only' : 'are the only'} ${kindOf(loss.label)} model${loss.models.length === 1 ? '' : 's'} on this PC. ${capitalise(kindOf(loss.label))} requests fail until ${until}.`),
    acknowledge: acknowledged ? undefined : `I understand ${labels} will stop working`,
    confirmLabel: options.lossLabel ?? options.confirmLabel,
  };
}

/** The files that really move: a file stays while any model outside the selection still uses it. */
export function movePlan(names: string[], storage: StorageDocument): { bytes: number; byDrive: Record<string, number> } {
  const users = new Map<string, string[]>();
  for (const model of storage.models) if (model.state !== 'offloaded') for (const file of model.files) users.set(file.path, [...(users.get(file.path) ?? []), model.name]);
  const plan = { bytes: 0, byDrive: {} as Record<string, number> };
  const seen = new Set<string>();
  for (const model of storage.models) {
    if (!names.includes(model.name)) continue;
    for (const file of model.files) {
      if (seen.has(file.path) || file.location !== 'local' || !(users.get(file.path) ?? []).every(name => names.includes(name))) continue;
      seen.add(file.path);
      const drive = file.path.slice(0, 2).toUpperCase();
      plan.bytes += file.size;
      plan.byDrive[drive] = (plan.byDrive[drive] ?? 0) + file.size;
    }
  }
  return plan;
}

/** Selecting a model also selects the ones it cannot move without. */
export function withPartners(name: string, storage: StorageDocument): string[] {
  const model = storage.models.find(entry => entry.name === name);
  return model && model.sharedWith.length > 0 && movePlan([name], storage).bytes === 0 ? [name, ...model.sharedWith] : [name];
}

/** Models that only move together count as used when either of them is. */
export function groupUsage(names: string[], storage: StorageDocument): StorageModel {
  const group = storage.models.filter(model => names.includes(model.name));
  return { ...group[0], requests30d: group.reduce((sum, model) => sum + model.requests30d, 0), lastUsedUnixMs: Math.max(...group.map(model => model.lastUsedUnixMs)) };
}

export function lastUsed(model: StorageModel): string {
  if (model.requests30d) return `${model.requests30d.toLocaleString()} request${model.requests30d === 1 ? '' : 's'} in 30 days`;
  return model.lastUsedUnixMs ? `Not used since ${new Date(model.lastUsedUnixMs).toLocaleDateString('en-GB', { day: 'numeric', month: 'short' })}` : 'Never used';
}

export function duration(seconds: number): string {
  const minutes = Math.max(1, Math.round(seconds / 60));
  return minutes < 60 ? `about ${minutes} min` : `about ${Math.floor(minutes / 60)} h ${minutes % 60} min`;
}

export function useStorage() {
  const { models } = useGateway();
  const { confirm, toast } = useFeedback();
  const [storage, setStorage] = useState<StorageDocument | null>(null);
  const [error, setError] = useState('');
  const [selected, setSelected] = useState<string[]>([]);
  const refresh = useCallback(async () => {
    try { setStorage(await getStorage()); setError(''); } catch (reason) { setError(reason instanceof Error ? reason.message : String(reason)); }
  }, []);
  const active = storage?.transfers.some(transfer => ACTIVE.has(transfer.state)) ?? false;
  useEffect(() => {
    void refresh();
    const timer = setInterval(() => { void refresh(); }, active ? 1000 : 15_000);
    return () => clearInterval(timer);
  }, [refresh, active]);

  const speed = storage?.bytesPerSecond;
  const untilBack = (names: string[]) => `you bring ${names.length === 1 ? 'it' : 'one'} back${speed && storage ? `, which takes ${duration(movePlan(names, storage).bytes * 2 / speed)}` : ''}`;
  /** Turning a function off is confirmed when the model is chosen, not only at the end. */
  const toggle = async (name: string) => {
    if (!storage) return;
    const group = withPartners(name, storage);
    if (selected.includes(name)) return setSelected(selected.filter(item => !group.includes(item)));
    const next = [...new Set([...selected, ...group])];
    const before = functionLosses(selected, models, storage).map(loss => loss.label);
    const losses = functionLosses(next, models, storage).filter(loss => !before.includes(loss.label));
    if (losses.length && !await confirm(guardLoss({ title: '', confirmLabel: 'Select it' }, losses, untilBack(losses.flatMap(loss => loss.models))))) return;
    setSelected(next);
  };
  const run = async (action: () => Promise<unknown>, done: string) => {
    try { await action(); toast(done, { tone: 'info' }); setSelected([]); } catch (reason) { toast('That did not work', { tone: 'critical', detail: reason instanceof Error ? reason.message : String(reason) }); }
    await refresh();
  };
  const losses = useMemo(() => functionLosses(selected, models, storage), [selected, models, storage]);
  const move = async (names = selected) => {
    if (!storage) return;
    if (!storage.enabled) {
      const setUp = await confirm({ title: 'Choose a NAS folder first', detail: 'InferDeck does not know where to move models yet.', confirmLabel: 'Set the folder' });
      if (setUp) {
        if (window.location.hash !== '#storage') window.location.hash = '#storage';
        setTimeout(() => document.getElementById('nas-folder')?.focus(), 350);
      }
      return;
    }
    const plan = movePlan(names, storage);
    const notes = [
      names.some(name => storage.models.find(model => model.name === name)?.loaded) ? 'Loaded models keep working until their copy is ready, then they are unloaded.' : '',
      names.some(name => storage.models.find(model => model.name === name)?.isDefault) ? 'This includes a default model, so requests that name no model have to wait until it is back.' : '',
    ].filter(Boolean).join(' ');
    const ok = await confirm(guardLoss({
      title: `Move ${names.length === 1 ? names[0] : `${names.length} models`} to the NAS?`,
      detail: `${formatBytes(plan.bytes)}${speed ? `, ${duration(plan.bytes * 2 / speed)}` : ''}. Each copy is checked before the file on this PC is deleted. After that, the NAS has the only copy.${notes ? ` ${notes}` : ''}`,
      confirmLabel: 'Move to NAS', lossLabel: 'Turn off and move',
    }, functionLosses(names, models, storage), untilBack(names), names === selected));
    if (ok) await run(() => offloadModels(names), 'Move started');
  };
  const moveOne = async (name: string) => { if (storage) await move(withPartners(name, storage)); };
  return {
    storage, error, refresh, selected, toggle, losses, move, moveOne, select: setSelected,
    bringBack: (name: string) => run(() => restoreModels([name]), `Bringing back ${name}`),
    cancel: (id: number) => run(() => cancelTransfer(id), 'Cancelled'),
  };
}
export type StorageState = ReturnType<typeof useStorage>;

export const NasNotice: React.FC<{ state: StorageState }> = ({ state }) => {
  const { storage, error, refresh } = state;
  if (error) return <Notice tone="critical" role="alert">Storage details are unavailable: {error}</Notice>;
  if (!storage?.enabled || storage.reachable) return null;
  const away = storage.models.filter(model => model.state === 'offloaded').length;
  return (
    <Notice tone="critical" role="alert">
      Cannot reach <span className="font-mono">{storage.root}</span>. Models on this PC work as normal.
      {away > 0 && ` ${away} model${away === 1 ? '' : 's'} on the NAS cannot come back until it answers.`} Copies carry on by themselves when it is back.{' '}
      <button type="button" className="font-medium underline" onClick={() => { void refresh(); }}>Try now</button>
    </Notice>
  );
};

export const Transfers: React.FC<{ state: StorageState }> = ({ state }) => {
  const rows = (state.storage?.transfers ?? []).filter(transfer => ACTIVE.has(transfer.state) || transfer.state === 'failed');
  if (!rows.length) return null;
  return (
    <section aria-label="Transfers" className="divide-y divide-border-slate rounded-lg border border-border-slate bg-panel-slate shadow-card">
      {rows.map(transfer => <TransferRow key={transfer.id} transfer={transfer} onCancel={() => { void state.cancel(transfer.id); }} />)}
    </section>
  );
};

export function transferText(transfer: StorageTransfer): string {
  if (transfer.state === 'queued') return 'Waiting for the copy before it';
  if (transfer.state === 'failed') return transfer.error;
  // Every byte is counted twice: once copied, once read back to check it.
  const amount = `${formatBytes(transfer.bytesDone / 2)} of ${formatBytes(transfer.bytesTotal / 2)}`;
  if (transfer.state === 'waiting') return `Paused at ${amount}, ${transfer.error}. It carries on by itself`;
  return `Copying and checking, ${amount}${transfer.bytesPerSecond ? `, ${formatBytes(transfer.bytesPerSecond / 2)}/s` : ''}${transfer.secondsLeft ? `, ${duration(transfer.secondsLeft)} left` : ''}`;
}

const TransferRow: React.FC<{ transfer: StorageTransfer; onCancel: () => void }> = ({ transfer, onCancel }) => {
  const failed = transfer.state === 'failed';
  return (
    <div className="px-3 py-3">
      <div className="flex items-center gap-x-4">
        <div className="min-w-0 flex-1">
          <p className="truncate text-sm text-text-primary"><span className="font-mono">{transfer.models.join(', ')}</span> {transfer.kind === 'offload' ? 'to the NAS' : 'back to this PC'}</p>
          <p className={`tabular mt-0.5 text-xs ${failed ? 'text-danger-rose' : transfer.state === 'waiting' ? 'text-warning-amber' : 'text-text-muted'}`}>{transferText(transfer)}</p>
        </div>
        {!failed && <IconAction icon="cancel" label={transfer.kind === 'offload' ? 'Cancel and keep it on this PC' : 'Cancel and keep it on the NAS'} onClick={onCancel} />}
      </div>
      {!failed && <div className="mt-2.5"><ProgressBar percent={transfer.bytesTotal ? transfer.bytesDone / transfer.bytesTotal * 100 : 0} tone={transfer.state === 'waiting' ? 'warn' : 'info'} /></div>}
    </div>
  );
};

/** What the selection adds up to. It stays in view while the list scrolls. */
export const MoveBar: React.FC<{ state: StorageState }> = ({ state }) => {
  const { storage, selected, losses, move, select } = state;
  if (!storage || !selected.length) return null;
  const plan = movePlan(selected, storage);
  return (
    <div className="sticky bottom-20 z-10 md:bottom-4 flex animate-sheet-up flex-wrap items-center gap-x-4 gap-y-2 rounded-lg border border-line-strong bg-panel-slate px-4 py-3 shadow-deck">
      <div className="min-w-0 flex-1">
        <p className="tabular text-sm font-semibold text-text-primary">{selected.length} model{selected.length === 1 ? '' : 's'}, {formatBytes(plan.bytes)}</p>
        <p className="tabular text-xs text-text-muted">Frees {joined(Object.entries(plan.byDrive).map(([drive, bytes]) => `${formatBytes(bytes)} on ${drive}`))}</p>
        {losses.length > 0 && <p className="text-xs font-medium text-danger-rose">Turns off {joined(losses.map(loss => loss.label))}</p>}
      </div>
      <Button tone="plain" onClick={() => select([])}>Clear</Button>
      <Button tone={storage.enabled ? 'blue' : 'neutral'} className={storage.enabled ? '' : '!border-transparent !bg-card-highlight !text-text-muted'} onClick={() => { void move(); }}><CloudArrowUpIcon className="h-4 w-4" aria-hidden="true" />Move to NAS</Button>
    </div>
  );
};

export const OnlyModel: React.FC<{ name: string; models: ModelInfo[]; storage: StorageDocument | null }> = ({ name, models, storage }) => {
  const loss = functionLosses([name], models, storage)[0];
  return loss ? <span className="shrink-0 whitespace-nowrap font-sans text-xs font-medium text-warning-amber">Only {kindOf(loss.label)} model</span> : null;
};
