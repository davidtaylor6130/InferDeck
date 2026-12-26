import type { Tone } from './types';

export const API_BASE: string =
  (typeof import.meta !== 'undefined' && (import.meta as { env?: Record<string, string> }).env?.VITE_API_BASE) || '';

export function formatBytes(bytes?: number | null): string {
  if (!bytes || bytes <= 0) return 'N/A';
  const sizes = ['B', 'KB', 'MB', 'GB', 'TB'];
  const i = Math.min(Math.floor(Math.log(bytes) / Math.log(1024)), sizes.length - 1);
  return `${(bytes / Math.pow(1024, i)).toFixed(i < 2 ? 0 : 1)} ${sizes[i]}`;
}

export function formatMb(mb?: number | null): string {
  if (mb == null || mb < 0) return 'N/A';
  if (mb >= 1024) return `${(mb / 1024).toFixed(1)} GB`;
  return `${Math.round(mb)} MB`;
}

/** Graphics card memory of a model, or that it runs on the CPU and uses none. */
export function modelMemory(model: { compute?: string; vram_required_mb: number }): string {
  if (model.compute === 'cpu') return 'Runs on CPU';
  return model.vram_required_mb > 0 ? `${formatMb(model.vram_required_mb)} of VRAM` : '';
}

export function timeAgo(value?: number | Date | string | null): string {
  if (!value) return 'N/A';
  const time = value instanceof Date ? value.getTime() : typeof value === 'number' ? value : new Date(value).getTime();
  if (!Number.isFinite(time)) return 'N/A';
  const seconds = Math.max(0, Math.round((Date.now() - time) / 1000));
  if (seconds < 60) return `${seconds}s ago`;
  const minutes = Math.round(seconds / 60);
  if (minutes < 60) return `${minutes}m ago`;
  const hours = Math.round(minutes / 60);
  if (hours < 48) return `${hours}h ago`;
  return `${Math.round(hours / 24)}d ago`;
}

export function formatUptime(seconds?: number | null): string {
  if (!seconds || seconds < 0) return 'N/A';
  const days = Math.floor(seconds / 86400);
  const hours = Math.floor((seconds % 86400) / 3600);
  const minutes = Math.floor((seconds % 3600) / 60);
  return days > 0 ? `${days}d ${hours}h ${minutes}m` : `${hours}h ${minutes}m`;
}

export function formatDuration(ms?: number | null): string {
  if (ms == null || ms < 0) return 'N/A';
  if (ms < 999.5) return `${Math.round(ms)} ms`;
  if (ms < 59_950) return `${(ms / 1000).toFixed(1)} s`;
  const seconds = Math.round(ms / 1000);
  return `${Math.floor(seconds / 60)}m ${seconds % 60}s`;
}

export function formatDate(unixMs?: number | string | null): string {
  if (!unixMs) return 'N/A';
  const date = typeof unixMs === 'number' ? new Date(unixMs) : new Date(unixMs);
  if (Number.isNaN(date.getTime())) return 'N/A';
  return date.toLocaleString([], { month: 'short', day: 'numeric', hour: '2-digit', minute: '2-digit' });
}

export function formatTokenCount(value?: number | null): string {
  const count = Number(value ?? 0);
  if (count >= 1_000_000_000) return `${(count / 1_000_000_000).toFixed(2)}B`;
  if (count >= 1_000_000) return `${(count / 1_000_000).toFixed(count >= 10_000_000 ? 0 : 1)}M`;
  if (count >= 1_000) return `${(count / 1_000).toFixed(1)}K`;
  return `${count}`;
}

export function formatCurrency(value: number): string {
  const digits = value < 10 ? 2 : 0;
  return `$${value.toLocaleString(undefined, { minimumFractionDigits: digits, maximumFractionDigits: digits })}`;
}

export function compactModel(model: string): string {
  const file = model.split(/[\\/]/).pop() || model;
  return file.length > 32 ? `${file.slice(0, 29)}...` : file;
}

/** Copies text, also on plain-HTTP LAN origins where navigator.clipboard does not exist. Resolves to whether it worked. */
export async function copyText(text: string): Promise<boolean> {
  try {
    await navigator.clipboard.writeText(text);
    return true;
  } catch {
    const area = document.createElement('textarea');
    area.value = text;
    area.style.position = 'fixed';
    area.style.opacity = '0';
    document.body.append(area);
    area.select();
    try {
      return document.execCommand('copy');
    } catch {
      return false;
    } finally {
      area.remove();
    }
  }
}

export function clamp(value: number, min: number, max: number): number {
  return Math.max(min, Math.min(value, max));
}

export function threshold(value?: number | null): Tone {
  if (value == null) return 'idle';
  if (value >= 95) return 'critical';
  if (value >= 80) return 'warn';
  return 'good';
}

export function temperatureTone(value?: number | null): Tone {
  if (value == null || value <= 0) return 'idle';
  if (value >= 90) return 'critical';
  if (value >= 78) return 'warn';
  return 'good';
}

export function toneText(tone: Tone): string {
  if (tone === 'good') return 'text-success-green';
  if (tone === 'warn') return 'text-warning-amber';
  if (tone === 'critical') return 'text-danger-rose';
  if (tone === 'info') return 'text-queue-blue';
  if (tone === 'violet') return 'text-infer-violet';
  return 'text-text-secondary';
}

export function toneBg(tone: Tone): string {
  if (tone === 'good') return 'bg-success-green/15';
  if (tone === 'warn') return 'bg-warning-amber/15';
  if (tone === 'critical') return 'bg-danger-rose/15';
  if (tone === 'info') return 'bg-queue-blue/15';
  if (tone === 'violet') return 'bg-infer-violet/15';
  return 'bg-elevated-slate';
}

export function toneHex(tone: Tone): string {
  if (tone === 'good') return 'rgb(var(--good))';
  if (tone === 'warn') return 'rgb(var(--warn))';
  if (tone === 'critical') return 'rgb(var(--bad))';
  if (tone === 'info') return 'rgb(var(--accent))';
  if (tone === 'violet') return 'rgb(var(--violet))';
  return 'rgb(var(--ink-3))';
}

// Explicit text for tone-mapped values so status never rides on color alone.
export function toneLabel(tone: Tone): string {
  if (tone === 'good') return 'OK';
  if (tone === 'warn') return 'Warm';
  if (tone === 'critical') return 'Hot';
  return '';
}
