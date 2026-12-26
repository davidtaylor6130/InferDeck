import React, { useMemo } from 'react';
import type { InstalledStoreModel } from '../api';
import { IconAction } from '../components/IconAction';
import { Tooltip } from '../components/Tooltip';
import { Badge, EmptyState } from '../components/ui';
import { useGateway } from '../gateway';
import { lastUsed, MoveBar, NasNotice, OnlyModel, Transfers, useStorage, type StorageState } from '../storage';
import type { ModelInfo } from '../types';
import { sectionLabel, type DashboardSection } from '../dashboardSections';
import { formatBytes } from '../utils';
import { serverModelType, type ServerSortKey } from './modelStoreUi';

const COLUMNS: Array<{ key: ServerSortKey; label: string; align?: 'right' }> = [
  { key: 'name', label: 'Model' },
  { key: 'type', label: 'Type' },
  { key: 'configured', label: 'Location' },
  { key: 'used', label: 'Last used' },
  { key: 'size', label: 'Disk size', align: 'right' },
];

export const ModelStoreInstalledView: React.FC<{
  section: DashboardSection;
  entries: InstalledStoreModel[];
  sort: { key: ServerSortKey; direction: 'asc' | 'desc' };
  onSort: (sort: { key: ServerSortKey; direction: 'asc' | 'desc' }) => void;
  onDelete: (model: string) => void;
  onUnregister: (model: string) => void;
}> = ({ section, entries, sort, onSort, onDelete, onUnregister }) => {
  const state = useStorage();
  const { storage } = state;
  const { models } = useGateway();
  const sorted = useMemo(() => {
    const value = (entry: InstalledStoreModel) => {
      if (sort.key === 'name') return entry.name || entry.path || '';
      if (sort.key === 'type') return serverModelType(entry);
      const kept = storage?.models.find(model => model.name === entry.name);
      if (sort.key === 'configured') return kept?.state === 'offloaded' ? 'NAS' : entry.path?.slice(0, 2) ?? '';
      if (sort.key === 'used') return (kept?.requests30d ?? 0) * 1e14 + (kept?.lastUsedUnixMs ?? 0);
      if (sort.key === 'runtime') return entry.runtime || '';
      return entry.size ?? 0;
    };
    return [...entries].sort((left, right) => {
      const leftValue = value(left);
      const rightValue = value(right);
      const compared = typeof leftValue === 'number' && typeof rightValue === 'number'
        ? leftValue - rightValue
        : String(leftValue).localeCompare(
            String(rightValue), undefined, { numeric: true, sensitivity: 'base' },
          );
      return sort.direction === 'asc' ? compared : -compared;
    });
  }, [entries, sort, storage]);
  const totalBytes = entries.reduce((sum, entry) => sum + (entry.size ?? 0), 0);

  return (
    <section aria-label="Installed models" className="space-y-4">
      <NasNotice state={state} />
      <Transfers state={state} />
      <div>
      <div className="flex flex-wrap items-baseline justify-between gap-3 pb-2">
        <h2 className="text-sm font-semibold">Installed models</h2>
        <span className="tabular text-xs text-text-muted">{entries.length} detected, {formatBytes(totalBytes)} on disk</span>
      </div>
      {sorted.length === 0 ? (
        <EmptyState
          title={`No downloaded ${sectionLabel(section)} models`}
          detail="No compatible model files were found in this model library."
        />
      ) : (
        <div className="overflow-x-auto rounded-lg border border-border-slate bg-panel-slate shadow-card">
          <table className="w-full min-w-[760px] border-collapse text-left text-sm">
            <thead>
              <tr className="border-b border-border-slate text-xs text-text-muted">
                <th className="w-9 py-2 pl-3"><span className="sr-only">Select</span></th>
                {COLUMNS.map(column => {
                  const active = sort.key === column.key;
                  return (
                    <th key={column.key} className={`whitespace-nowrap px-3 py-2 font-medium ${column.key === 'name' ? 'w-1/2' : ''} ${column.align === 'right' ? 'text-right' : ''}`} aria-sort={active ? (sort.direction === 'asc' ? 'ascending' : 'descending') : undefined}>
                      <button
                        type="button"
                        className={`hover:text-text-primary ${active ? 'text-text-primary' : ''}`}
                        onClick={() => onSort({ key: column.key, direction: active && sort.direction === 'asc' ? 'desc' : 'asc' })}
                      >
                        {column.label}{active ? (sort.direction === 'asc' ? ' ↑' : ' ↓') : ''}
                      </button>
                    </th>
                  );
                })}
                <th className="px-3 py-2"><span className="sr-only">Actions</span></th>
              </tr>
            </thead>
            <tbody>
              {sorted.map(entry => (
                <InstalledRow key={entry.id || `${entry.name}:${entry.path}`} entry={entry} state={state} models={models} onDelete={onDelete} onUnregister={onUnregister} />
              ))}
            </tbody>
          </table>
        </div>
      )}
      </div>
      {storage && !storage.enabled && (
        <p className="text-sm text-text-muted">Short of space? <a href="#storage" className="text-queue-blue hover:underline">Set up a NAS folder</a> and move the models you rarely use.</p>
      )}
      <MoveBar state={state} />
    </section>
  );
};

const InstalledRow: React.FC<{
  entry: InstalledStoreModel;
  state: StorageState;
  models: ModelInfo[];
  onDelete: (model: string) => void;
  onUnregister: (model: string) => void;
}> = ({ entry, state, models, onDelete, onUnregister }) => {
  const { storage, selected, toggle, bringBack, moveOne } = state;
  const kept = storage?.models.find(model => model.name === entry.name);
  const away = kept?.state === 'offloaded';
  const checked = Boolean(entry.name && selected.includes(entry.name));
  return (
    <tr className={`border-b border-border-slate last:border-b-0 ${checked ? 'bg-queue-blue/5' : ''}`}>
      <td className="py-2 pl-3">
        <input type="checkbox" className="h-4 w-4 align-middle disabled:opacity-40" checked={checked} disabled={kept?.state !== 'local'} aria-label={`Select ${entry.name}`} onChange={() => { if (entry.name) void toggle(entry.name); }} />
      </td>
      <td className="max-w-0 px-3 py-2">
        <div className="flex min-w-0 items-center gap-2">
          <span className="truncate font-mono text-text-primary">{entry.name || 'Unconfigured model file'}</span>
          {entry.name && !away && <OnlyModel name={entry.name} models={models} storage={storage} />}
          {!entry.configured && <Badge label="Not configured" tone="warn" />}
        </div>
        <Tooltip content={<span className="break-all">{entry.path || 'Managed storage'}</span>}><div className="truncate text-xs text-text-muted">{away ? `On the NAS, from ${entry.path}` : entry.path || 'Managed storage'}</div></Tooltip>
      </td>
      <td className="whitespace-nowrap px-3 py-2 text-text-secondary">{serverModelType(entry)}</td>
      <td className="whitespace-nowrap px-3 py-2 text-text-secondary">{away ? 'NAS' : kept?.state === 'moving' ? 'Moving' : entry.path?.slice(0, 2).toUpperCase()}</td>
      <td className="tabular whitespace-nowrap px-3 py-2 text-text-secondary">{kept ? lastUsed(kept) : ''}</td>
      <td className="tabular whitespace-nowrap px-3 py-2 text-right text-text-secondary">{formatBytes(entry.size ?? 0)}</td>
      <td className="whitespace-nowrap px-3 py-2 text-right">
        {away ? (
          <IconAction icon="bringBack" label={storage?.reachable ? `Bring ${entry.name} back to this PC` : 'The NAS is offline'} disabled={!storage?.reachable} onClick={() => { if (entry.name) void bringBack(entry.name); }} />
        ) : kept?.state === 'moving' ? null : (
          <>
            {kept && <IconAction icon="move" label={`Move ${entry.name} to the NAS`} onClick={() => { void moveOne(kept.name); }} />}
            {entry.managed && entry.name ? <IconAction icon="remove" danger label={`Delete ${entry.name} and its files`} onClick={() => onDelete(entry.name!)} />
              : entry.configured && entry.name ? <IconAction icon="unregister" danger label={`Remove ${entry.name} from InferDeck, keep its files`} onClick={() => onUnregister(entry.name!)} />
                : <span className="text-xs text-text-muted">Detected on disk</span>}
          </>
        )}
      </td>
    </tr>
  );
};
