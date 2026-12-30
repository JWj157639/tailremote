import test from 'node:test';
import assert from 'node:assert/strict';
import {
  ANNOT_BEGIN,
  ANNOT_CONTROL,
  ANNOT_CONTROL_CLEAR,
  ANNOT_CONTROL_EXIT,
  ANNOT_CONTROL_UNDO,
  ANNOT_END,
  ANNOT_POINTS,
  ANNOT_REQUEST,
  ANNOT_STATUS,
  ANNOT_STATUS_APPROVED,
  ANNOT_STATUS_FALLBACK,
  ANNOT_TOOL_HIGHLIGHTER,
  decodeAnnotationStatus,
  encodeAnnotationBegin,
  encodeAnnotationControl,
  encodeAnnotationEnd,
  encodeAnnotationPoints,
  encodeAnnotationRequest,
  normToU16,
  widthToWire,
} from '../web/annotation-protocol.js';

const hex = (bytes) => Array.from(bytes, (b) => b.toString(16).padStart(2, '0')).join('');
const fromHex = (s) => Uint8Array.from(s.match(/../g), (b) => parseInt(b, 16));

test('golden vectors match windows/host/annotation/Protocol.cpp', () => {
  assert.equal(hex(encodeAnnotationRequest()), '0e');
  assert.equal(hex(encodeAnnotationBegin({
    strokeId: 0x1234, tool: ANNOT_TOOL_HIGHLIGHTER, colorIdx: 3, width: 12,
    x: 0x1000, y: 0x2000,
  })), '0a341201030c0000100020');
  assert.equal(hex(encodeAnnotationPoints(0x1234, [
    { x: 0x1000, y: 0x2000 },
    { x: 0x2200, y: 0x3000 },
  ])[0]), '0b3412020010002000220030');
  assert.equal(hex(encodeAnnotationEnd(0x1234)), '0c3412');
  assert.equal(hex(encodeAnnotationControl(ANNOT_CONTROL_UNDO)), '0d00');
  assert.equal(hex(encodeAnnotationControl(ANNOT_CONTROL_CLEAR)), '0d01');
  assert.equal(hex(encodeAnnotationControl(ANNOT_CONTROL_EXIT)), '0d02');
});

test('point frames are chunked to the wire limit', () => {
  const points = Array.from({ length: 130 }, (_, i) => ({ x: i * 400, y: 65535 - i * 400 }));
  const frames = encodeAnnotationPoints(7, points);
  assert.equal(frames.length, 3);
  assert.equal(frames[0][3], 60);
  assert.equal(frames[1][3], 60);
  assert.equal(frames[2][3], 10);
  assert.equal(frames[0].length, 4 + 60 * 4);
  assert.equal(frames[2].length, 4 + 10 * 4);
  assert.equal(encodeAnnotationPoints(7, []).length, 0);
});

test('normalization and width clamp to wire ranges', () => {
  assert.equal(normToU16(-1), 0);
  assert.equal(normToU16(0), 0);
  assert.equal(normToU16(0.5), 32768);
  assert.equal(normToU16(1), 65535);
  assert.equal(normToU16(2), 65535);
  assert.equal(widthToWire(-5), 1);
  assert.equal(widthToWire(200), 64);
});

test('status frames decode only for the annotation status opcode', () => {
  assert.deepEqual(decodeAnnotationStatus(new Uint8Array([ANNOT_STATUS, ANNOT_STATUS_APPROVED, 0])), {
    type: 'annotation-status', code: 0, detail: 0,
  });
  assert.deepEqual(decodeAnnotationStatus(new Uint8Array([ANNOT_STATUS, ANNOT_STATUS_FALLBACK, 1])), {
    type: 'annotation-status', code: 4, detail: 1,
  });
  assert.equal(decodeAnnotationStatus(fromHex('0a341201030c0000100020')), null);
  assert.equal(decodeAnnotationStatus(fromHex('1700')), null);
  assert.equal(decodeAnnotationStatus(null), null);
});

test('golden vectors are accepted by the wire constants', () => {
  assert.equal(ANNOT_REQUEST, 0x0e);
  assert.equal(ANNOT_BEGIN, 0x0a);
  assert.equal(ANNOT_POINTS, 0x0b);
  assert.equal(ANNOT_END, 0x0c);
  assert.equal(ANNOT_CONTROL, 0x0d);
});
