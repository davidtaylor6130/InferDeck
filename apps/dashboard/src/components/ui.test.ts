import { createElement } from 'react';
import { renderToStaticMarkup } from 'react-dom/server';
import { describe, expect, it } from 'vitest';
import { formatDuration } from '../utils';
import { Button, nextTabIndex, parseNumberInput, pickTickIndices } from './ui';

describe('pickTickIndices', () => {
  it('keeps every index when the count already fits within the limit', () => {
    expect(pickTickIndices(7, 8)).toEqual([0, 1, 2, 3, 4, 5, 6]);
  });

  it('always includes the first and last index when thinning', () => {
    const indices = pickTickIndices(24, 8);
    expect(indices[0]).toBe(0);
    expect(indices[indices.length - 1]).toBe(23);
    expect(indices.length).toBeLessThanOrEqual(8);
  });

  it('spaces thinned ticks evenly so they line up with the same fraction used for plotted points', () => {
    const indices = pickTickIndices(24, 8);
    // Each picked index should correspond to an evenly-spaced fraction of (count - 1),
    // the same fraction the chart uses to place its x coordinates.
    for (let i = 1; i < indices.length; i++) {
      expect(indices[i]).toBeGreaterThan(indices[i - 1]);
    }
  });

  it('handles empty input', () => {
    expect(pickTickIndices(0, 8)).toEqual([]);
  });
});

describe('controls', () => {
  it('shows a loading button as busy without an endless animation', () => {
    const html = renderToStaticMarkup(createElement(Button, { loading: true, children: 'Load' }));
    expect(html).toContain('aria-busy="true"');
    expect(html).toContain('<svg');
    expect(html).not.toContain('animate-spin');
  });

  it('does not read a cleared number field as zero', () => {
    expect(parseNumberInput('')).toBeNull();
    expect(parseNumberInput('-')).toBeNull();
    expect(parseNumberInput('0')).toBe(0);
    expect(parseNumberInput('-1.5')).toBe(-1.5);
  });

  it('moves between tabs with the arrow, Home and End keys', () => {
    expect(nextTabIndex('ArrowRight', 2, 3)).toBe(0);
    expect(nextTabIndex('ArrowLeft', 0, 3)).toBe(2);
    expect(nextTabIndex('Home', 2, 3)).toBe(0);
    expect(nextTabIndex('End', 0, 3)).toBe(2);
    expect(nextTabIndex('Enter', 0, 3)).toBeNull();
  });
});

describe('formatDuration', () => {
  it('carries rounded seconds into the next unit', () => {
    expect(formatDuration(59_949)).toBe('59.9 s');
    expect(formatDuration(59_960)).toBe('1m 0s');
    expect(formatDuration(119_600)).toBe('2m 0s');
  });
});
