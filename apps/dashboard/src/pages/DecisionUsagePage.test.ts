import { describe, expect, it } from 'vitest';
import { DEFAULT_COST_CONFIG } from '../cost';
import type { TokenRange } from '../cost';
import { selectBuckets } from './MediaGenerationUsagePage';
import { aggregateDecisionUsage, decisionCost } from './DecisionUsagePage';

describe('aggregateDecisionUsage', () => {
  it('sums buckets per model and reads latency from prompt duration', () => {
    const row = (bucket: string, model: string, requests: number, promptDurationMs: number) => ({
      bucket, model, requests, successfulRequests: requests, promptTokens: requests * 100,
      completionTokens: 0, totalTokens: requests * 100, promptDurationMs,
    });
    expect(aggregateDecisionUsage([
      row('2026-11', 'jev-style-0.8b', 2, 120),
      row('2026-12', 'jev-style-0.8b', 3, 180),
      row('2026-12', 'jev-style-2b', 1, 90),
    ])).toEqual([
      { model: 'jev-style-0.8b', requests: 5, successful: 5, inputTokens: 500, durationMs: 300 },
      { model: 'jev-style-2b', requests: 1, successful: 1, inputTokens: 100, durationMs: 90 },
    ]);
  });
});

describe('selectBuckets', () => {
  it('selects by date, so old rows never fill a sparse range', () => {
    const rows = (...buckets: string[]) => buckets.map(bucket => ({
      bucket, model: 'jev-style-2b', requests: 1, successfulRequests: 1, promptTokens: 1, completionTokens: 0, totalTokens: 1,
    }));
    const monthly = rows('2024-03', '2025-12', '2026-01', '2026-12');
    const daily = rows('2026-10-02', '2026-11-30', '2026-12-01', '2026-12-15', '2026-12-16', '2026-12-22');
    const hourly = rows('2026-12-20T09', '2026-12-21T10', '2026-12-21T11', '2026-12-22T10');
    const pick = (range: TokenRange) =>
      selectBuckets(range, monthly, daily, hourly, new Date('2026-12-22T10:30:00Z')).map(row => row.bucket);
    expect(pick('day')).toEqual(['2026-12-21T11', '2026-12-22T10']);
    expect(pick('week')).toEqual(['2026-12-16', '2026-12-22']);
    expect(pick('month')).toEqual(['2026-11-30', '2026-12-01', '2026-12-15', '2026-12-16', '2026-12-22']);
    expect(pick('year')).toEqual(['2026-01', '2026-12']);
    expect(pick('all')).toHaveLength(4);
  });
});

describe('decisionCost', () => {
  it('prices input tokens only', () => {
    const cost = { ...DEFAULT_COST_CONFIG, promptPerMillion: 2, outputPerMillion: 100 };
    expect(decisionCost({ model: 'jev-style-2b', inputTokens: 500_000 }, cost)).toBeCloseTo(1);
  });
});
