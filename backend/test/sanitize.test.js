import test from 'node:test';
import assert from 'node:assert/strict';
import { sanitizeEvaluation, sanitizeProblem } from '../src/services/sanitize.js';

test('a problem is sent without its hidden test cases', () => {
  const problem = {
    id: 'p1',
    title: 'Two Sum',
    sampleTestCases: [{ id: 's1', input: '1', expectedOutput: '1' }],
    hiddenTestCases: [{ id: 'h1', input: 'secret-in', expectedOutput: 'secret-out' }]
  };
  const sent = sanitizeProblem(problem);
  assert.equal(sent.hiddenTestCaseCount, 1);
  assert.equal(sent.sampleTestCases.length, 1);
  assert.doesNotMatch(JSON.stringify(sent), /secret/);
});

test('hidden test details are masked, sample details are kept', () => {
  const masked = sanitizeEvaluation({
    status: 'WRONG_ANSWER',
    details: [
      { id: 's1', isHidden: false, passed: true, input: '1', expectedOutput: '1', actualOutput: '1' },
      { id: 'h1', isHidden: true, passed: false, input: 'secret-in', expectedOutput: 'secret-out', actualOutput: 'secret-try' }
    ]
  });
  assert.equal(masked.details[0].input, '1');
  assert.equal(masked.details[1].passed, false);
  assert.doesNotMatch(JSON.stringify(masked), /secret/);
});
