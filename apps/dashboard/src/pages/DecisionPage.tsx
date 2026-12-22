import React, { useEffect, useMemo, useRef, useState } from 'react';
import { decide, type DecisionAnswer, type DecisionQuestion, type DecisionResponse } from '../api';
import { Badge, Button, EmptyState, GroupList, Notice, PageHeader } from '../components/ui';
import { useGateway } from '../gateway';
import { LEAVE_GENERATION, useLeaveGuard } from '../navigationGuard';
import type { ModelInfo } from '../types';

type QuestionType = DecisionQuestion['type'];

/** Editable question row. Options are one per line for choice and score questions. */
export interface DraftQuestion {
  id: number;
  type: QuestionType;
  instructions: string;
  options: string;
}

const TYPE_LABEL: Record<QuestionType, string> = { predicate: 'Yes or no', choice: 'Choice', score: 'Score' };

const EXAMPLE_INPUT = 'I was charged twice and I want my money back.';
const EXAMPLE_QUESTIONS: DraftQuestion[] = [
  { id: 1, type: 'predicate', instructions: 'The customer is asking for a refund.', options: '' },
  { id: 2, type: 'choice', instructions: 'Which team should handle this?', options: 'billing\ntechnical\nsales' },
  { id: 3, type: 'score', instructions: 'How upset is the customer?', options: 'calm\nannoyed\nvery upset' },
];

export function decisionModels(models: ModelInfo[]): ModelInfo[] {
  return models.filter(model => model.modality === 'decision' || model.capabilities?.includes('decisions'));
}

const optionLines = (text: string) => text.split('\n').map(line => line.trim()).filter(Boolean);

/**
 * Converts editor rows to the /v1/decisions question shape, or returns the first
 * problem as a sentence. Limits mirror decisions_routes.ipp.
 */
export function toDecisionQuestions(drafts: DraftQuestion[]): DecisionQuestion[] | string {
  if (drafts.length === 0) return 'Add at least one question.';
  const questions: DecisionQuestion[] = [];
  for (const [index, draft] of drafts.entries()) {
    const instructions = draft.instructions.trim();
    if (!instructions) return `Question ${index + 1} needs instructions.`;
    if (draft.type === 'predicate') {
      questions.push({ type: 'predicate', instructions });
      continue;
    }
    const lines = optionLines(draft.options);
    if (draft.type === 'choice') {
      if (lines.length < 2 || lines.length > 255) return `Question ${index + 1} needs 2 to 255 choices.`;
      if (new Set(lines).size !== lines.length) return `Question ${index + 1} has duplicate choices.`;
      questions.push({ type: 'choice', instructions, choices: lines.map(value => ({ value })) });
    } else {
      if (lines.length < 2 || lines.length > 10) return `Question ${index + 1} needs 2 to 10 levels, lowest first.`;
      if (new Set(lines).size !== lines.length) return `Question ${index + 1} has duplicate levels.`;
      questions.push({ type: 'score', instructions, levels: lines.map(label => ({ label })) });
    }
  }
  return questions;
}

const percent = (value: number) => `${(value * 100).toFixed(value >= 0.995 || value < 0.005 ? 0 : 1)}%`;

const ProbabilityRow: React.FC<{ label: string; value: number; top: boolean }> = ({ label, value, top }) => (
  <div className="grid grid-cols-[minmax(0,9rem)_1fr_3.5rem] items-center gap-3 text-sm">
    <span className={`truncate ${top ? 'text-text-primary' : 'text-text-secondary'}`}>{label}</span>
    <span className="h-1.5 overflow-hidden rounded-full bg-elevated-slate">
      <span className={`block h-full rounded-full ${top ? 'bg-queue-blue' : 'bg-text-muted/50'}`} style={{ width: `${Math.max(0, Math.min(1, value)) * 100}%` }} />
    </span>
    <span className="tabular text-right text-text-secondary">{percent(value)}</span>
  </div>
);

const AnswerView: React.FC<{ question: DraftQuestion; answer: DecisionAnswer }> = ({ question, answer }) => {
  const rows = answer.type === 'predicate'
    ? [{ label: 'Yes', value: answer.probability }, { label: 'No', value: 1 - answer.probability }]
    : answer.type === 'choice'
      ? answer.probabilities.map(item => ({ label: String(item.value), value: item.probability }))
      : answer.probabilities.map(item => ({ label: item.label, value: item.probability }));
  const best = Math.max(...rows.map(row => row.value));
  const headline = answer.type === 'predicate'
    ? `${answer.probability >= 0.5 ? 'Yes' : 'No'}, ${percent(Math.max(answer.probability, 1 - answer.probability))}`
    : answer.type === 'choice'
      ? `${String(answer.choice)}, ${percent(answer.confidence)} confidence`
      : `${answer.score.toFixed(2)} of ${rows.length - 1}, ${percent(answer.confidence)} confidence`;
  return (
    <article className="space-y-2.5 px-4 py-3.5">
      <div className="flex flex-wrap items-baseline justify-between gap-x-4 gap-y-1">
        <h3 className="min-w-0 text-sm text-text-secondary">{question.instructions}</h3>
        <span className="tabular text-sm font-semibold text-text-primary">{headline}</span>
      </div>
      <div className="space-y-1.5">
        {rows.map((row, rowIndex) => <ProbabilityRow key={rowIndex} label={row.label} value={row.value} top={row.value === best} />)}
      </div>
    </article>
  );
};

/** Generate › Decision. Runs the selected decision model against typed questions. */
export const DecisionPage: React.FC = () => {
  const { connection, models } = useGateway();
  const deciders = useMemo(() => decisionModels(models), [models]);
  const [model, setModel] = useState('');
  const [input, setInput] = useState(EXAMPLE_INPUT);
  const [drafts, setDrafts] = useState<DraftQuestion[]>(EXAMPLE_QUESTIONS);
  const [running, setRunning] = useState(false);
  const [error, setError] = useState('');
  const [result, setResult] = useState<{ response: DecisionResponse; questions: DraftQuestion[]; elapsedMs: number } | null>(null);
  const controller = useRef<AbortController | null>(null);
  const nextId = useRef(EXAMPLE_QUESTIONS.length + 1);

  useEffect(() => {
    if (deciders.some(entry => entry.id === model)) return;
    setModel(deciders.find(entry => entry.runtime_available !== false)?.id ?? deciders[0]?.id ?? '');
  }, [deciders, model]);
  useLeaveGuard(running, LEAVE_GENERATION);
  useEffect(() => () => controller.current?.abort(), []);

  const selected = deciders.find(entry => entry.id === model);
  const questions = toDecisionQuestions(drafts);
  const canRun = connection === 'connected' && Boolean(selected) && selected?.runtime_available !== false &&
    input.trim().length > 0 && typeof questions !== 'string' && !running;

  const update = (id: number, patch: Partial<DraftQuestion>) =>
    setDrafts(current => current.map(draft => draft.id === id ? { ...draft, ...patch } : draft));

  const submit = async (event: React.FormEvent) => {
    event.preventDefault();
    if (!canRun || typeof questions === 'string') return;
    const active = new AbortController();
    controller.current = active;
    setRunning(true);
    setError('');
    const started = performance.now();
    try {
      const response = await decide({ model, input: input.trim(), questions }, active.signal);
      setResult({ response, questions: drafts, elapsedMs: performance.now() - started });
    } catch (reason) {
      const aborted = reason instanceof DOMException && reason.name === 'AbortError';
      setError(aborted ? 'The decision request was cancelled.' : reason instanceof Error ? reason.message : 'The decision request failed.');
    } finally {
      if (controller.current === active) controller.current = null;
      setRunning(false);
    }
  };

  const state = !selected || selected.runtime_available === false
    ? { label: 'Runtime unavailable', tone: 'critical' as const }
    : selected.loaded ? { label: 'Loaded', tone: 'good' as const } : { label: 'Loads on request', tone: 'info' as const };

  return (
    <div className="space-y-8">
      <PageHeader
        title="Decide"
        subtitle="Ask typed questions about a text and get calibrated probabilities instead of generated text."
        actions={<Badge label={state.label} tone={state.tone} />}
      />
      <div className="grid items-start gap-6 lg:grid-cols-[minmax(0,1.2fr)_minmax(320px,0.8fr)]">
        <section className="min-w-0 space-y-3" aria-label="Answers">
          {result ? (
            <>
              <GroupList aria-label="Decision answers">
                {result.response.answers.map((answer, index) => (
                  <AnswerView key={result.questions[index]?.id ?? index} question={result.questions[index]} answer={answer} />
                ))}
              </GroupList>
              <p className="tabular px-1 text-xs text-text-muted">
                {result.response.model}, {result.response.usage.input_tokens.toLocaleString()} input tokens, {Math.round(result.elapsedMs).toLocaleString()} ms
              </p>
            </>
          ) : (
            <EmptyState title="No answers yet" detail="Run the questions and the probabilities appear here." />
          )}
        </section>
        <section className="min-w-0 lg:sticky lg:top-4" aria-label="Questions">
          {deciders.length === 0 ? (
            <Notice tone="critical" role="alert">
              No decision model is configured. <a href="#store/decision" className="underline underline-offset-2">Get a decision model</a>.
            </Notice>
          ) : (
            <form className="space-y-4" onSubmit={submit}>
              <div className="rounded-md border border-border-slate bg-panel-slate p-4">
                <label className="block text-xs font-medium text-text-muted" htmlFor="decision-model">Model
                  <select id="decision-model" value={model} onChange={event => setModel(event.target.value)} className="mt-1.5 h-10 w-full px-3 text-sm text-text-primary">
                    {deciders.map(entry => <option key={entry.id} value={entry.id}>{entry.id}{entry.runtime_available === false ? ' (runtime unavailable)' : ''}</option>)}
                  </select>
                </label>
                <label className="mt-3 block text-xs font-medium text-text-muted" htmlFor="decision-input">Input
                  <textarea id="decision-input" value={input} onChange={event => setInput(event.target.value)} rows={4} placeholder="The text the questions are about" className="mt-1.5 w-full resize-y p-3 text-base leading-relaxed text-text-primary" />
                </label>
              </div>
              <GroupList aria-label="Question list">
                {drafts.map((draft, index) => (
                  <fieldset key={draft.id} className="space-y-2 px-3 py-3">
                    <legend className="sr-only">Question {index + 1}</legend>
                    <div className="flex items-center gap-2">
                      <select
                        aria-label={`Question ${index + 1} type`}
                        value={draft.type}
                        onChange={event => update(draft.id, { type: event.target.value as QuestionType })}
                        className="h-8 px-2 text-sm text-text-primary"
                      >
                        {(Object.keys(TYPE_LABEL) as QuestionType[]).map(type => <option key={type} value={type}>{TYPE_LABEL[type]}</option>)}
                      </select>
                      <input
                        aria-label={`Question ${index + 1} instructions`}
                        value={draft.instructions}
                        onChange={event => update(draft.id, { instructions: event.target.value })}
                        placeholder={draft.type === 'predicate' ? 'A statement that is true or false' : 'The question to answer'}
                        className="h-8 min-w-0 flex-1 px-2.5 text-sm text-text-primary"
                      />
                      <button
                        type="button"
                        aria-label={`Remove question ${index + 1}`}
                        onClick={() => setDrafts(current => current.filter(item => item.id !== draft.id))}
                        className="grid h-8 w-8 shrink-0 place-items-center rounded-md text-text-muted hover:bg-elevated-slate hover:text-text-primary"
                      >
                        ×
                      </button>
                    </div>
                    {draft.type !== 'predicate' && (
                      <textarea
                        aria-label={`Question ${index + 1} ${draft.type === 'choice' ? 'choices' : 'levels'}`}
                        value={draft.options}
                        onChange={event => update(draft.id, { options: event.target.value })}
                        rows={3}
                        placeholder={draft.type === 'choice' ? 'One choice per line' : 'One level per line, lowest first'}
                        className="w-full resize-y px-2.5 py-2 text-sm text-text-primary"
                      />
                    )}
                  </fieldset>
                ))}
              </GroupList>
              <Button
                type="button"
                className="w-full"
                disabled={drafts.length >= 400}
                onClick={() => setDrafts(current => [...current, { id: nextId.current++, type: 'predicate', instructions: '', options: '' }])}
              >
                Add question
              </Button>
              <button
                type="submit"
                disabled={!canRun}
                className="inline-flex min-h-10 w-full items-center justify-center gap-2 rounded-md bg-queue-blue text-sm font-semibold text-on-accent hover:bg-queue-blue/90 disabled:opacity-40"
              >
                {running ? 'Deciding…' : 'Decide'}
              </button>
              {running && <Button type="button" tone="danger" className="w-full" onClick={() => controller.current?.abort()}>Cancel request</Button>}
              <div className="space-y-2">
                {typeof questions === 'string' && <p className="px-1 text-xs text-text-muted">{questions}</p>}
                {connection !== 'connected' && <Notice tone="warn" role="status">The gateway must be connected first.</Notice>}
                {error && <Notice tone="critical" role="alert">{error}</Notice>}
              </div>
            </form>
          )}
        </section>
      </div>
    </div>
  );
};
