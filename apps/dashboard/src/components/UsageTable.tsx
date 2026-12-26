import React, { useMemo, useState } from 'react';
import { compactModel, timeAgo } from '../utils';
import { Button, DetailItem, EmptyState } from './ui';

/** One metric column of a {@link UsageTable}. The model column is built in. */
export interface UsageColumn<Row> {
  key: string;
  label: string;
  /** Tooltip on the header. */
  title?: string;
  /** Sort value; strings sort alphabetically, numbers numerically. */
  value: (row: Row) => number | string;
  /** Display value; defaults to `value`. */
  render?: (row: Row) => React.ReactNode;
  /** Primary metric: bold in the table, top-right on the phone card. At most one per table. */
  strong?: boolean;
}

type Sort = { key: string; direction: 'asc' | 'desc' };

/** Success-rate column shared by the request-counted usage pages. */
export function successColumn<Row extends { requests: number }>(successful: (row: Row) => number): UsageColumn<Row> {
  const rate = (row: Row) => (row.requests ? successful(row) / row.requests : -1);
  return { key: 'success', label: 'Success', value: rate, render: row => (row.requests ? `${(rate(row) * 100).toFixed(1)}%` : 'N/A') };
}

/** Relative last-used column; never-used rows sort as oldest. */
export function lastUsedColumn<Row>(timestamp: (row: Row) => number | undefined): UsageColumn<Row> {
  return { key: 'lastUsed', label: 'Last used', value: row => timestamp(row) ?? 0, render: row => { const at = timestamp(row); return at ? timeAgo(at) : 'Never'; } };
}

/** Stable sort of usage rows by a column; ties keep their incoming order. */
export function sortUsageRows<Row extends { model: string }>(rows: Row[], columns: UsageColumn<Row>[], sort: Sort): Row[] {
  const column = columns.find(item => item.key === sort.key);
  const read = (row: Row) => (column ? column.value(row) : row.model);
  const direction = sort.direction === 'asc' ? 1 : -1;
  return rows
    .map((row, index) => ({ row, index }))
    .sort((left, right) => {
      const a = read(left.row);
      const b = read(right.row);
      const compared = typeof a === 'string' ? a.localeCompare(String(b)) : a - Number(b);
      return compared === 0 ? left.index - right.index : compared * direction;
    })
    .map(item => item.row);
}

/**
 * Per-model usage table shared by every usage page: sortable headers, a share bar
 * under each model name, and phone cards with a sort picker below the md breakpoint.
 */
export function UsageTable<Row extends { model: string }>({
  label, aside, rows, columns, share, emptyTitle, footnote,
}: {
  /** Section name used in headings and aria labels, e.g. "text" or "dictation". */
  label: string;
  /** Range or scope shown after the heading. */
  aside: string;
  rows: Row[];
  columns: UsageColumn<Row>[];
  /** Quantity the bar under each model name is drawn from. */
  share: (row: Row) => number;
  emptyTitle: string;
  footnote?: React.ReactNode;
}) {
  const [sort, setSort] = useState<Sort>({ key: 'model', direction: 'asc' });
  const sorted = useMemo(() => sortUsageRows(rows, columns, sort), [rows, columns, sort]);
  const maxShare = Math.max(1, ...rows.map(share));
  const headline = columns.find(column => column.strong);
  const show = (column: UsageColumn<Row>, row: Row) => column.render ? column.render(row) : column.value(row);
  const toggle = (key: string) => setSort(current => current.key === key
    ? { key, direction: current.direction === 'asc' ? 'desc' : 'asc' }
    : { key, direction: key === 'model' ? 'asc' : 'desc' });

  return (
    <section>
      <div className="flex flex-wrap items-end justify-between gap-3 pb-2">
        <h2 className="text-sm font-semibold">Per-model usage <span className="font-normal text-text-muted">{aside}</span></h2>
        {rows.length > 0 && (
          <div className="flex items-center gap-2 md:hidden">
            <select aria-label={`Sort mobile ${label} usage`} className="h-9 px-2.5 text-sm" value={sort.key} onChange={event => toggle(event.target.value)}>
              <option value="model">Model</option>
              {columns.map(column => <option key={column.key} value={column.key}>{column.label}</option>)}
            </select>
            <Button onClick={() => setSort(current => ({ ...current, direction: current.direction === 'asc' ? 'desc' : 'asc' }))}>
              {sort.direction === 'asc' ? 'Ascending' : 'Descending'}
            </Button>
          </div>
        )}
      </div>
      {rows.length === 0 ? (
        <EmptyState title={emptyTitle} />
      ) : (
        <>
          <div className="divide-y divide-border-slate rounded-lg border border-border-slate bg-panel-slate shadow-card md:hidden" aria-label={`Per-model ${label} usage cards`}>
            {sorted.map(row => (
              <article key={row.model} className="px-3 py-3">
                <div className="flex items-center gap-3">
                  <h3 className="min-w-0 flex-1 truncate font-mono text-sm text-text-primary">{compactModel(row.model)}</h3>
                  {headline && <span className="tabular text-sm font-medium text-text-primary">{show(headline, row)}</span>}
                </div>
                <dl className="mt-3 grid grid-cols-3 gap-x-4 gap-y-3">
                  {columns.filter(column => column !== headline).map(column => (
                    <DetailItem key={column.key} label={column.label}>{show(column, row)}</DetailItem>
                  ))}
                </dl>
              </article>
            ))}
          </div>
          <div className="hidden overflow-x-auto rounded-lg border border-border-slate bg-panel-slate shadow-card md:block" role="region" aria-label={`Per-model ${label} usage`} tabIndex={0}>
            <table className="w-full text-left text-sm" style={{ minWidth: 200 + columns.length * 100 }}>
              <thead>
                <tr className="text-xs text-text-muted">
                  <SortableHeader label="Model" sortKey="model" active={sort} onSort={toggle} position="first" />
                  {columns.map((column, index) => (
                    <SortableHeader key={column.key} label={column.label} title={column.title} sortKey={column.key} active={sort} onSort={toggle} position={index === columns.length - 1 ? 'last' : undefined} />
                  ))}
                </tr>
              </thead>
              <tbody className="tabular">
                {sorted.map(row => (
                  <tr key={row.model} className="border-t border-border-slate hover:bg-elevated-slate/60">
                    <td className="py-2 pl-3 pr-4">
                      <p className="truncate font-mono text-text-primary" title={row.model}>{compactModel(row.model)}</p>
                      <div className="mt-1 h-1 w-28 overflow-hidden rounded-sm bg-border-slate"><div className="h-full bg-series-1" style={{ width: `${share(row) / maxShare * 100}%` }} /></div>
                    </td>
                    {columns.map((column, index) => (
                      <td key={column.key} className={`py-2 text-right ${index === columns.length - 1 ? 'pr-3' : 'pr-4'} ${column.strong ? 'font-medium text-text-primary' : 'text-text-secondary'}`}>
                        {show(column, row)}
                      </td>
                    ))}
                  </tr>
                ))}
              </tbody>
            </table>
          </div>
        </>
      )}
      {footnote && <p className="mt-2 text-xs text-text-muted">{footnote}</p>}
    </section>
  );
}

const SortableHeader: React.FC<{
  label: string;
  sortKey: string;
  active: Sort;
  onSort: (key: string) => void;
  title?: string;
  position?: 'first' | 'last';
}> = ({ label, sortKey, active, onSort, title, position }) => {
  const selected = active.key === sortKey;
  const ariaSort = selected ? (active.direction === 'asc' ? 'ascending' : 'descending') : 'none';
  return (
    <th className={`py-2 font-medium ${position === 'first' ? 'pl-3 pr-4 text-left' : position === 'last' ? 'pr-3 text-right' : 'pr-4 text-right'}`} aria-sort={ariaSort}>
      <button
        type="button"
        title={title}
        onClick={() => onSort(sortKey)}
        className={`inline-flex items-center gap-1 rounded text-left transition-colors hover:text-text-primary ${selected ? 'text-text-primary' : ''}`}
      >
        {label}{selected ? <span className="text-queue-blue">{active.direction === 'asc' ? '↑' : '↓'}</span> : ''}
      </button>
    </th>
  );
};
