/* esp-macro 页面公共工具（index.html / rclick.html 共用）
 * 纯函数部分可在 Node 里 require 做单测：node tests/test_common.mjs
 */
(function (root) {
  'use strict';

  function $(id) { return document.getElementById(id); }

  function setStatus(id, text, kind) {
    var el = $(id);
    el.textContent = text;
    el.classList.toggle('ok', kind === 'ok');
    el.classList.toggle('err', kind === 'err');
  }

  function setConn(text, state) {
    $('connText').textContent = text;
    $('connChip').setAttribute('data-state', state || 'idle');
  }

  // 顶部通知条（ms 可选；index 6000，rclick 8000）
  function notice(msg, ms) {
    var el = $('notice');
    if (!msg) { el.hidden = true; el.textContent = ''; return; }
    el.textContent = msg;
    el.hidden = false;
    clearTimeout(notice._t);
    notice._t = setTimeout(function () { el.hidden = true; }, ms || 6000);
  }

  // 当前页面所在目录对应的 WS 地址（公网 /macro/、局域网 / 都成立）
  function wsUrl(path) {
    var proto = location.protocol === 'https:' ? 'wss:' : 'ws:';
    var base = path || location.pathname.replace(/[^/]*$/, '');
    return proto + '//' + location.host + base;
  }

  // ── 自动输入：ASCII 键位表（US 布局）────────────────────────────
  var TYPE_SYM = {
    '-': '-', '=': '=', '[': '[', ']': ']', '\\': '\\', ';': ';',
    "'": "'", '`': '`', ',': ',', '.': '.', '/': '/', '\n': 'enter', '\t': 'tab'
  };
  var SHIFT_SYM = {
    '!': '1', '@': '2', '#': '3', '$': '4', '%': '5', '^': '6', '&': '7', '*': '8',
    '(': '9', ')': '0', '_': '-', '+': '=', '{': '[', '}': ']', '|': '\\',
    ':': ';', '"': "'", '<': ',', '>': '.', '?': '/', '~': '`'
  };
  function typeChar(ch) {
    if (ch === ' ') return 'space';
    if (ch >= 'A' && ch <= 'Z') return 'shift+' + ch.toLowerCase();
    if (ch >= 'a' && ch <= 'z') return ch;
    if (ch >= '0' && ch <= '9') return ch;
    if (SHIFT_SYM[ch]) return 'shift+' + SHIFT_SYM[ch];
    return TYPE_SYM[ch] || null;
  }

  function utf8Len(s) { return new TextEncoder().encode(s).length; }

  // 按 UTF-8 字节上限切分（不会切坏多字节字符 / 代理对）
  function splitTextByBytes(s, maxBytes) {
    var parts = [], cur = '', curB = 0;
    for (var i = 0; i < s.length; ) {
      var ch = String.fromCodePoint(s.codePointAt(i));
      var b = utf8Len(ch);
      if (cur && curB + b > maxBytes) { parts.push(cur); cur = ''; curB = 0; }
      cur += ch; curB += b; i += ch.length;
    }
    if (cur) parts.push(cur);
    return parts;
  }

  var api = {
    $: $, setStatus: setStatus, setConn: setConn, notice: notice, wsUrl: wsUrl,
    typeChar: typeChar, utf8Len: utf8Len, splitTextByBytes: splitTextByBytes
  };
  if (typeof module !== 'undefined' && module.exports) module.exports = api;  // Node 单测
  root.MacroUI = api;
})(typeof window !== 'undefined' ? window : globalThis);
