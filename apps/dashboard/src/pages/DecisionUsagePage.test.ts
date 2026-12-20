import { describe, expect, it } from 'vitest';
import { DEFAULT_COST_CONFIG } from '../cost';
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

describe('decisionCost', () => {
  it('prices input tokens only', () => {
    const cost = { ...DEFAULT_COST_CONFIG, promptPerMillion: 2, outputPerMillion: 100 };
    expect(decisionCost({ model: 'jev-style-2b', inputTokens: 500_000 }, cost)).toBeCloseTo(1);
  });
});
