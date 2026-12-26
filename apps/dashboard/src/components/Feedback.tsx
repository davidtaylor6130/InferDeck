import React, { createContext, useCallback, useContext, useEffect, useMemo, useRef, useState } from 'react';
import { CheckCircleIcon, ExclamationTriangleIcon, InformationCircleIcon, XCircleIcon, XMarkIcon } from '@heroicons/react/20/solid';
import type { Tone } from '../types';

export interface ConfirmOptions {
  title: string;
  detail?: string;
  confirmLabel: string;
  destructive?: boolean;
  /** Serious consequences, shown above the detail. */
  warning?: string[];
  /** A statement the person has to tick before the confirm button works. */
  acknowledge?: string;
  lossLabel?: string;
}

interface Toast {
  id: number;
  message: string;
  detail?: string;
  tone: Tone;
  leaving?: boolean;
}

interface FeedbackValue {
  toast: (message: string, options?: { tone?: Tone; detail?: string }) => void;
  confirm: (options: ConfirmOptions) => Promise<boolean>;
}

const fallback: FeedbackValue = {
  toast: () => {},
  confirm: async options => typeof window !== 'undefined' && window.confirm(`${options.title}${options.detail ? `\n\n${options.detail}` : ''}`),
};

const FeedbackContext = createContext<FeedbackValue>(fallback);
export const useFeedback = () => useContext(FeedbackContext);

const ICONS: Partial<Record<Tone, React.ComponentType<React.SVGProps<SVGSVGElement>>>> = {
  good: CheckCircleIcon,
  warn: ExclamationTriangleIcon,
  critical: XCircleIcon,
};
const ICON_TONE: Partial<Record<Tone, string>> = {
  good: 'text-success-green',
  warn: 'text-warning-amber',
  critical: 'text-danger-rose',
};

export const FeedbackProvider: React.FC<{ children: React.ReactNode }> = ({ children }) => {
  const [toasts, setToasts] = useState<Toast[]>([]);
  const [pending, setPending] = useState<(ConfirmOptions & { id: number; closing?: boolean }) | null>(null);
  const nextId = useRef(1);
  const answer = useRef<((value: boolean) => void) | null>(null);

  const dismiss = useCallback((id: number) => {
    setToasts(current => current.map(item => (item.id === id ? { ...item, leaving: true } : item)));
    window.setTimeout(() => setToasts(current => current.filter(item => item.id !== id)), 200);
  }, []);

  const toast = useCallback<FeedbackValue['toast']>((message, options = {}) => {
    const id = nextId.current++;
    setToasts(current => [{ id, message, detail: options.detail, tone: options.tone ?? 'good' }, ...current].slice(0, 3));
    window.setTimeout(() => dismiss(id), options.tone === 'critical' ? 8000 : 4500);
  }, [dismiss]);

  const confirm = useCallback<FeedbackValue['confirm']>(options => new Promise(resolve => {
    // A question replaced by a newer one counts as declined, so nobody waits on it forever.
    answer.current?.(false);
    answer.current = resolve;
    setPending({ ...options, id: nextId.current++ });
  }), []);

  const settle = useCallback((value: boolean) => {
    if (!answer.current) return;
    answer.current(value);
    answer.current = null;
    setPending(current => current && { ...current, closing: true });
    window.setTimeout(() => setPending(current => (current?.closing ? null : current)), 180);
  }, []);

  const value = useMemo(() => ({ toast, confirm }), [toast, confirm]);

  return (
    <FeedbackContext.Provider value={value}>
      {children}
      <div className="pointer-events-none fixed inset-x-0 bottom-[calc(5rem+env(safe-area-inset-bottom,0px))] z-[60] flex flex-col items-center gap-2 px-4 md:bottom-6 md:right-6 md:left-auto md:items-end" role="status" aria-live="polite">
        {toasts.map(item => {
          const Icon = ICONS[item.tone] ?? InformationCircleIcon;
          return (
            <div key={item.id} className={`pointer-events-auto flex w-full max-w-sm ${item.leaving ? 'animate-toast-out' : 'animate-toast-in'} items-start gap-2.5 rounded-lg border border-border-slate bg-panel-slate px-3.5 py-3 shadow-deck`}>
              <Icon className={`mt-0.5 h-4 w-4 shrink-0 ${ICON_TONE[item.tone] ?? 'text-queue-blue'}`} aria-hidden="true" />
              <div className="min-w-0 flex-1">
                <p className="text-sm font-medium text-text-primary">{item.message}</p>
                {item.detail && <p className="mt-0.5 break-words text-xs text-text-muted">{item.detail}</p>}
              </div>
              <button type="button" aria-label="Dismiss" onClick={() => dismiss(item.id)} className="-mr-1 rounded p-0.5 text-text-muted hover:text-text-primary">
                <XMarkIcon className="h-4 w-4" aria-hidden="true" />
              </button>
            </div>
          );
        })}
      </div>
      {pending && <ConfirmSheet key={pending.id} options={pending} closing={Boolean(pending.closing)} onSettle={settle} />}
    </FeedbackContext.Provider>
  );
};

const ConfirmSheet: React.FC<{ options: ConfirmOptions; closing: boolean; onSettle: (value: boolean) => void }> = ({ options, closing, onSettle }) => {
  const confirmRef = useRef<HTMLButtonElement>(null);
  const cancelRef = useRef<HTMLButtonElement>(null);
  const tickRef = useRef<HTMLInputElement>(null);
  const [ticked, setTicked] = useState(false);

  useEffect(() => {
    const previous = document.activeElement as HTMLElement | null;
    (options.destructive ? cancelRef : confirmRef).current?.focus();
    return () => { if (document.activeElement === document.body) previous?.focus?.(); };
  }, [options.destructive]);

  useEffect(() => {
    const onKey = (event: KeyboardEvent) => {
      if (event.key === 'Escape') onSettle(false);
      if (event.key !== 'Tab') return;
      event.preventDefault();
      const stops = [tickRef.current, cancelRef.current, confirmRef.current].filter((item): item is HTMLInputElement & HTMLButtonElement => item !== null && !item.disabled);
      const index = stops.indexOf(document.activeElement as HTMLInputElement & HTMLButtonElement);
      stops[(index + (event.shiftKey ? stops.length - 1 : 1)) % stops.length]?.focus();
    };
    window.addEventListener('keydown', onKey);
    return () => window.removeEventListener('keydown', onKey);
  }, [onSettle]);

  return (
    <div
      className={`fixed inset-0 z-[70] flex ${closing ? 'animate-fade-out' : 'animate-fade-in'} items-end justify-center bg-black/40 p-3 sm:items-center`}
      onMouseDown={event => { if (event.target === event.currentTarget) onSettle(false); }}
    >
      <div role="alertdialog" aria-modal="true" aria-labelledby="confirm-title" aria-describedby={options.warning ? 'confirm-warning' : options.detail ? 'confirm-detail' : undefined} className={`w-full ${options.warning ? 'max-w-md' : 'max-w-sm'} ${closing ? 'animate-sheet-down' : 'animate-sheet-up'} rounded-lg bg-panel-slate p-5 shadow-deck`}>
        <h2 id="confirm-title" className={`text-base font-semibold ${options.warning ? 'flex items-start gap-2 text-danger-rose' : 'text-text-primary'}`}>
          {options.warning && <ExclamationTriangleIcon className="mt-0.5 h-5 w-5 shrink-0" aria-hidden="true" />}
          {options.title}
        </h2>
        {options.warning && (
          <div id="confirm-warning" className="mt-3 space-y-2 rounded-md bg-danger-rose/10 px-3 py-2.5 text-sm text-text-primary">
            {options.warning.map(line => <p key={line} className="break-words">{line}</p>)}
          </div>
        )}
        {options.detail && <p id="confirm-detail" className={options.warning ? 'mt-3 text-sm text-text-secondary' : 'mt-1.5 text-sm text-text-secondary'}>{options.detail}</p>}
        {options.acknowledge && (
          <label className="mt-4 flex cursor-pointer items-start gap-2.5 text-sm text-text-primary">
            <input ref={tickRef} type="checkbox" className="mt-0.5 h-4 w-4 shrink-0" checked={ticked} onChange={event => setTicked(event.target.checked)} />
            {options.acknowledge}
          </label>
        )}
        <div className="mt-5 flex flex-col-reverse gap-2 sm:flex-row sm:justify-end">
          <button ref={cancelRef} type="button" onClick={() => onSettle(false)} className="min-h-10 rounded-md border border-line-strong px-4 text-sm font-medium text-text-primary hover:bg-elevated-slate sm:min-h-9">Cancel</button>
          <button
            ref={confirmRef}
            type="button"
            disabled={Boolean(options.acknowledge) && !ticked}
            onClick={() => onSettle(true)}
            className={`min-h-10 rounded-md px-4 text-sm font-semibold disabled:cursor-not-allowed disabled:opacity-40 sm:min-h-9 ${options.destructive ? 'bg-danger-rose text-white hover:bg-danger-rose/90' : 'bg-queue-blue text-on-accent hover:bg-queue-blue/90'}`}
          >
            {options.confirmLabel}
          </button>
        </div>
      </div>
    </div>
  );
};
