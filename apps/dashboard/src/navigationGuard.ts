import { useEffect } from 'react';
import type { ConfirmOptions } from './components/Feedback';

/** Shown by the generation pages, which abort their request when they unmount. */
export const LEAVE_GENERATION: ConfirmOptions = {
  title: 'Stop this generation?',
  detail: 'Leaving this page cancels the running request.',
  confirmLabel: 'Stop and leave',
  destructive: true,
};

let guard: ConfirmOptions | null = null;
let asking = false;

export function setLeaveGuard(options: ConfirmOptions | null): void {
  guard = options;
}

/** Asks before the current page is left, by link, back button, reload or tab close, while `active` is true. */
export function useLeaveGuard(active: boolean, options: ConfirmOptions): void {
  useEffect(() => {
    if (!active) return;
    const beforeUnload = (event: BeforeUnloadEvent) => event.preventDefault();
    setLeaveGuard(options);
    window.addEventListener('beforeunload', beforeUnload);
    return () => {
      setLeaveGuard(null);
      window.removeEventListener('beforeunload', beforeUnload);
    };
  }, [active, options]);
}

/** Stamps the history entry on screen, so a new entry from a link can be told apart from Back and Forward. */
export function markEntryShown(): void {
  if (history.state === null) history.replaceState({ shown: true }, '');
}

/**
 * Runs `proceed` straight away unless a page asked to be guarded. The hash has already changed
 * by then, so the old page is put back while the question is open, without losing a history entry.
 */
export async function guardNavigation(
  currentUrl: string,
  nextUrl: string,
  confirm: (options: ConfirmOptions) => Promise<boolean>,
  proceed: () => void,
): Promise<void> {
  if (!guard) {
    proceed();
    return;
  }
  if (history.state === null) history.back();
  else history.pushState({ shown: true }, '', currentUrl);
  if (asking) return;
  asking = true;
  try {
    if (!await confirm(guard)) return;
    history.pushState({ shown: true }, '', nextUrl);
    proceed();
  } finally {
    asking = false;
  }
}
