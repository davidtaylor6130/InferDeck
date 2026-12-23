import React, { useEffect, useMemo, useState } from 'react';
import { getPricing } from '../api';
import { USAGE_RANGE_PHRASE, UsageHeader, UsageLineChart } from '../components/UsageCharts';
import { Panel, SectionTitle } from '../components/ui';
import { UsageTable, lastUsedColumn, successColumn, type UsageColumn } from '../components/UsageTable';
import {
  DEFAULT_COST_CONFIG,
  TOKEN_RANGE_LABELS,
  bucketLabel,
  buildCostDefaults,
  estimateUsageCost,
  getCostConfigForModel,
  loadCostConfig,
  type CostDefaults,
  type ModelCostConfig,
  type TokenRange,
} from '../cost';
import { bucketUsageForSection, usageForSection } from '../dashboardSections';
import { useGateway } from '../gateway';
import type { MonthlyUsageRow } from '../types';
import { formatCurrency, formatDuration, formatTokenCount } from '../utils';
import { selectBuckets } from './MediaGenerationUsagePage';

interface DecisionAggregate {
  model: string;
  requests: number;
  successful: number;
  inputTokens: number;
  durationMs: number;
}

/**
 * Sums persisted usage buckets. A decision request is one forward pass with no
 * generated tokens, so the gateway records its whole latency as prompt duration.
 */
export function aggregateDecisionUsage(rows: MonthlyUsageRow[]): DecisionAggregate[] {
  const byModel = new Map<string, DecisionAggregate>();
  for (const row of rows) {
    const total = byModel.get(row.model) ?? { model: row.model, requests: 0, successful: 0, inputTokens: 0, durationMs: 0 };
    total.requests += row.requests;
    total.successful += row.successfulRequests;
    total.inputTokens += row.promptTokens;
    total.durationMs += Number(row.promptDurationMs ?? 0);
    byModel.set(row.model, total);
  }
  return Array.from(byModel.values())
    .sort((left, right) => right.requests - left.requests || left.model.localeCompare(right.model));
}

const average = (row: Pick<DecisionAggregate, 'successful' | 'durationMs'>) =>
  row.successful ? row.durationMs / row.successful : 0;

/** API-equivalent cost of a model's decisions: input tokens only, decisions generate none. */
export function decisionCost(row: Pick<DecisionAggregate, 'model' | 'inputTokens'>, cost: ModelCostConfig): number {
  return estimateUsageCost({ model: row.model, promptTokens: row.inputTokens, cachedPromptTokens: 0, completionTokens: 0 }, cost);
}

type DecisionTableRow = DecisionAggregate & { cost: number; lastUsed?: number };
const DECISION_COLUMNS: UsageColumn<DecisionTableRow>[] = [
  { key: 'requests', label: 'Requests', value: row => row.requests, render: row => row.requests.toLocaleString() },
  successColumn<DecisionTableRow>(row => row.successful),
  { key: 'input', label: 'Input tokens', value: row => row.inputTokens, render: row => formatTokenCount(row.inputTokens) },
  { key: 'latency', label: 'Avg latency', value: average, render: row => formatDuration(average(row)) },
  lastUsedColumn<DecisionTableRow>(row => row.lastUsed),
  { key: 'cost', label: 'Est. API cost', strong: true, value: row => row.cost, render: row => formatCurrency(row.cost) },
];

/** Usage page for #usage/decision. Selected by UsagePage. */
export const DecisionUsagePage: React.FC = () => {
  const { status, models } = useGateway();
  const [range, setRange] = useState<TokenRange>('all');
  const [pricing, setPricing] = useState<{ defaults: CostDefaults; fallback: ModelCostConfig; saved: Record<string, ModelCostConfig> }>(
    { defaults: {}, fallback: DEFAULT_COST_CONFIG, saved: {} });
  useEffect(() => {
    let active = true;
    getPricing().then(entries => {
      if (!active) return;
      const built = buildCostDefaults(entries);
      setPricing({ ...built, saved: loadCostConfig(built.defaults, built.fallback) });
    }).catch(() => {
      if (active) setPricing({ defaults: {}, fallback: DEFAULT_COST_CONFIG, saved: loadCostConfig({}, DEFAULT_COST_CONFIG) });
    });
    return () => { active = false; };
  }, []);
  const costOf = (row: Pick<DecisionAggregate, 'model' | 'inputTokens'>) =>
    decisionCost(row, getCostConfigForModel(row.model, pricing.saved, pricing.defaults, pricing.fallback));
  const lifetime = useMemo(
    () => usageForSection(status?.tokenUsage ?? [], models, 'decision'),
    [status?.tokenUsage, models],
  );
  const buckets = useMemo(() => selectBuckets(
    range,
    bucketUsageForSection(status?.monthlyTokenUsage ?? [], models, 'decision'),
    bucketUsageForSection(status?.dailyTokenUsage ?? [], models, 'decision'),
    bucketUsageForSection(status?.hourlyTokenUsage ?? [], models, 'decision'),
  ), [range, status?.monthlyTokenUsage, status?.dailyTokenUsage, status?.hourlyTokenUsage, models]);
  const perModel = useMemo(() => aggregateDecisionUsage(buckets), [buckets]);
  const totals = perModel.reduce(
    (sum, row) => ({ ...sum, requests: sum.requests + row.requests, successful: sum.successful + row.successful, inputTokens: sum.inputTokens + row.inputTokens, durationMs: sum.durationMs + row.durationMs }),
    { model: '', requests: 0, successful: 0, inputTokens: 0, durationMs: 0 },
  );
  const failed = Math.max(0, totals.requests - totals.successful);
  const totalCost = perModel.reduce((sum, row) => sum + costOf(row), 0);
  const chart = useMemo(() => {
    const labels = Array.from(new Set(buckets.map(row => row.bucket))).sort();
    return {
      labels,
      requests: labels.map(bucket => buckets.filter(row => row.bucket === bucket).reduce((sum, row) => sum + row.requests, 0)),
    };
  }, [buckets]);

  return (
    <div className="space-y-8">
      <UsageHeader
        label="Decision usage"
        range={range}
        onRange={setRange}
        headline={`${totals.successful.toLocaleString()} decision${totals.successful === 1 ? '' : 's'} ${USAGE_RANGE_PHRASE[range]}`}
        detail={`${totals.requests.toLocaleString()} request${totals.requests === 1 ? '' : 's'}${failed ? `, ${failed} failed` : ''}, ${formatTokenCount(totals.inputTokens)} input tokens, averaging ${formatDuration(average(totals))} each${totalCost > 0 ? `, worth about ${formatCurrency(totalCost)} at API prices` : ''}.`}
      />

      <Panel>
        <SectionTitle title="Request volume" aside={TOKEN_RANGE_LABELS[range]} />
        <UsageLineChart
          labels={chart.labels.map(bucketLabel)}
          series={[{ label: 'Decision', color: 'rgb(var(--series-1))', values: chart.requests }]}
          ariaLabel={`Decision requests for ${TOKEN_RANGE_LABELS[range]}`}
        />
      </Panel>

      <UsageTable
        label="decision"
        aside={TOKEN_RANGE_LABELS[range]}
        rows={perModel.map(row => ({ ...row, cost: costOf(row), lastUsed: lifetime.find(item => item.model === row.model)?.lastTimestampUnixMs }))}
        columns={DECISION_COLUMNS}
        share={row => row.inputTokens}
        emptyTitle="No persisted decision usage"
      />
    </div>
  );
};
