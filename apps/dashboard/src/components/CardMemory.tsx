import React, { useEffect, useState } from 'react';
import { getResidency, type Residency } from '../api';
import { useGateway } from '../gateway';
import { formatMb } from '../utils';
import { Tooltip } from './Tooltip';
import { SectionTitle } from './ui';

const COLOURS = ['bg-series-1', 'bg-infer-violet', 'bg-series-2', 'bg-warning-amber'];
const MB = 1024 ** 2;

/** Which model uses how much of each graphics card. */
export const CardMemory: React.FC = () => {
  const { status } = useGateway();
  const [resident, setResident] = useState<Residency[]>([]);
  useEffect(() => { void getResidency().then(setResident).catch(() => {}); }, [status]);
  const cards = status?.hardware?.gpus ?? [];
  if (!cards.length) return null;
  return (
    <section aria-label="Graphics card memory" className="space-y-5">
      <SectionTitle title={cards.length === 1 ? 'Graphics card' : 'Graphics cards'} />
      {cards.map((card, index) => {
        const total = card.vramTotal / MB;
        const used = card.vramUsed / MB;
        const rows = resident.filter(row => row.compute !== 'cpu' && row.estimated_vram_mb > 0 && (row.gpu ? row.gpu === card.name : index === 0));
        const known = rows.reduce((sum, row) => sum + row.estimated_vram_mb, 0);
        const scale = Math.max(total, known);
        const other = Math.max(0, used - known);
        return (
          <div key={`${card.name}${index}`}>
            <div className="flex flex-wrap items-baseline justify-between gap-x-3">
              <p className="text-sm font-medium text-text-primary">{card.name}</p>
              <p className="tabular text-sm text-text-secondary">{formatMb(used)} of {formatMb(total)}, {Math.round(card.utilization)}% busy</p>
            </div>
            <div className="mt-1.5 flex h-6 gap-px overflow-hidden rounded-md bg-elevated-slate">
              {rows.map((row, position) => (
                <Tooltip key={row.name} content={`${row.name}, up to ${formatMb(row.estimated_vram_mb)}`}>
                  <span className={`h-full ${COLOURS[position % COLOURS.length]} transition-[width] duration-500 ease-out`} style={{ width: `${row.estimated_vram_mb / scale * 100}%` }} />
                </Tooltip>
              ))}
              <Tooltip content={`Everything else, ${formatMb(other)}`}><span className="h-full bg-text-muted/50" style={{ width: `${other / scale * 100}%` }} /></Tooltip>
            </div>
            <div className="mt-1.5 flex flex-wrap gap-x-5 gap-y-1 text-xs text-text-secondary">
              {rows.map((row, position) => <span key={row.name} className="tabular inline-flex items-center gap-1.5"><span className={`h-2.5 w-2.5 rounded-sm ${COLOURS[position % COLOURS.length]}`} aria-hidden="true" /><span className="font-mono">{row.name}</span> up to {formatMb(row.estimated_vram_mb)}</span>)}
              {other >= 100 && <span className="tabular inline-flex items-center gap-1.5"><span className="h-2.5 w-2.5 rounded-sm bg-text-muted/50" aria-hidden="true" />Everything else {formatMb(other)}</span>}
            </div>
          </div>
        );
      })}
    </section>
  );
};
