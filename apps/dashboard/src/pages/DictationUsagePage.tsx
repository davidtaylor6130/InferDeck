import React, { useEffect, useMemo, useState } from 'react';
import { getJobs, getPricing } from '../api';
import { USAGE_RANGE_PHRASE, UsageHeader, UsageLineChart } from '../components/UsageCharts';
import { Badge, EmptyState, NumberInput, Panel, SectionTitle } from '../components/ui';
import { UsageTable, lastUsedColumn, successColumn, type UsageColumn } from '../components/UsageTable';
import {
  ALL_MODELS,
  DEFAULT_COST_CONFIG,
  MODEL_COST_DEFAULTS_VERSION,
  TOKEN_RANGE_LABELS,
  buildCostDefaults,
  buildTokenSeries,
  estimateUsageCost,
  getCostConfigForModel,
  loadCostConfig,
  saveCostConfig,
  type CostDefaults,
  type ModelCostConfig,
  type TokenRange,
} from '../cost';
import {
  bucketUsageForSection,
  modelNameLooksLikeSection,
  sectionLabel,
  modelsForSection,
  usageForSection,
} from '../dashboardSections';
import { useGateway } from '../gateway';
import type { JobRecord, UsageRow } from '../types';
import { compactModel, formatCurrency, formatDate, formatDuration } from '../utils';

type DictationUsageRow = UsageRow & { equivalent: string; avoided: number; billable: string; billableAmount: number };
const DICTATION_COLUMNS: UsageColumn<DictationUsageRow>[] = [
  { key: 'requests', label: 'Requests', value: row => row.requests, render: row => row.requests.toLocaleString() },
  successColumn<DictationUsageRow>(row => row.successfulRequests),
  { key: 'billable', label: 'Billable work', value: row => row.billableAmount, render: row => row.billable },
  { key: 'equivalent', label: 'Equivalent', value: row => row.equivalent },
  lastUsedColumn<DictationUsageRow>(row => row.lastTimestampUnixMs),
  { key: 'cost', label: 'Est. API cost', strong: true, value: row => row.avoided, render: row => formatCurrency(row.avoided) },
];

export const DictationUsagePage: React.FC<{ section?: 'dictation' | 'speech' }> = ({ section = 'dictation' }) => {
  const { status, models } = useGateway();
  const [jobs, setJobs] = useState<JobRecord[]>([]);
  const [defaults, setDefaults] = useState<{ defaults: CostDefaults; fallback: ModelCostConfig }>({ defaults: {}, fallback: DEFAULT_COST_CONFIG });
  const [saved, setSaved] = useState<Record<string, ModelCostConfig>>({});
  const [selectedModel, setSelectedModel] = useState('');
  const [range, setRange] = useState<TokenRange>('all');

  useEffect(() => {
    let active = true;
    getJobs(500).then(rows => { if (active) setJobs(rows); }).catch(() => {});
    getPricing().then(pricing => {
      if (!active) return;
      const built = buildCostDefaults(pricing);
      setDefaults(built);
      setSaved(loadCostConfig(built.defaults, built.fallback));
    }).catch(() => {
      if (active) setSaved(loadCostConfig({}, DEFAULT_COST_CONFIG));
    });
    return () => { active = false; };
  }, []);

  const speechModels = useMemo(() => modelsForSection(models, section), [models, section]);
  const speechIds = useMemo(() => new Set(speechModels.map(model => model.id)), [speechModels]);
  const usage = useMemo(
    () => usageForSection(status?.tokenUsage ?? [], models, section),
    [status?.tokenUsage, models, section],
  );
  const monthly = useMemo(
    () => bucketUsageForSection(status?.monthlyTokenUsage ?? [], models, section),
    [status?.monthlyTokenUsage, models, section],
  );
  const daily = useMemo(
    () => bucketUsageForSection(status?.dailyTokenUsage ?? [], models, section),
    [status?.dailyTokenUsage, models, section],
  );
  const hourly = useMemo(
    () => bucketUsageForSection(status?.hourlyTokenUsage ?? [], models, section),
    [status?.hourlyTokenUsage, models, section],
  );
  const speechJobs = useMemo(
    () => jobs.filter(job => {
      const model = job.resolvedModel || job.model;
      return speechIds.has(model) || modelNameLooksLikeSection(model) === section;
    }),
    [jobs, speechIds, section],
  );
  const modelNames = useMemo(() => {
    const names = new Set<string>();
    for (const model of speechModels) names.add(model.id);
    for (const row of usage) names.add(row.model);
    return Array.from(names);
  }, [speechModels, usage]);

  useEffect(() => {
    if (!selectedModel || !modelNames.includes(selectedModel)) setSelectedModel(modelNames[0] || '');
  }, [modelNames, selectedModel]);

  const rangeSeries = useMemo(
    () => buildTokenSeries(
      speechJobs,
      ALL_MODELS,
      DEFAULT_COST_CONFIG,
      monthly,
      saved,
      defaults.defaults,
      defaults.fallback,
      range,
      daily,
      hourly,
      Boolean(status?.dailyTokenUsageAllTime),
    ),
    [speechJobs, monthly, saved, defaults, range, daily, hourly, status?.dailyTokenUsageAllTime],
  );
  const totalRequests = rangeSeries.requests.reduce((sum, value) => sum + value, 0);
  const successful = rangeSeries.successfulRequests.reduce((sum, value) => sum + value, 0);
  const failed = Math.max(0, totalRequests - successful);
  const audioSeconds = rangeSeries.audioSeconds.reduce((sum, value) => sum + value, 0);
  const characters = rangeSeries.characters.reduce((sum, value) => sum + value, 0);
  const estimatedCost = rangeSeries.cost.reduce((sum, value) => sum + value, 0);
  const effectiveSelectedModel = selectedModel || modelNames[0] || '';
  const selectedCost = effectiveSelectedModel
    ? getCostConfigForModel(effectiveSelectedModel, saved, defaults.defaults, defaults.fallback)
    : DEFAULT_COST_CONFIG;
  const usageDetails = useMemo(() => usage.map(row => {
    const cost = getCostConfigForModel(row.model, saved, defaults.defaults, defaults.fallback);
    const characters = cost.billingUnit === 'million_characters';
    return {
      ...row,
      equivalent: cost.equivalentModel,
      avoided: estimateUsageCost(row, cost),
      billableAmount: Number((characters ? row.inputCharacters : row.inputAudioSeconds) ?? 0),
      billable: characters
        ? formatCharacters(Number(row.inputCharacters ?? 0))
        : formatAudio(Number(row.inputAudioSeconds ?? 0)),
    };
  }), [usage, saved, defaults]);

  const persistConfig = (model: string, next: ModelCostConfig) => {
    const merged = {
      ...saved,
      [model]: { ...next, defaultsVersion: MODEL_COST_DEFAULTS_VERSION, userEdited: model !== ALL_MODELS },
    };
    setSaved(merged);
    saveCostConfig(merged);
  };

  return (
    <div className="space-y-8">
      <UsageHeader
        label={`${sectionLabel(section)} usage`}
        range={range}
        onRange={setRange}
        headline={`${totalRequests.toLocaleString()} speech request${totalRequests === 1 ? '' : 's'} ${USAGE_RANGE_PHRASE[range]}`}
        detail={<>{section === 'speech' ? `${formatCharacters(characters)} spoken` : `${formatAudio(audioSeconds)} of audio transcribed`}, worth about <span className="font-medium text-text-primary">{formatCurrency(estimatedCost)}</span> at hosted API prices. Totals come from the persisted SQL ledger.</>}
      />

      <Panel>
        <SectionTitle title="Request volume" aside={TOKEN_RANGE_LABELS[range]} />
        <UsageLineChart
          labels={rangeSeries.months}
          series={[{ label: sectionLabel(section), color: 'rgb(var(--series-1))', values: rangeSeries.requests }]}
          ariaLabel={`${sectionLabel(section)} requests for ${TOKEN_RANGE_LABELS[range]}`}
        />

        <details className="mt-4 border-t border-border-slate pt-3">
          <summary className="cursor-pointer text-sm font-medium text-text-secondary">Cost assumptions</summary>
          <div className="mt-3 grid gap-3 sm:grid-cols-3">
            <label className="text-xs text-text-muted">
              Model
              <select className="mt-1 h-9 w-full bg-elevated-slate px-2 text-sm text-text-primary" value={effectiveSelectedModel} onChange={event => setSelectedModel(event.target.value)}>
                {modelNames.map(name => <option key={name} value={name}>{name}</option>)}
              </select>
            </label>
            <label className="text-xs text-text-muted">
              Comparable hosted model
              <input className="mt-1 h-9 w-full bg-elevated-slate px-2 text-sm text-text-primary" value={selectedCost.equivalentModel} onChange={event => persistConfig(effectiveSelectedModel, { ...selectedCost, equivalentModel: event.target.value })} />
            </label>
            <label className="text-xs text-text-muted">
              {selectedCost.billingUnit === 'million_characters' ? 'USD / 1M characters' : 'USD / audio minute'}
              <NumberInput className="mt-1 h-9 w-full bg-elevated-slate px-2 text-sm text-text-primary" min="0" step="0.001" value={selectedCost.pricePerUnit ?? 0} onChange={pricePerUnit => persistConfig(effectiveSelectedModel, { ...selectedCost, pricePerUnit })} />
            </label>
          </div>
          <p className="mt-2 text-xs text-text-muted">
            {selectedCost.sourceUrl
              ? <>Default comparison: <a className="text-queue-blue hover:underline" href={selectedCost.sourceUrl} target="_blank" rel="noreferrer">{selectedCost.equivalentModel} official pricing</a>.</>
              : `Comparison: ${selectedCost.equivalentModel}.`}
          </p>
        </details>
      </Panel>

      <UsageTable
        label={section}
        aside="lifetime"
        rows={usageDetails}
        columns={DICTATION_COLUMNS}
        share={row => row.requests}
        emptyTitle={`No persisted ${section} usage`}
      />

      <Panel>
        <SectionTitle title={`Recent ${section} requests`} aside={`latest ${speechJobs.length}`} />
        {speechJobs.length === 0 ? (
          <div className="mt-3"><EmptyState title={`No recent ${section} requests`} /></div>
        ) : (
          <div className="mt-3 divide-y divide-border-slate">
            {speechJobs.slice(0, 25).map(job => (
              <div key={job.id} className="grid gap-2 py-2.5 text-sm sm:grid-cols-[1fr_auto_auto_auto] sm:items-center">
                <span className="min-w-0 truncate font-mono text-text-primary">{compactModel(job.resolvedModel || job.model)}</span>
                <span className="text-text-muted">{formatDate(job.timestampUnixMs)}</span>
                <span className="text-text-secondary">{formatDuration(job.durationMs)}</span>
                <Badge label={job.status === 'succeeded' ? 'Completed' : `Failed ${job.httpStatus}`} tone={job.status === 'succeeded' ? 'good' : 'critical'} />
              </div>
            ))}
          </div>
        )}
      </Panel>
    </div>
  );
};

function formatAudio(seconds: number): string {
  if (!seconds) return '0 min';
  return `${(seconds / 60).toLocaleString(undefined, { maximumFractionDigits: 1 })} min`;
}

function formatCharacters(characters: number): string {
  if (characters >= 1_000_000) return `${(characters / 1_000_000).toFixed(2)}M chars`;
  if (characters >= 1_000) return `${(characters / 1_000).toFixed(1)}K chars`;
  return `${characters.toLocaleString()} chars`;
}
