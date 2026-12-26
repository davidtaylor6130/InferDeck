import React, { useState } from 'react';
import { setNasFolder, type StorageDocument, type StorageModel } from '../api';
import { useFeedback } from '../components/Feedback';
import { IconAction } from '../components/IconAction';
import { Tooltip } from '../components/Tooltip';
import { Button, GroupHeader, GroupList, PageHeader } from '../components/ui';
import { useGateway } from '../gateway';
import { duration, groupUsage, lastUsed, MoveBar, movePlan, NasNotice, OnlyModel, Transfers, useStorage, withPartners, type StorageState } from '../storage';
import { formatBytes } from '../utils';

const GB = 1024 ** 3;
const sizeOf = (model: StorageModel) => model.files.reduce((sum, file) => sum + file.size, 0);
const driveOf = (model: StorageModel) => model.files[0]?.path.slice(0, 2).toUpperCase() ?? '';

export const StoragePage: React.FC = () => {
  const state = useStorage();
  return (
    <div className="space-y-6">
      <PageHeader title="Storage" />
      <NasNotice state={state} />
      <Transfers state={state} />
      {state.storage && <Drives storage={state.storage} state={state} />}
    </div>
  );
};

const NasForm: React.FC<{ storage: StorageDocument; onDone: () => Promise<void> }> = ({ storage, onDone }) => {
  const { confirm, toast } = useFeedback();
  const [root, setRoot] = useState(storage.root);
  const [username, setUsername] = useState(storage.username);
  const [password, setPassword] = useState('');
  const [error, setError] = useState('');
  const [busy, setBusy] = useState(false);
  const save = async (folder: Parameters<typeof setNasFolder>[0], done: string) => {
    setBusy(true); setError('');
    try { await setNasFolder(folder); toast(done); await onDone(); } catch (reason) {
      const message = reason instanceof Error ? reason.message : String(reason);
      setError(`That did not work: ${message}.${/^[a-z]:/i.test(folder.root) ? ' InferDeck cannot see mapped network drives. Use the \\\\server\\share path.' : ''}`);
    }
    setBusy(false);
  };
  const turnOff = async () => {
    if (await confirm({ title: 'Stop using this NAS folder?', detail: 'Nothing on the NAS is deleted.', confirmLabel: 'Stop using it' })) await save({ root: '' }, 'NAS folder removed');
  };
  const field = 'mt-1 h-10 w-full px-3 text-sm text-text-primary sm:h-9';
  return (
    <form className="mt-3 rounded-lg border border-border-slate bg-panel-slate p-4 shadow-card" aria-label="NAS folder"
      onSubmit={event => {
        event.preventDefault();
        const kept = !password && username.trim() !== '' && username.trim() === storage.username;
        void save({ root: root.trim(), username: username.trim(), password: kept ? '__INFERDECK_SECRET__' : password }, 'NAS folder works and is saved');
      }}>
      <div className="grid gap-3 md:grid-cols-[minmax(0,2fr)_minmax(0,1fr)_minmax(0,1fr)]">
        <label className="text-sm text-text-secondary">NAS folder
          <input id="nas-folder" className={`${field} font-mono`} placeholder="\\server\share\models" value={root} onChange={event => setRoot(event.target.value)} aria-invalid={Boolean(error)} aria-describedby="nas-help" />
        </label>
        <label className="text-sm text-text-secondary">User name, if it needs one
          <input className={field} autoComplete="off" value={username} onChange={event => setUsername(event.target.value)} />
        </label>
        <label className="text-sm text-text-secondary">Password
          <input type="password" className={field} autoComplete="new-password" placeholder={storage.username ? 'Unchanged' : ''} value={password} onChange={event => setPassword(event.target.value)} />
        </label>
      </div>
      <p id="nas-help" className={`mt-3 text-sm ${error ? 'text-danger-rose' : 'text-text-muted'}`} role={error ? 'alert' : undefined}>{error || 'Models you move there are copied back when a request needs them. They never run from the NAS.'}</p>
      <div className="mt-3 flex flex-wrap gap-2">
        <Button type="submit" tone="blue" loading={busy} disabled={!root.trim()}>{busy ? 'Testing the folder' : 'Test and save'}</Button>
        {storage.enabled && <Button tone="plain" disabled={busy} onClick={() => { void onDone(); }}>Cancel</Button>}
        {storage.enabled && <Button tone="danger" className="ml-auto" disabled={busy} onClick={() => { void turnOff(); }}>Stop using it</Button>}
      </div>
    </form>
  );
};

/** Every drive as a bar of its models and its free space. Selected models show up on the NAS bar straight away. */
const Drives: React.FC<{ storage: StorageDocument; state: StorageState }> = ({ storage, state }) => {
  const { models } = useGateway();
  const { selected, toggle, bringBack } = state;
  const [shown, setShown] = useState('');
  const [editing, setEditing] = useState(false);
  const plan = movePlan(selected, storage);
  const local = storage.models.filter(model => model.state !== 'offloaded');
  const away = storage.models.filter(model => model.state === 'offloaded');
  const chosen = local.filter(model => selected.includes(model.name));
  const drives = [...new Set(local.map(driveOf))].sort();
  const nasScale = Math.max(60 * GB, 1.5 * [...away, ...chosen].reduce((sum, model) => sum + sizeOf(model), 0));
  const cold = local.filter(model => !groupUsage(withPartners(model.name, storage), storage).requests30d);
  const details = storage.models.find(model => model.name === shown);
  const press = (model: StorageModel) => {
    setShown(model.name);
    if (model.state === 'local') void toggle(model.name);
  };
  const toneOf = (model: StorageModel): Tone => model.state !== 'local' ? 'away' : selected.includes(model.name) ? 'selected' : model.loaded ? 'loaded' : 'idle';
  return (
    <>
      <div className="space-y-5">
        {drives.map(drive => {
          const seen = new Set<string>();
          const rows = local.filter(model => driveOf(model) === drive).map(model => {
            const size = model.files.filter(file => !seen.has(file.path)).reduce((sum, file) => { seen.add(file.path); return sum + file.size; }, 0);
            // A model whose files all belong to another one as well still gets a block.
            return { model, size };
          }).sort((left, right) => right.size - left.size);
          const used = rows.reduce((sum, row) => sum + row.size, 0);
          const free = storage.drives.find(entry => entry.drive.toUpperCase().startsWith(drive))?.freeBytes ?? 0;
          const gain = plan.byDrive[drive] ?? 0;
          return (
            <section key={drive} aria-label={`Drive ${drive}`}>
              <DriveHeader name={drive} note={`${formatBytes(used)} of models`} value={`${formatBytes(free + gain)} free`} tone={gain ? 'text-success-green' : free < 30 * GB ? 'text-warning-amber' : 'text-text-secondary'} />
              <DriveBar>
                {rows.map(({ model, size }) => <Segment key={model.name} model={model} percent={size / (used + free) * 100} tone={toneOf(model)} shown={shown === model.name} onClick={() => press(model)} />)}
              </DriveBar>
            </section>
          );
        })}
        <section aria-label="NAS">
          <div className="flex items-baseline justify-between gap-3">
            <h2 className="min-w-0 truncate text-sm font-semibold text-text-primary">NAS {storage.enabled && <span className="ml-1 font-mono font-normal text-text-muted">{storage.root}</span>}</h2>
            <span className="flex shrink-0 items-baseline gap-3 text-sm">
              {storage.enabled && !editing && <button type="button" className="text-queue-blue hover:underline" onClick={() => setEditing(true)}>Change</button>}
              <span className={`tabular font-medium ${storage.enabled && !storage.reachable ? 'text-danger-rose' : 'text-text-secondary'}`}>{!storage.enabled ? 'Not set up' : storage.reachable ? `${formatBytes(storage.remoteFreeBytes)} free` : 'Offline'}</span>
            </span>
          </div>
          <DriveBar>
            {[...away, ...chosen].map(model => <Segment key={model.name} model={model} percent={sizeOf(model) / nasScale * 100} tone={toneOf(model)} shown={shown === model.name} onClick={() => press(model)} />)}
            {!away.length && !chosen.length && <span className="self-center px-3 text-sm text-text-muted">Select a model to move it here</span>}
          </DriveBar>
          {(!storage.enabled || editing) && <NasForm storage={storage} onDone={async () => { setEditing(false); await state.refresh(); }} />}
        </section>
      </div>
      <div className="flex flex-wrap gap-x-5 gap-y-1 text-xs text-text-secondary">
        {([['On this PC', 'idle'], ['Loaded now', 'loaded'], ['Selected', 'selected'], ['On the NAS or moving', 'away'], ['Free', 'free']] as const).map(([label, tone]) => (
          <span key={label} className="inline-flex items-center gap-1.5"><span className={`h-2.5 w-2.5 rounded-sm ${SEGMENT[tone]}`} aria-hidden="true" />{label}</span>
        ))}
      </div>

      {details && <Details model={details} storage={storage} state={state} onClose={() => setShown('')} />}

      {cold.length > 0 && (
        <section>
          <GroupHeader title="Not used in 30 days" aside={`${cold.length}`} />
          <GroupList>
            {cold.map(model => {
              const active = selected.includes(model.name);
              const moving = model.state === 'moving';
              return (
                <label key={model.name} className={`flex min-h-12 items-center gap-3 px-3 py-2 ${moving ? '' : 'cursor-pointer hover:bg-elevated-slate/60'} ${active ? 'bg-queue-blue/5' : ''}`}>
                  <input type="checkbox" className="h-4 w-4 shrink-0" checked={active} disabled={moving} onChange={() => { void toggle(model.name); }} />
                  <span className="min-w-0 flex-1">
                    <span className="flex min-w-0 flex-wrap items-center gap-x-2"><span className="truncate font-mono text-sm text-text-primary">{model.name}</span><OnlyModel name={model.name} models={models} storage={storage} /></span>
                    <span className="block truncate text-xs text-text-muted">{[lastUsed(model), model.loaded ? 'Loaded now' : '', moving ? 'Moving' : '', partnerNote(model, storage)].filter(Boolean).join(' · ')}</span>
                  </span>
                  <span className="tabular shrink-0 text-sm text-text-secondary">{formatBytes(movePlan(withPartners(model.name, storage), storage).bytes)}</span>
                </label>
              );
            })}
          </GroupList>
        </section>
      )}

      {away.length > 0 && (
        <section>
          <GroupHeader title="On the NAS" aside={`${away.length}`} />
          <GroupList>
            {away.map(model => (
              <div key={model.name} className="flex min-h-12 items-center gap-3 px-3 py-2">
                <div className="min-w-0 flex-1">
                  <p className="truncate font-mono text-sm text-text-primary">{model.name}</p>
                  <p className="truncate text-xs text-text-muted">{[formatBytes(sizeOf(model)), backTime(model, storage), lastUsed(model)].filter(Boolean).join(' · ')}</p>
                </div>
                <IconAction icon="bringBack" label={storage.reachable ? `Bring ${model.name} back to this PC` : 'The NAS is offline'} disabled={!storage.reachable} onClick={() => { void bringBack(model.name); }} />
              </div>
            ))}
          </GroupList>
        </section>
      )}
      <MoveBar state={state} />
    </>
  );
};

/** Everything about the block that was pressed last. */
const Details: React.FC<{ model: StorageModel; storage: StorageDocument; state: StorageState; onClose: () => void }> = ({ model, storage, state, onClose }) => {
  const { models } = useGateway();
  const info = models.find(entry => entry.id === model.name);
  const away = model.state === 'offloaded';
  const facts = [
    ['Size', formatBytes(sizeOf(model))],
    ['Used', lastUsed(model)],
    ['Status', [model.state === 'moving' ? 'Moving' : away ? 'On the NAS' : model.loaded ? 'Loaded now, unloaded before it moves' : 'Not loaded', model.isDefault ? 'default model' : ''].filter(Boolean).join(', ')],
    ...(info?.runtime ? [['Runtime', info.runtime]] : []),
    ...(away && storage.bytesPerSecond ? [['Bring back', backTime(model, storage)]] : []),
    ...(model.sharedWith.length ? [['Files', partnerNote(model, storage)]] : []),
  ];
  return (
    <section aria-label={`About ${model.name}`} aria-live="polite" className="animate-fade-in rounded-lg border border-border-slate bg-panel-slate p-4 shadow-card">
      <div className="flex items-center gap-3">
        <p className="min-w-0 truncate font-mono text-sm font-semibold text-text-primary">{model.name}</p>
        <OnlyModel name={model.name} models={models} storage={storage} />
        <span className="ml-auto flex shrink-0">
          {away && <IconAction icon="bringBack" label={storage.reachable ? 'Bring it back to this PC' : 'The NAS is offline'} disabled={!storage.reachable} onClick={() => { void state.bringBack(model.name); }} />}
          <IconAction icon="cancel" label="Close" onClick={onClose} />
        </span>
      </div>
      <dl className="mt-2 flex flex-wrap gap-x-8 gap-y-2 text-sm">
        {facts.map(([label, value]) => <div key={label}><dt className="text-xs text-text-muted">{label}</dt><dd className="tabular text-text-primary">{value}</dd></div>)}
      </dl>
      <ul className="mt-3 space-y-0.5 font-mono text-xs text-text-muted">{model.files.map(file => <li key={file.path} className="break-all">{file.path}, {formatBytes(file.size)}</li>)}</ul>
    </section>
  );
};

const backTime = (model: StorageModel, storage: StorageDocument) => storage.bytesPerSecond ? `${duration(sizeOf(model) * 2 / storage.bytesPerSecond)} to bring back` : '';

function partnerNote(model: StorageModel, storage: StorageDocument): string {
  if (!model.sharedWith.length) return '';
  return withPartners(model.name, storage).length > 1 ? `Moves together with ${model.sharedWith.join(', ')}` : `Shares some files with ${model.sharedWith.join(', ')}`;
}

const SEGMENT = {
  idle: 'bg-series-1/60 text-text-primary', loaded: 'bg-series-1 text-white', selected: 'bg-success-green text-white',
  away: 'bg-infer-violet text-white', free: 'bg-card-highlight',
};
type Tone = keyof typeof SEGMENT;

const DriveHeader: React.FC<{ name: string; note: React.ReactNode; value: string; tone: string }> = ({ name, note, value, tone }) => (
  <div className="flex items-baseline justify-between gap-3">
    <h2 className="min-w-0 truncate text-sm font-semibold text-text-primary">{name} <span className="ml-1 font-normal text-text-muted">{note}</span></h2>
    <span className={`tabular shrink-0 text-sm font-medium ${tone}`}>{value}</span>
  </div>
);
const DriveBar: React.FC<{ children: React.ReactNode }> = ({ children }) => <div className="mt-1.5 flex h-11 gap-px overflow-hidden rounded-md bg-card-highlight">{children}</div>;

/** Small models keep a width that can still be hit, so the bar is slightly out of scale for them. */
const Segment: React.FC<{ model: StorageModel; percent: number; tone: Tone; shown: boolean; onClick: () => void }> = ({ model, percent, tone, shown, onClick }) => (
  <Tooltip delay={80} content={<><span className="font-mono">{model.name}</span><br />{formatBytes(sizeOf(model))}, {lastUsed(model).toLowerCase()}</>}>
    <button
      type="button" onClick={onClick} aria-pressed={tone === 'selected'} aria-label={`${model.name}, ${formatBytes(sizeOf(model))}`}
      style={{ width: `${percent}%` }}
      className={`flex h-full min-w-4 items-center overflow-hidden transition-[width,background-color,filter] duration-300 ease-[cubic-bezier(0.3,1.15,0.4,1)] hover:brightness-110 ${SEGMENT[tone]} ${shown ? 'shadow-[inset_0_-3px_0_rgb(255_255_255/0.75)]' : ''}`}
    >
      {percent > 9 && <span className="truncate px-2.5 font-mono text-xs">{model.name}</span>}
    </button>
  </Tooltip>
);
