// Wire format shared with windows/host/annotation/Protocol.cpp.
// All frames travel on the reliable 'input' DataChannel (little-endian).
export const ANNOT_REQUEST = 0x0e;
export const ANNOT_BEGIN = 0x0a;
export const ANNOT_POINTS = 0x0b;
export const ANNOT_END = 0x0c;
export const ANNOT_CONTROL = 0x0d;
export const ANNOT_STATUS = 0x17;

export const ANNOT_TOOL_PEN = 0;
export const ANNOT_TOOL_HIGHLIGHTER = 1;
export const ANNOT_TOOL_ARROW = 2;

export const ANNOT_CONTROL_UNDO = 0;
export const ANNOT_CONTROL_CLEAR = 1;
export const ANNOT_CONTROL_EXIT = 2;

export const ANNOT_STATUS_APPROVED = 0;
export const ANNOT_STATUS_REJECTED = 1;
export const ANNOT_STATUS_TIMEOUT = 2;
export const ANNOT_STATUS_REVOKED = 3;
export const ANNOT_STATUS_FALLBACK = 4;

export const ANNOT_MAX_POINTS_PER_FRAME = 60;

export const ANNOT_PALETTE = [
  '#f43f5e',
  '#f97316',
  '#facc15',
  '#22c55e',
  '#22d3ee',
  '#3b82f6',
  '#a855f7',
  '#ffffff',
];

export const normToU16 = (n) => Math.round(Math.max(0, Math.min(1, n)) * 65535);
export const widthToWire = (px) => Math.max(1, Math.min(64, Math.round(px)));

function u16(v) {
  return Math.max(0, Math.min(65535, Math.round(v)));
}

export function encodeAnnotationRequest() {
  return new Uint8Array([ANNOT_REQUEST]);
}

export function encodeAnnotationBegin({ strokeId, tool, colorIdx, width, x, y }) {
  const out = new Uint8Array(11);
  out[0] = ANNOT_BEGIN;
  out[1] = u16(strokeId) & 0xff;
  out[2] = (u16(strokeId) >> 8) & 0xff;
  out[3] = Math.max(0, Math.min(2, Math.round(tool)));
  out[4] = Math.max(0, Math.min(7, Math.round(colorIdx)));
  const w = widthToWire(width);
  out[5] = w & 0xff;
  out[6] = (w >> 8) & 0xff;
  const nx = u16(x);
  const ny = u16(y);
  out[7] = nx & 0xff;
  out[8] = (nx >> 8) & 0xff;
  out[9] = ny & 0xff;
  out[10] = (ny >> 8) & 0xff;
  return out;
}

export function encodeAnnotationPoints(strokeId, points) {
  const frames = [];
  for (let i = 0; i < points.length; i += ANNOT_MAX_POINTS_PER_FRAME) {
    const chunk = points.slice(i, i + ANNOT_MAX_POINTS_PER_FRAME);
    const out = new Uint8Array(4 + chunk.length * 4);
    out[0] = ANNOT_POINTS;
    out[1] = u16(strokeId) & 0xff;
    out[2] = (u16(strokeId) >> 8) & 0xff;
    out[3] = chunk.length;
    for (let j = 0; j < chunk.length; ++j) {
      const off = 4 + j * 4;
      const px = u16(chunk[j].x);
      const py = u16(chunk[j].y);
      out[off] = px & 0xff;
      out[off + 1] = (px >> 8) & 0xff;
      out[off + 2] = py & 0xff;
      out[off + 3] = (py >> 8) & 0xff;
    }
    frames.push(out);
  }
  return frames;
}

export function encodeAnnotationEnd(strokeId) {
  const id = u16(strokeId);
  return new Uint8Array([ANNOT_END, id & 0xff, (id >> 8) & 0xff]);
}

export function encodeAnnotationControl(action) {
  return new Uint8Array([ANNOT_CONTROL, Math.max(0, Math.min(2, Math.round(action)))]);
}

export function decodeAnnotationStatus(data) {
  if (!(data instanceof Uint8Array) || data.length < 3 || data[0] !== ANNOT_STATUS) return null;
  return { type: 'annotation-status', code: data[1], detail: data[2] };
}
