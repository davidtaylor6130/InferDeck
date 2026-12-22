import { afterEach, expect, it, vi } from 'vitest';
import { LEAVE_GENERATION, guardNavigation, markEntryShown, setLeaveGuard } from './navigationGuard';

afterEach(() => {
  setLeaveGuard(null);
  vi.unstubAllGlobals();
});

/** Enough of a browser history to check which entries survive. */
function fakeHistory(...urls: string[]) {
  const entries: Array<{ url: string; state: unknown }> = urls.map(url => ({ url, state: { shown: true } }));
  let index = entries.length - 1;
  const push = (state: unknown, url: string) => { entries.splice(index + 1, Infinity, { url, state }); index += 1; };
  vi.stubGlobal('history', {
    get state() { return entries[index].state; },
    back: () => { index -= 1; },
    pushState: (state: unknown, _: string, url: string) => push(state, url),
    replaceState: (state: unknown) => { entries[index].state = state; },
  });
  return {
    back: () => { index -= 1; },
    clickLink: (url: string) => push(null, url),
    before: () => entries.slice(0, index + 1).map(entry => entry.url),
  };
}

it('leaves an unguarded page at once and a guarded page only after a yes', async () => {
  const browser = fakeHistory('#home', '#generate/video');
  const proceed = vi.fn();
  const confirm = vi.fn(async () => false);

  browser.clickLink('#models');
  void guardNavigation('#generate/video', '#models', confirm, proceed);
  markEntryShown();
  expect(proceed).toHaveBeenCalledTimes(1);
  expect(confirm).not.toHaveBeenCalled();
  expect(browser.before()).toEqual(['#home', '#generate/video', '#models']);

  setLeaveGuard(LEAVE_GENERATION);
  confirm.mockResolvedValueOnce(true);
  browser.clickLink('#usage');
  await guardNavigation('#models', '#usage', confirm, proceed);
  expect(confirm).toHaveBeenCalledWith(LEAVE_GENERATION);
  expect(proceed).toHaveBeenCalledTimes(2);
  expect(browser.before()).toEqual(['#home', '#generate/video', '#models', '#usage']);
});

it('keeps the history intact when leaving is declined', async () => {
  setLeaveGuard(LEAVE_GENERATION);
  const declined = async () => false;
  const proceed = vi.fn();

  const link = fakeHistory('#home', '#generate/video');
  link.clickLink('#models');
  await guardNavigation('#generate/video', '#models', declined, proceed);
  expect(link.before()).toEqual(['#home', '#generate/video']);

  const back = fakeHistory('#home', '#generate/video');
  back.back();
  await guardNavigation('#generate/video', '#home', declined, proceed);
  expect(back.before()).toEqual(['#home', '#generate/video']);
  expect(proceed).not.toHaveBeenCalled();
});
