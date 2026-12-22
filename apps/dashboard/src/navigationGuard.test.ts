import { afterEach, expect, it, vi } from 'vitest';
import { LEAVE_GENERATION, guardNavigation, setLeaveGuard } from './navigationGuard';

afterEach(() => {
  setLeaveGuard(null);
  vi.unstubAllGlobals();
});

it('leaves an unguarded page at once and a guarded page only after a yes', async () => {
  const replaceState = vi.fn();
  vi.stubGlobal('history', { replaceState });
  const proceed = vi.fn();
  const confirm = vi.fn(async () => false);

  void guardNavigation('#generate/video', '#home', confirm, proceed);
  expect(proceed).toHaveBeenCalledTimes(1);
  expect(confirm).not.toHaveBeenCalled();

  setLeaveGuard(LEAVE_GENERATION);
  await guardNavigation('#generate/video', '#home', confirm, proceed);
  expect(confirm).toHaveBeenCalledWith(LEAVE_GENERATION);
  expect(proceed).toHaveBeenCalledTimes(1);
  expect(replaceState.mock.calls.map(call => call[2])).toEqual(['#generate/video']);

  confirm.mockResolvedValueOnce(true);
  await guardNavigation('#generate/video', '#home', confirm, proceed);
  expect(proceed).toHaveBeenCalledTimes(2);
  expect(replaceState.mock.lastCall?.[2]).toBe('#home');
});
