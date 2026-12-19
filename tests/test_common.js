// 页面公共纯函数单测：node --test tests/test_common.js
const test = require('node:test');
const assert = require('node:assert');
const M = require('../server/web/common.js');

test('typeChar: ASCII 键位表', () => {
  assert.equal(M.typeChar('a'), 'a');
  assert.equal(M.typeChar('A'), 'shift+a');
  assert.equal(M.typeChar('1'), '1');
  assert.equal(M.typeChar('!'), 'shift+1');
  assert.equal(M.typeChar(' '), 'space');
  assert.equal(M.typeChar('\n'), 'enter');
  assert.equal(M.typeChar('\t'), 'tab');
  assert.equal(M.typeChar('中'), null);
  assert.equal(M.typeChar('，'), null);
});

test('utf8Len', () => {
  assert.equal(M.utf8Len('a'), 1);
  assert.equal(M.utf8Len('中'), 3);
  assert.equal(M.utf8Len('😀'), 4);
});

test('splitTextByBytes: 不丢字、不超上限、不切坏多字节', () => {
  const s = '汉'.repeat(1000);
  const p = M.splitTextByBytes(s, 800);
  assert.equal(p.join(''), s);
  assert.ok(p.every(x => M.utf8Len(x) <= 800));
  assert.deepEqual(p.map(x => M.utf8Len(x)), [798, 798, 798, 606]);

  const e = '😀a'.repeat(20);
  const pe = M.splitTextByBytes(e, 10);
  assert.equal(pe.join(''), e);
  assert.ok(pe.every(x => M.utf8Len(x) <= 10));
});

test('splitTextByBytes: 空字符串', () => {
  assert.deepEqual(M.splitTextByBytes('', 800), []);
});
