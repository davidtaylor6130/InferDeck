import { describe, expect, it } from 'vitest';
import { successColumn, sortUsageRows, type UsageColumn } from './UsageTable';

type Row = { model: string; requests: number; ok: number };
const rows: Row[] = [
  { model: 'b', requests: 10, ok: 5 },
  { model: 'a', requests: 0, ok: 0 },
  { model: 'c', requests: 4, ok: 4 },
];
const columns: UsageColumn<Row>[] = [
  { key: 'requests', label: 'Requests', value: row => row.requests },
  successColumn<Row>(row => row.ok),
];

describe('sortUsageRows', () => {
  it('sorts by model, numeric columns, and puts unused models last by success', () => {
    expect(sortUsageRows(rows, columns, { key: 'model', direction: 'asc' }).map(row => row.model)).toEqual(['a', 'b', 'c']);
    expect(sortUsageRows(rows, columns, { key: 'requests', direction: 'desc' }).map(row => row.model)).toEqual(['b', 'c', 'a']);
    expect(sortUsageRows(rows, columns, { key: 'success', direction: 'desc' }).map(row => row.model)).toEqual(['c', 'b', 'a']);
  });
});
