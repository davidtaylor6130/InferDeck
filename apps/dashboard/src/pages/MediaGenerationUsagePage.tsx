import React, { useMemo, useState } from 'react';
import { USAGE_RANGE_PHRASE, UsageHeader, UsageLineChart } from '../components/UsageCharts';
import { Panel, SectionTitle } from '../components/ui';
import { UsageTable, lastUsedColumn, successColumn, type UsageColumn } from '../components/UsageTable';
import { TOKEN_RANGE_LABELS, bucketLabel, type TokenRange } from '../cost';
import {
  bucketUsageForSection,
  sectionLabel,
  usageForSection,
  type DashboardSection,
} from '../dashboardSections';
import { useGateway } from '../gateway';
import type { MonthlyUsageRow, UsageRow } from '../types';
import { formatDuration } from '../utils';
import { MediaJobsPanel } from './MediaJobsPanel';

type MediaSection = Extract<DashboardSection, 'image' | 'music' | 'video'>;
type MediaUsageRow = Pick<
  UsageRow | MonthlyUsageRow,
  'model' | 'requests' | 'successfulRequests' | 'generationDurationMs' |
  'outputAudioSeconds' | 'outputImageCount'
>;

interface MediaAggregate {
  model: string;
  requests: number;
  successful: number;
  durationMs: number;
  outputAudioSeconds: number;
  outputImageCount: number;
}

function aggregate(rows: MediaUsageRow[]): MediaAggregate {
  return rows.reduce<MediaAggregate>((total, row) => ({
    model: total.model,
    requests: total.requests + row.requests,
    successful: total.successful + row.successfulRequests,
    durationMs: total.durationMs + Number(row.generationDurationMs ?? 0),
    outputAudioSeconds: total.outputAudioSeconds + Number(row.outputAudioSeconds ?? 0),
    outputImageCount: total.outputImageCount + Number(row.outputImageCount ?? 0),
  }), {
    model: '',
    requests: 0,
    successful: 0,
    durationMs: 0,
    outputAudioSeconds: 0,
    outputImageCount: 0,
  });
}

/**
 * Picks the buckets a usage range covers: the last 24 hours, the last 7 or 30 days, or the last 12
 * months, all in UTC like the server's bucket keys. Shared with DecisionUsagePage.
 */
export function selectBuckets(
  range: TokenRange,
  monthly: MonthlyUsageRow[],
  daily: MonthlyUsageRow[],
  hourly: MonthlyUsageRow[],
  now = new Date(),
): MonthlyUsageRow[] {
  const source = range === 'day'
    ? hourly
    : range === 'week' || range === 'month'
      ? daily
      : monthly;
  const first: Record<TokenRange, string> = {
    day: new Date(now.getTime() - 23 * 3_600_000).toISOString().slice(0, 13),
    week: new Date(now.getTime() - 6 * 86_400_000).toISOString().slice(0, 10),
    month: new Date(now.getTime() - 29 * 86_400_000).toISOString().slice(0, 10),
    year: new Date(Date.UTC(now.getUTCFullYear(), now.getUTCMonth() - 11, 1)).toISOString().slice(0, 7),
    all: '',
  };
  return source.filter(row => row.bucket >= first[range]);
}

function groupByModel(rows: MediaUsageRow[]): MediaAggregate[] {
  const grouped = new Map<string, MediaUsageRow[]>();
  for (const row of rows) {
    const current = grouped.get(row.model) ?? [];
    current.push(row);
    grouped.set(row.model, current);
  }
  return Array.from(grouped, ([model, modelRows]) => ({
    ...aggregate(modelRows),
    model,
  })).sort((left, right) =>
    right.requests - left.requests || left.model.localeCompare(right.model));
}

function formatAudio(seconds: number): string {
  if (!seconds) return '0 min';
  return `${(seconds / 60).toLocaleString(undefined, { maximumFractionDigits: 1 })} min`;
}

type MediaTableRow = MediaAggregate & { lastUsed?: number };

function mediaColumns(section: MediaSection): UsageColumn<MediaTableRow>[] {
  const output: UsageColumn<MediaTableRow> = section === 'image'
    ? { key: 'output', label: 'Images', strong: true, value: row => row.outputImageCount, render: row => row.outputImageCount.toLocaleString() }
    : section === 'music'
      ? { key: 'output', label: 'Audio', strong: true, value: row => row.outputAudioSeconds, render: row => formatAudio(row.outputAudioSeconds) }
      : { key: 'output', label: 'Videos', strong: true, value: row => row.successful, render: row => row.successful.toLocaleString() };
  return [
    { key: 'requests', label: 'Requests', value: row => row.requests, render: row => row.requests.toLocaleString() },
    successColumn<MediaTableRow>(row => row.successful),
    { key: 'duration', label: 'Processing time', value: row => row.durationMs, render: row => formatDuration(row.durationMs) },
    lastUsedColumn<MediaTableRow>(row => row.lastUsed),
    output,
  ];
}

export const MediaGenerationUsagePage: React.FC<{ section: MediaSection }> = ({
  section,
}) => {
  const { status, models } = useGateway();
  const [range, setRange] = useState<TokenRange>('all');
  const label = sectionLabel(section);
  const lifetime = useMemo(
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
  const buckets = useMemo(
    () => selectBuckets(range, monthly, daily, hourly),
    [range, monthly, daily, hourly],
  );
  const summaryRows: MediaUsageRow[] = range === 'all' ? lifetime : buckets;
  const totals = useMemo(() => aggregate(summaryRows), [summaryRows]);
  const perModel = useMemo(() => groupByModel(summaryRows), [summaryRows]);
  const tableRows = useMemo(
    () => perModel.map(row => ({ ...row, lastUsed: lifetime.find(item => item.model === row.model)?.lastTimestampUnixMs })),
    [perModel, lifetime],
  );
  const failed = Math.max(0, totals.requests - totals.successful);
  const averageMs = totals.successful ? totals.durationMs / totals.successful : 0;
  const chart = useMemo(() => {
    const labels = Array.from(new Set(buckets.map(row => row.bucket))).sort();
    return {
      labels,
      requests: labels.map(bucket => buckets
        .filter(row => row.bucket === bucket)
        .reduce((sum, row) => sum + row.requests, 0)),
    };
  }, [buckets]);
  const modalities = section === 'image' ? ['image'] : section === 'music' ? ['audio_generation'] : ['video_generation'];

  return (
    <div className="space-y-8">
      <UsageHeader
        label={`${label} usage`}
        range={range}
        onRange={setRange}
        headline={section === 'image'
          ? `${totals.outputImageCount.toLocaleString()} image${totals.outputImageCount === 1 ? '' : 's'} generated ${USAGE_RANGE_PHRASE[range]}`
          : section === 'music'
            ? `${formatAudio(totals.outputAudioSeconds)} of music generated ${USAGE_RANGE_PHRASE[range]}`
            : `${totals.successful.toLocaleString()} video${totals.successful === 1 ? '' : 's'} generated ${USAGE_RANGE_PHRASE[range]}`}
        detail={`${totals.requests.toLocaleString()} request${totals.requests === 1 ? '' : 's'}${failed ? `, ${failed} failed` : ''}, averaging ${formatDuration(averageMs)} each. Totals come from the persisted SQL ledger.`}
      />

      <Panel>
        <SectionTitle title="Request volume" aside={TOKEN_RANGE_LABELS[range]} />
        <UsageLineChart
          labels={chart.labels.map(bucketLabel)}
          series={[{
            label,
            color: 'rgb(var(--series-1))',
            values: chart.requests,
          }]}
          ariaLabel={`${label} generation requests for ${TOKEN_RANGE_LABELS[range]}`}
        />
      </Panel>

      <UsageTable
        label={label.toLowerCase()}
        aside={TOKEN_RANGE_LABELS[range]}
        rows={tableRows}
        columns={mediaColumns(section)}
        share={row => row.requests}
        emptyTitle={`No persisted ${label.toLowerCase()} usage`}
      />

      <MediaJobsPanel
        modalities={modalities}
        title={`${label} history`}
        emptyTitle={`No ${label.toLowerCase()} attempts yet`}
        emptyDetail={`${label} generation attempts and downloadable outputs appear here.`}
        showEmpty
      />
    </div>
  );
};
