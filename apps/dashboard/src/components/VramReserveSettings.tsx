import React, { useCallback, useEffect, useState } from 'react';
import { parseDocument } from 'yaml';
import {
  getConfig,
  saveActiveConfig,
  savedConfig,
  waitForActiveConfig,
  type ConfigDocument,
} from '../api';
import { Button, GroupHeader, GroupList } from './ui';

const DEFAULT_RESERVE_MIB = 2048;
const MAX_CONFIG_INTEGER = 2_147_483_647;

export function readVramReserve(yaml: string): number {
  const document = parseDocument(yaml);
  if (document.errors.length > 0) throw document.errors[0];
  const value = document.getIn(['gateway', 'vram_safety_margin_mb']);
  return typeof value === 'number' && Number.isInteger(value) && value >= 0
    ? value
    : DEFAULT_RESERVE_MIB;
}

export function updateVramReserve(yaml: string, value: number): string {
  const document = parseDocument(yaml);
  if (document.errors.length > 0) throw document.errors[0];
  document.setIn(['gateway', 'vram_safety_margin_mb'], value);
  return document.toString();
}

export interface VramReserveSaveResult {
  config: ConfigDocument;
  conflict: boolean;
}

export async function persistVramReserve(
  config: ConfigDocument,
  value: number,
  timeoutMs = 180_000,
  pollMs = 750,
  onSaved?: (saved: ConfigDocument) => void,
): Promise<VramReserveSaveResult> {
  const yaml = updateVramReserve(config.activeYaml || config.yaml, value);
  try {
    const saved = await saveActiveConfig(yaml, config.activeRevision);
    onSaved?.(savedConfig(config, yaml, saved.activeRevision));
    return {
      config: await waitForActiveConfig(saved.activeRevision, timeoutMs, pollMs),
      conflict: false,
    };
  } catch (reason) {
    if (reason instanceof Error &&
        reason.message === 'active configuration revision conflict') {
      return { config: await getConfig(), conflict: true };
    }
    throw reason;
  }
}

export const VramReserveSettings: React.FC = () => {
  const [config, setConfig] = useState<ConfigDocument | null>(null);
  const [reserve, setReserve] = useState(String(DEFAULT_RESERVE_MIB));
  const [busy, setBusy] = useState(true);
  const [message, setMessage] = useState('');
  const [error, setError] = useState('');

  const load = useCallback(async () => {
    setBusy(true);
    setError('');
    try {
      const loaded = await getConfig();
      setConfig(loaded);
      setReserve(String(readVramReserve(loaded.activeYaml || loaded.yaml)));
    } catch (reason) {
      setError(reason instanceof Error ? reason.message : String(reason));
    } finally {
      setBusy(false);
    }
  }, []);

  useEffect(() => { void load(); }, [load]);

  const value = Number(reserve);
  const valid = reserve.trim() !== '' && Number.isInteger(value) &&
    value >= 0 && value <= MAX_CONFIG_INTEGER;

  const save = async () => {
    if (!config || !valid) return;
    setBusy(true);
    setMessage('');
    setError('');
    try {
      const result = await persistVramReserve(
        config,
        value,
        180_000,
        750,
        saved => {
          setConfig(saved);
          setMessage('Saved. InferDeck is reloading the configuration; reconnecting...');
        },
      );
      setConfig(result.config);
      setReserve(String(readVramReserve(
        result.config.activeYaml || result.config.yaml,
      )));
      if (result.conflict) {
        setError('Configuration changed elsewhere. The latest value was loaded; review it and save again.');
      } else {
        setMessage('Saved. InferDeck reloaded the configuration with the new VRAM reserve.');
      }
    } catch (reason) {
      setError(reason instanceof Error ? reason.message : String(reason));
    } finally {
      setBusy(false);
    }
  };

  return (
    <section aria-label="VRAM reserve">
      <GroupHeader title="VRAM reserve" />
      <GroupList>
        <label className="flex min-h-11 flex-wrap items-center justify-between gap-x-4 gap-y-2 px-3 py-2">
          <span>
            <span className="block text-base">Safety margin (MiB)</span>
            <span className="block text-xs text-text-muted">Kept free for model loading and automatic context pools</span>
          </span>
          <span className="flex items-center gap-2">
            <input
              aria-label="VRAM safety margin in MiB"
              type="number"
              min="0"
              max={MAX_CONFIG_INTEGER}
              step="1"
              value={reserve}
              disabled={busy}
              onChange={event => setReserve(event.target.value)}
              className="tabular h-8 w-32 px-2.5 text-right text-sm"
            />
            <Button tone="blue" disabled={busy || !config || !valid} onClick={() => { void save(); }}>
              {busy ? 'Loading...' : 'Save reserve'}
            </Button>
          </span>
        </label>
      </GroupList>
      <p className="mt-1.5 text-xs text-text-muted">
        VRAM kept free for model loading and automatic context pools. Set 0 for no additional reserve. Changes apply after configuration reload.
      </p>
      {!valid && (
        <p className="mt-1 text-xs text-danger-rose" role="alert">
          Enter a whole number from 0 to {MAX_CONFIG_INTEGER.toLocaleString()} MiB.
        </p>
      )}
      {message && <p className="mt-1 text-xs text-success-green" role="status">{message}</p>}
      {error && <p className="mt-1 text-xs text-danger-rose" role="alert">{error}</p>}
    </section>
  );
};
