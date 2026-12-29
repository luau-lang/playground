import assert from 'node:assert/strict';
import { test } from 'node:test';
import { formatObjectKey } from './objectKey.ts';

test('formats integer table keys as numbers', () => {
  assert.equal(formatObjectKey('1'), '[1]');
  assert.equal(formatObjectKey('-2'), '[-2]');
});

test('keeps identifier keys unquoted', () => {
  assert.equal(formatObjectKey('count'), 'count');
});

test('quotes other string keys', () => {
  assert.equal(formatObjectKey('first-name'), '[\"first-name\"]');
  assert.equal(formatObjectKey('01'), '[\"01\"]');
});
