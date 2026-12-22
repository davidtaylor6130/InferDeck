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

/**
 * Runs `proceed` straight away unless a page asked to be guarded. The hash has already changed
 * by then, so the old address is put back while the question is open.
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
  history.replaceState(null, '', currentUrl);
  if (asking) return;
  asking = true;
  try {
    if (!await confirm(guard)) return;
    history.replaceState(null, '', nextUrl);
    proceed();
  } finally {
    asking = false;
  }
}
