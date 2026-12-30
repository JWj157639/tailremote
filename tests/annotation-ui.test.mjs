import test from 'node:test';
import assert from 'node:assert/strict';
import {
  ANNOT_STATUS_APPROVED,
  ANNOT_STATUS_FALLBACK,
  ANNOT_STATUS_REJECTED,
  ANNOT_STATUS_REVOKED,
  ANNOT_STATUS_TIMEOUT,
} from '../web/annotation-protocol.js';
import { installAnnotation } from '../web/annotation.js';

function el(id = '') {
  const listeners = new Map();
  const attrs = new Map();
  return {
    id,
    hidden: false,
    disabled: false,
    title: '',
    value: '6',
    dataset: {},
    style: {},
    width: 0,
    height: 0,
    classList: { toggle() {} },
    addEventListener(type, fn) {
      if (!listeners.has(type)) listeners.set(type, []);
      listeners.get(type).push(fn);
    },
    emit(type, event = {}) {
      for (const fn of listeners.get(type) || []) fn(event);
    },
    setAttribute(k, v) { attrs.set(k, v); },
    getAttribute(k) { return attrs.get(k); },
    querySelector(sel) { return sel === '.btnLabel' ? this.label : null; },
    querySelectorAll() { return []; },
    contains() { return false; },
    getBoundingClientRect() { return { left: 0, top: 0, width: 800, height: 600 }; },
    focus() {},
    setPointerCapture() {},
    releasePointerCapture() {},
    getContext() {
      return {
        clearRect() {}, save() {}, restore() {}, setTransform() {},
        beginPath() {}, arc() {}, fill() {}, moveTo() {}, lineTo() {}, stroke() {},
        globalAlpha: 1, strokeStyle: '', fillStyle: '', lineWidth: 1, lineCap: '', lineJoin: '',
      };
    },
    label: { textContent: '' },
  };
}

function setup() {
  const nodes = new Map();
  for (const id of ['annotateCanvas', 'annotateTools', 'annotateButton', 'annotateWidth']) {
    nodes.set(id, el(id));
  }
  const stage = el('stage');
  const video = el('screen');
  const sent = [];
  const toasts = [];
  const globals = {
    document: { getElementById: (id) => nodes.get(id) || null },
    window: { devicePixelRatio: 1, addEventListener() {} },
    requestAnimationFrame: (fn) => { fn(0); return 1; },
    cancelAnimationFrame() {},
    ResizeObserver: class { observe() {} },
  };
  const saved = {};
  for (const [k, v] of Object.entries(globals)) {
    saved[k] = globalThis[k];
    globalThis[k] = v;
  }
  const zoom = {
    frame: { left: 0, top: 0, width: 800, height: 600 },
    viewport: { left: 0, top: 0, width: 800, height: 600 },
  };
  const annotation = installAnnotation({
    stage, video, zoom,
    getCurrent: () => ({ sendAnnotation: (bytes) => { sent.push(bytes); return true; } }),
    showToast: (msg) => toasts.push(msg),
    t: (key) => key,
  });
  const restore = () => {
    for (const [k, v] of Object.entries(saved)) {
      if (v === undefined) delete globalThis[k];
      else globalThis[k] = v;
    }
  };
  const evt = (overrides = {}) => ({
    button: 0, pointerId: 1, clientX: 100, clientY: 100,
    stopPropagation() {}, preventDefault() {},
    ...overrides,
  });
  return { annotation, nodes, stage, sent, toasts, evt, restore };
}

test('annotation request waits for approval before sending strokes', () => {
  const { annotation, nodes, stage, sent, evt, restore } = setup();
  try {
    assert.equal(annotation.state, 'idle');
    nodes.get('annotateButton').emit('click');
    assert.equal(annotation.state, 'pending');
    assert.deepEqual(Array.from(sent[0]), [0x0e]);

    // Strokes while pending are ignored by the viewer.
    stage.emit('pointerdown', evt());
    assert.equal(sent.length, 1);

    annotation.onStatus(ANNOT_STATUS_APPROVED);
    assert.equal(annotation.state, 'active');
    assert.equal(nodes.get('annotateTools').hidden, false);

    stage.emit('pointerdown', evt());
    stage.emit('pointermove', evt({ clientX: 120, clientY: 140 }));
    stage.emit('pointerup', evt({ clientX: 120, clientY: 140 }));
    assert.equal(sent[1][0], 0x0a); // begin
    assert.equal(sent[2][0], 0x0b); // points
    assert.equal(sent[sent.length - 1][0], 0x0c); // end

    annotation.onStatus(ANNOT_STATUS_REVOKED);
    assert.equal(annotation.state, 'idle');
    assert.equal(nodes.get('annotateTools').hidden, true);
    annotation.reset();
    assert.equal(annotation.state, 'idle');
  } finally {
    restore();
  }
});

test('denial, timeout, and capture fallback reset viewer state', () => {
  const { annotation, nodes, sent, toasts, restore } = setup();
  try {
    const button = nodes.get('annotateButton');
    for (const code of [ANNOT_STATUS_REJECTED, ANNOT_STATUS_TIMEOUT]) {
      button.emit('click');
      const before = sent.length;
      annotation.onStatus(code);
      assert.equal(annotation.state, 'idle');
      assert.equal(sent.length, before);
      assert.ok(toasts.length > 0);
    }
    button.emit('click');
    annotation.onStatus(ANNOT_STATUS_APPROVED);
    annotation.onStatus(ANNOT_STATUS_FALLBACK);
    assert.equal(nodes.get('annotateCanvas').hidden, true);
    annotation.reset();
    assert.equal(nodes.get('annotateCanvas').hidden, true);
  } finally {
    restore();
  }
});
