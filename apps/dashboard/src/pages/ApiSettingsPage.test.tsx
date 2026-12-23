import React from 'react';
import { renderToStaticMarkup } from 'react-dom/server';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { copyText } from '../utils';
import { ApiSettingsPage } from './ApiSettingsPage';

afterEach(() => {
  vi.unstubAllGlobals();
});

describe('API settings page', () => {
  it('exposes public access and managed-key controls without exposing secrets', () => {
    const html = renderToStaticMarkup(<ApiSettingsPage />);
    expect(html).toContain('API Settings');
    expect(html).toContain('Allow public API traffic');
    expect(html).toContain('-999999');
    expect(html).toContain('Create API key');
    expect(html).toContain('Managed API keys');
    expect(html).not.toContain('auth.token');
  });

  it('copies a key without navigator.clipboard and reports when it cannot', async () => {
    const area = { value: '', style: {}, select: vi.fn(), remove: vi.fn() };
    const execCommand = vi.fn(() => true);
    vi.stubGlobal('navigator', {});
    vi.stubGlobal('document', { createElement: () => area, body: { append: vi.fn() }, execCommand });

    expect(await copyText('sk-test')).toBe(true);
    expect(area.value).toBe('sk-test');
    expect(area.remove).toHaveBeenCalledOnce();

    execCommand.mockReturnValue(false);
    expect(await copyText('sk-test')).toBe(false);
  });
});
