import { describe, expect, it } from 'vitest';
import { parseRoute } from '../routes';
import { toDecisionQuestions } from './DecisionPage';

const draft = (type: 'predicate' | 'choice' | 'score', instructions: string, options = '') => ({ id: 1, type, instructions, options });

describe('toDecisionQuestions', () => {
  it('builds the /v1/decisions shape from editor rows', () => {
    expect(toDecisionQuestions([
      draft('predicate', ' Asks for a refund. '),
      draft('choice', 'Team?', 'billing\n\n technical '),
      draft('score', 'Anger?', 'calm\nangry'),
    ])).toEqual([
      { type: 'predicate', instructions: 'Asks for a refund.' },
      { type: 'choice', instructions: 'Team?', choices: [{ value: 'billing' }, { value: 'technical' }] },
      { type: 'score', instructions: 'Anger?', levels: [{ label: 'calm' }, { label: 'angry' }] },
    ]);
  });

  it('rejects inputs the gateway would refuse', () => {
    expect(toDecisionQuestions([])).toBe('Add at least one question.');
    expect(toDecisionQuestions([draft('predicate', '  ')])).toBe('Question 1 needs instructions.');
    expect(toDecisionQuestions([draft('choice', 'Team?', 'billing')])).toBe('Question 1 needs 2 to 255 choices.');
    expect(toDecisionQuestions([draft('choice', 'Team?', 'a\na')])).toBe('Question 1 has duplicate choices.');
    expect(toDecisionQuestions([draft('score', 'Level?', Array.from({ length: 11 }, (_, i) => `l${i}`).join('\n'))]))
      .toBe('Question 1 needs 2 to 10 levels, lowest first.');
    expect(toDecisionQuestions([draft('score', 'Level?', 'low\nlow')])).toBe('Question 1 has duplicate levels.');
  });

  it('routes #generate/decision to the decision page', () => {
    expect(parseRoute('#generate/decision')).toEqual({ page: 'generate', kind: 'decision' });
  });
});
