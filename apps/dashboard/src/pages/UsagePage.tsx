import React, { useEffect, useMemo, useRef, useState } from 'react';
import { getJobs, getPricing } from '../api';
import { UsageRangeTabs } from '../components/UsageCharts';
import { UsageTable, type UsageColumn } from '../components/UsageTable';
import { Button, DetailItem, EmptyState, SectionTitle, linePath, pickTickIndices } from '../components/ui';
import { modelHref } from '../routes';
import {
  ALL_MODELS,
  DEFAULT_COST_CONFIG,
  TOKEN_RANGE_LABELS,
  buildCostDefaults,
  buildTokenSeries,
  getCostConfigForModel,
  tokenUsageFromSeries,
} from '../cost';
import type { CostDefaults, ModelCostConfig, TokenRange } from '../cost';
import {
  bucketUsageForSection,
  modelsForSection,
  sectionForModality,
  usageForSection,
  type DashboardSection,
} from '../dashboardSections';
import { useGateway } from '../gateway';
import type { JobRecord, UsageRow } from '../types';
import { clamp, compactModel, formatCurrency, formatTokenCount } from '../utils';
import { DictationUsagePage } from './DictationUsagePage';
import { SubscriptionSavingsPanel } from '../components/SubscriptionSavingsPanel';
import { MediaGenerationUsagePage } from './MediaGenerationUsagePage';
import { DecisionUsagePage } from './DecisionUsagePage';

export const UsagePage: React.FC<{ section?: DashboardSection }> = ({ section = 'llm' }) => {
  if (section === 'dictation' || section === 'speech') return <DictationUsagePage key={section} section={section} />;
  if (section === 'image' || section === 'music' || section === 'video') {
    return <MediaGenerationUsagePage section={section} />;
  }
  if (section === 'decision') return <DecisionUsagePage />;
  return <LlmUsagePage />;
};

const RANGE_PHRASE: Record<TokenRange, string> = {
  day: 'in the last 24 hours',
  week: 'in the last week',
  month: 'in the last month',
  year: 'in the last year',
  all: 'in total',
};

type LlmUsageRow = UsageRow & { totalTokens: number; cost: number };
const rate = (value: number | undefined) => (value ? value.toFixed(1) : 'N/A');
const LLM_COLUMNS: UsageColumn<LlmUsageRow>[] = [
  { key: 'requests', label: 'Requests', value: row => row.requests, render: row => <>{row.requests.toLocaleString()} <span className="text-text-muted">({row.successfulRequests.toLocaleString()} ok)</span></> },
  { key: 'prompt', label: 'Prompt', value: row => row.promptTokens, render: row => formatTokenCount(row.promptTokens) },
  { key: 'output', label: 'Output', value: row => row.completionTokens, render: row => formatTokenCount(row.completionTokens) },
  { key: 'tps', label: 'TPS', title: 'Duration-weighted average generation tokens per second', value: row => row.avgTokensPerSecond ?? 0, render: row => rate(row.avgTokensPerSecond) },
  { key: 'promptTps', label: 'Prompt processing', title: 'Duration-weighted uncached prompt-processing tokens per second', value: row => row.avgPromptTokensPerSecond ?? 0, render: row => rate(row.avgPromptTokensPerSecond) },
  { key: 'peakTps', label: 'Peak TPS', title: 'Fastest comparable single-request generation speed', value: row => row.peakTokensPerSecond ?? 0, render: row => rate(row.peakTokensPerSecond) },
  { key: 'cost', label: 'Cost', strong: true, value: row => row.cost, render: row => formatCurrency(row.cost) },
];
const sum = (values: number[]) => values.reduce((total, value) => total + value, 0);
const measuredRate = (tokens: number, durationMs: number, peak: number) => {
  if (tokens <= 0 || durationMs <= 0 || peak <= 0) return 0;
  return Math.min(tokens / (durationMs / 1000), peak);
};

const LlmUsagePage: React.FC = () => {
  const { status, models } = useGateway();
  const [jobs, setJobs] = useState<JobRecord[]>([]);
  const [defaults, setDefaults] = useState<{ defaults: CostDefaults; fallback: ModelCostConfig }>({ defaults: {}, fallback: DEFAULT_COST_CONFIG });
  const [selectedModel, setSelectedModel] = useState(ALL_MODELS);
  const [range, setRange] = useState<TokenRange>('all');

  useEffect(() => {
    let active = true;
    getJobs(200).then(rows => { if (active) setJobs(rows); }).catch(() => {});
    getPricing().then(pricing => {
      if (!active) return;
      const built = buildCostDefaults(pricing);
      setDefaults(built);
    }).catch(() => {});
    return () => { active = false; };
  }, []);

  const usage = useMemo(
    () => usageForSection(status?.tokenUsage ?? [], models, 'llm'),
    [status?.tokenUsage, models],
  );
  const monthly = useMemo(
    () => bucketUsageForSection(status?.monthlyTokenUsage ?? [], models, 'llm'),
    [status?.monthlyTokenUsage, models],
  );
  const daily = useMemo(
    () => bucketUsageForSection(status?.dailyTokenUsage ?? [], models, 'llm'),
    [status?.dailyTokenUsage, models],
  );
  const hourly = useMemo(
    () => bucketUsageForSection(status?.hourlyTokenUsage ?? [], models, 'llm'),
    [status?.hourlyTokenUsage, models],
  );
  const llmModels = useMemo(() => modelsForSection(models, 'llm'), [models]);
  const otherSectionIds = useMemo(
    () => new Set(models.filter(model => sectionForModality(model.modality) !== 'llm').map(model => model.id)),
    [models],
  );
  const llmJobs = useMemo(() => jobs.filter(job => !otherSectionIds.has(job.resolvedModel || job.model)), [jobs, otherSectionIds]);

  const modelNames = useMemo(() => {
    const names = new Set<string>([ALL_MODELS]);
    for (const row of usage) names.add(row.model);
    for (const model of llmModels) names.add(model.id);
    return Array.from(names);
  }, [usage, llmModels]);

  useEffect(() => {
    if (!modelNames.includes(selectedModel)) setSelectedModel(ALL_MODELS);
  }, [modelNames, selectedModel]);

  const pricingByModel: Record<string, ModelCostConfig> = {};
  const selectedCost = getCostConfigForModel(selectedModel, pricingByModel, defaults.defaults, defaults.fallback);
  const series = useMemo(
    () => buildTokenSeries(llmJobs, selectedModel, selectedCost, monthly, pricingByModel, defaults.defaults, defaults.fallback, range, daily, hourly, Boolean(status?.dailyTokenUsageAllTime)),
    [llmJobs, selectedModel, selectedCost, monthly, defaults, range, daily, hourly, status?.dailyTokenUsageAllTime],
  );
  const seriesUsage = useMemo(() => tokenUsageFromSeries(selectedModel, series), [selectedModel, series]);
  const rangeCost = series.cost.reduce((sum, value) => sum + value, 0);
  const allTimeSeries = useMemo(
    () => buildTokenSeries(llmJobs, ALL_MODELS, DEFAULT_COST_CONFIG, monthly, pricingByModel, defaults.defaults, defaults.fallback, 'all', daily, hourly, Boolean(status?.dailyTokenUsageAllTime)),
    [llmJobs, monthly, daily, hourly, defaults, status?.dailyTokenUsageAllTime],
  );
  const equivalentApiCostCents = Math.round(allTimeSeries.cost.reduce((total, value) => total + value, 0) * 100);

  const periodUsage = useMemo(() => {
    return modelNames.filter(model => model !== ALL_MODELS).map(model => {
      const cost = getCostConfigForModel(model, pricingByModel, defaults.defaults, defaults.fallback);
      const modelSeries = buildTokenSeries(
        llmJobs, model, cost, monthly, pricingByModel, defaults.defaults,
        defaults.fallback, range, daily, hourly, Boolean(status?.dailyTokenUsageAllTime),
      );
      const promptTokens = sum(modelSeries.prompt);
      const cachedPromptTokens = sum(modelSeries.cachedPrompt);
      const completionTokens = sum(modelSeries.output);
      const requests = sum(modelSeries.requests);
      const generationDurationMs = sum(modelSeries.generationDurationMs);
      const promptDurationMs = sum(modelSeries.promptDurationMs);
      const measuredCompletionTokens = sum(modelSeries.measuredCompletionTokens);
      const measuredPromptTokens = sum(modelSeries.measuredPromptTokens);
      const peakTokensPerSecond = Math.max(0, ...modelSeries.peakTokensPerSecond);
      const peakPromptTokensPerSecond = Math.max(0, ...modelSeries.peakPromptTokensPerSecond);
      return {
        model,
        requests,
        successfulRequests: sum(modelSeries.successfulRequests),
        promptTokens,
        cachedPromptTokens,
        completionTokens,
        totalTokens: promptTokens + completionTokens,
        avgTokensPerSecond: measuredRate(measuredCompletionTokens, generationDurationMs, peakTokensPerSecond),
        peakTokensPerSecond,
        avgPromptTokensPerSecond: measuredRate(measuredPromptTokens, promptDurationMs, peakPromptTokensPerSecond),
        peakPromptTokensPerSecond,
        lastTimestampUnixMs: usage.find(row => row.model === model)?.lastTimestampUnixMs ?? 0,
        cost: modelSeries.cost.reduce((total, value) => total + value, 0),
      } satisfies UsageRow & { cost: number };
    }).filter(row => row.requests > 0 || row.totalTokens > 0);
  }, [modelNames, defaults, llmJobs, monthly, range, daily, hourly, status?.dailyTokenUsageAllTime, usage]);
  const busiest = periodUsage.reduce<(typeof periodUsage)[number] | undefined>(
    (top, row) => (!top || row.totalTokens > top.totalTokens ? row : top), undefined);

  return (
    <div className="space-y-8">
      <header aria-label={`Summary for ${TOKEN_RANGE_LABELS[range]}`}>
        <div className="flex flex-wrap items-center justify-between gap-3">
          <p className="text-sm text-text-muted">Text usage</p>
          <UsageRangeTabs value={range} onChange={setRange} />
        </div>
        <h1 className="mt-2 text-2xl font-semibold text-text-primary sm:text-[28px] sm:leading-9">
          {formatTokenCount(seriesUsage.total)} tokens {RANGE_PHRASE[range]}
        </h1>
        <p className="mt-1 max-w-[70ch] text-sm text-text-secondary">
          Worth about <span className="font-medium text-text-primary">{formatCurrency(rangeCost)}</span> at hosted API prices.
          {' '}{formatTokenCount(seriesUsage.prompt)} read, {formatTokenCount(seriesUsage.output)} written.
          {busiest ? <> Busiest model: <a href={modelHref(busiest.model)} className="font-mono text-text-primary hover:underline">{compactModel(busiest.model)}</a> ({Math.round(busiest.totalTokens / Math.max(1, seriesUsage.total) * 100)}%).</> : null}
        </p>
      </header>

      <section>
        <SectionTitle
          title="Tokens over time"
          action={(
            <label className="flex items-center gap-2 text-xs text-text-muted">
              <span className="sr-only">Usage model</span>
              <select
                aria-label="Usage model"
                className="h-8 max-w-[240px] px-2.5 font-mono text-xs"
                value={selectedModel}
                onChange={event => setSelectedModel(event.target.value)}
              >
                {modelNames.map(model => <option key={model} value={model}>{model}</option>)}
              </select>
            </label>
          )}
        />
        {series.total.some(value => value > 0) ? (
          <div className="grid gap-8 lg:grid-cols-[minmax(0,1.6fr)_minmax(0,1fr)]">
            <LineGraph
              labels={series.months}
              ariaLabel="Prompt and output tokens over time"
              format={formatTokenCount}
              lines={[
                { label: 'Prompt tokens', color: 'rgb(var(--series-1))', values: series.prompt },
                { label: 'Output tokens', color: 'rgb(var(--series-2))', values: series.output },
              ]}
            />
            <div>
              <h3 className="mt-4 text-xs text-text-muted">Estimated API cost (USD)</h3>
              <LineGraph
                labels={series.months}
                ariaLabel="Estimated API cost over time"
                format={formatCurrency}
                maxTicks={2}
                lines={[{ label: 'Estimated API cost', color: 'rgb(var(--series-1))', values: series.cost }]}
              />
            </div>
          </div>
        ) : <div className="mt-4"><EmptyState title="No usage recorded for this range." /></div>}
        <p className="mt-4 max-w-[80ch] text-xs text-text-muted">
          Cost uses the server-side prices configured for each model in Model Settings. Legacy ranges may use a server-provided cache estimate where early versions did not record cache hits. Models without prices contribute no estimated cost.
        </p>
      </section>

      <UsageTable
        label="text"
        aside={TOKEN_RANGE_LABELS[range]}
        rows={periodUsage}
        columns={LLM_COLUMNS}
        share={row => row.totalTokens}
        emptyTitle="No usage recorded for this range."
        footnote="TPS is average generation speed. Prompt processing is uncached input processing speed. Peak TPS is the fastest comparable generation request."
      />

      {(status?.aliasUsage?.length ?? 0) > 0 && (
        <section>
          <h2 className="text-sm font-semibold">Alias usage <span className="font-normal text-text-muted">all time</span></h2>
          <div className="mt-3 overflow-x-auto rounded-lg border border-border-slate bg-panel-slate shadow-card" role="region" aria-label="Alias usage" tabIndex={0}>
            <table className="w-full min-w-[560px] text-left text-sm">
              <thead>
                <tr className="text-xs text-text-muted">
                  <th className="py-2 pl-3 pr-4 font-medium">Alias</th>
                  <th className="py-2 pr-4 font-medium">Served by</th>
                  <th className="py-2 pr-4 text-right font-medium">Requests</th>
                  <th className="py-2 pr-4 text-right font-medium">Prompt</th>
                  <th className="py-2 pr-4 text-right font-medium">Output</th>
                  <th className="py-2 pr-3 text-right font-medium">Last used</th>
                </tr>
              </thead>
              <tbody className="tabular">
                {status!.aliasUsage!.map(row => (
                  <tr key={`${row.alias}->${row.model}`} className="border-t border-border-slate">
                    <td className="py-2 pl-3 pr-4 font-mono text-text-primary">{row.alias}</td>
                    <td className="py-2 pr-4 font-mono text-text-secondary" title={row.model}>{compactModel(row.model)}</td>
                    <td className="py-2 pr-4 text-right text-text-secondary">{row.requests.toLocaleString()}</td>
                    <td className="py-2 pr-4 text-right text-text-secondary">{formatTokenCount(row.promptTokens)}</td>
                    <td className="py-2 pr-4 text-right text-text-secondary">{formatTokenCount(row.completionTokens)}</td>
                    <td className="py-2 pr-3 text-right text-text-muted">{row.lastTimestampUnixMs ? new Date(row.lastTimestampUnixMs).toLocaleDateString() : 'N/A'}</td>
                  </tr>
                ))}
              </tbody>
            </table>
          </div>
          <p className="mt-2 text-xs text-text-muted">Tokens and cost above are counted on the model that served each request. An alias that pointed at different models shows one row per model.</p>
        </section>
      )}

      <SubscriptionSavingsPanel apiCostsCents={equivalentApiCostCents} />
    </div>
  );
};


type GraphLine = { label: string; color: string; values: number[] };

const LineGraph: React.FC<{ labels: string[]; lines: GraphLine[]; format: (value: number) => string; ariaLabel: string; maxTicks?: number }> = ({ labels, lines, format, ariaLabel, maxTicks = 4 }) => {
  const max = Math.max(1, ...lines.flatMap(line => line.values));
  const lastIndex = labels.length - 1;
  const monthX = (index: number) => lastIndex <= 0 ? 340 : (680 / lastIndex) * index;
  const pointY = (value: number) => 150 - (clamp(value, 0, max) / max) * 150;
  const tickIndices = pickTickIndices(labels.length, maxTicks);
  const svgRef = useRef<SVGSVGElement>(null);
  const [hoverIndex, setHoverIndex] = useState<number | null>(null);

  const handlePointerMove = (event: React.PointerEvent<SVGSVGElement>) => {
    const rect = svgRef.current?.getBoundingClientRect();
    if (!rect || labels.length === 0) return;
    const ratio = clamp((event.clientX - rect.left) / rect.width, 0, 1);
    setHoverIndex(lastIndex <= 0 ? 0 : Math.round(ratio * lastIndex));
  };
  // -50% centers the label/tooltip on the point; edges anchor inward so they don't overflow the chart.
  const edgeTranslateX = (index: number) => index === 0 ? '0%' : index === lastIndex ? '-100%' : '-50%';
  const topValue = hoverIndex === null ? 0 : Math.max(...lines.map(line => line.values[hoverIndex] ?? 0));

  return (
    <div className="mt-4">
      {lines.length > 1 && (
        <div className="mb-3 flex flex-wrap gap-x-5 gap-y-2 text-xs text-text-secondary">
          {lines.map(line => (
            <span key={line.label} className="inline-flex items-center gap-2">
              <span className="h-0.5 w-4" style={{ background: line.color }} />
              {line.label}
            </span>
          ))}
        </div>
      )}
      <div className="grid grid-cols-[44px_1fr] gap-2 text-xs text-text-muted">
        <div className="tabular flex flex-col justify-between text-right"><span>{format(max)}</span><span>{format(max / 2)}</span><span>0</span></div>
        <div>
          <div className="relative">
            <svg
              ref={svgRef}
              viewBox="0 0 680 150"
              preserveAspectRatio="none"
              className="chart-reveal h-[150px] w-full touch-pan-y overflow-visible"
              role="img"
              aria-label={`${ariaLabel}. A data table follows the chart.`}
              onPointerDown={handlePointerMove}
              onPointerMove={handlePointerMove}
              onPointerLeave={() => setHoverIndex(null)}
            >
              <g style={{ stroke: 'rgb(var(--separator))' }}>
                {[0, 75, 150].map(y => <line key={y} x1="0" y1={y} x2="680" y2={y} vectorEffect="non-scaling-stroke" />)}
              </g>
              {lines.map(line => (
                <path key={line.label} d={linePath(line.values, 680, 150, max)} fill="none" style={{ stroke: line.color }} strokeWidth="2" strokeLinejoin="round" vectorEffect="non-scaling-stroke" />
              ))}
              {hoverIndex !== null && (
                <line x1={monthX(hoverIndex)} y1="0" x2={monthX(hoverIndex)} y2="150" style={{ stroke: 'rgb(var(--line))' }} strokeWidth="1" vectorEffect="non-scaling-stroke" pointerEvents="none" />
              )}
            </svg>
            {hoverIndex !== null && lines.map(line => (
              <span
                key={line.label}
                className="pointer-events-none absolute h-2 w-2 -translate-x-1/2 -translate-y-1/2 rounded-full ring-2 ring-black"
                style={{ left: `${(monthX(hoverIndex) / 680) * 100}%`, top: `${(pointY(line.values[hoverIndex] ?? 0) / 150) * 100}%`, background: line.color }}
              />
            ))}
            {hoverIndex !== null && (
              <div
                className="pointer-events-none absolute z-10 max-w-[min(18rem,calc(100vw-2rem))] rounded-md border border-line-strong bg-panel-slate px-2.5 py-1.5 text-xs shadow-deck"
                style={{
                  left: `${(monthX(hoverIndex) / 680) * 100}%`,
                  top: `${(pointY(topValue) / 150) * 100}%`,
                  transform: `translate(${edgeTranslateX(hoverIndex)}, calc(-100% - 10px))`,
                }}
              >
                <div className="font-medium text-text-primary">{labels[hoverIndex] || 'Bucket'}</div>
                {lines.map(line => (
                  <div key={line.label} className="mt-0.5 flex items-center gap-1.5 text-text-secondary">
                    <span className="h-2 w-2 rounded-full" style={{ background: line.color }} />
                    {line.label}: <span className="tabular text-text-primary">{format(line.values[hoverIndex] ?? 0)}</span>
                  </div>
                ))}
              </div>
            )}
          </div>
          <div className="chart-ticks relative mt-1 h-4 text-xs text-text-muted">
            {labels.map((month, index) => tickIndices.includes(index) && (
              <span
                key={index}
                className="absolute whitespace-nowrap"
                style={{ left: `${lastIndex <= 0 ? 50 : (index / lastIndex) * 100}%`, transform: `translateX(${edgeTranslateX(index)})` }}
              >
                {month}
              </span>
            ))}
          </div>
        </div>
      </div>
      <table className="sr-only">
        <caption>{ariaLabel}</caption>
        <thead><tr><th>Period</th>{lines.map(line => <th key={line.label}>{line.label}</th>)}</tr></thead>
        <tbody>
          {labels.map((month, index) => (
            <tr key={month}>
              <th>{month}</th>
              {lines.map(line => <td key={line.label}>{line.values[index]}</td>)}
            </tr>
          ))}
        </tbody>
      </table>
    </div>
  );
};

