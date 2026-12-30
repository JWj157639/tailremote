import {
  ANNOT_CONTROL_CLEAR,
  ANNOT_CONTROL_EXIT,
  ANNOT_CONTROL_UNDO,
  ANNOT_PALETTE,
  ANNOT_STATUS_APPROVED,
  ANNOT_STATUS_FALLBACK,
  ANNOT_STATUS_REJECTED,
  ANNOT_STATUS_REVOKED,
  ANNOT_STATUS_TIMEOUT,
  ANNOT_TOOL_ARROW,
  ANNOT_TOOL_HIGHLIGHTER,
  ANNOT_TOOL_PEN,
  encodeAnnotationBegin,
  encodeAnnotationControl,
  encodeAnnotationEnd,
  encodeAnnotationPoints,
  encodeAnnotationRequest,
  normToU16,
  widthToWire,
} from './annotation-protocol.js';

const clamp01 = (n) => Math.max(0, Math.min(1, n));

function drawStroke(ctx, stroke, w, h) {
  const scale = h / 1080;
  const lineWidth = Math.max(1, Math.min(64, Math.round(stroke.width * scale)));
  const highlighter = stroke.tool === ANNOT_TOOL_HIGHLIGHTER;
  const color = ANNOT_PALETTE[stroke.colorIdx] || ANNOT_PALETTE[0];
  ctx.save();
  ctx.globalAlpha = highlighter ? 0.35 : 1;
  ctx.strokeStyle = color;
  ctx.fillStyle = color;
  ctx.lineWidth = highlighter ? lineWidth * 2.5 : lineWidth;
  ctx.lineCap = 'round';
  ctx.lineJoin = 'round';
  const pts = stroke.points.map((p) => ({ x: p.x * (w - 1), y: p.y * (h - 1) }));
  if (pts.length === 1) {
    ctx.beginPath();
    ctx.arc(pts[0].x, pts[0].y, ctx.lineWidth / 2, 0, Math.PI * 2);
    ctx.fill();
  } else if (stroke.tool === ANNOT_TOOL_ARROW) {
    const tip = pts[pts.length - 1];
    const tail = pts[pts.length - 2];
    ctx.beginPath();
    ctx.moveTo(pts[0].x, pts[0].y);
    for (let i = 1; i < pts.length; ++i) ctx.lineTo(pts[i].x, pts[i].y);
    ctx.stroke();
    const angle = Math.atan2(tip.y - tail.y, tip.x - tail.x);
    const head = Math.max(12, lineWidth * 3);
    const spread = 0.55;
    ctx.beginPath();
    ctx.moveTo(tip.x, tip.y);
    ctx.lineTo(tip.x - head * Math.cos(angle - spread), tip.y - head * Math.sin(angle - spread));
    ctx.moveTo(tip.x, tip.y);
    ctx.lineTo(tip.x - head * Math.cos(angle + spread), tip.y - head * Math.sin(angle + spread));
    ctx.stroke();
  } else {
    ctx.beginPath();
    ctx.moveTo(pts[0].x, pts[0].y);
    for (let i = 1; i < pts.length; ++i) ctx.lineTo(pts[i].x, pts[i].y);
    ctx.stroke();
  }
  ctx.restore();
}

export function installAnnotation({ stage, video, zoom, getCurrent, showToast, t }) {
  const canvas = document.getElementById('annotateCanvas');
  const tools = document.getElementById('annotateTools');
  const requestButton = document.getElementById('annotateButton');
  if (!canvas || !tools || !requestButton) return { reset() {}, onStatus() {} };
  const ctx = canvas.getContext('2d');

  let state = 'idle';
  let cooldownUntil = 0;
  let localPreview = true;
  let tool = ANNOT_TOOL_PEN;
  let colorIdx = 0;
  let width = 6;
  let strokeId = 0;
  let strokes = [];
  let activeStroke = null;
  let pendingPoints = [];
  let activePointerId = null;
  let flushRaf = 0;
  let redrawRaf = 0;
  let syncRaf = 0;
  let pendingTimer = null;
  let canvasW = 0;
  let canvasH = 0;

  const send = (bytes) => getCurrent()?.sendAnnotation(bytes) ?? false;
  const clearPending = () => {
    if (flushRaf) cancelAnimationFrame(flushRaf);
    flushRaf = 0;
    pendingPoints = [];
    activePointerId = null;
  };

  function redraw() {
    if (!localPreview || state !== 'active') {
      ctx.clearRect(0, 0, canvas.width, canvas.height);
      return;
    }
    ctx.clearRect(0, 0, canvas.width, canvas.height);
    const dpr = canvas.width / Math.max(1, canvasW);
    ctx.save();
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    for (const stroke of strokes) drawStroke(ctx, stroke, canvasW, canvasH);
    if (activeStroke) drawStroke(ctx, activeStroke, canvasW, canvasH);
    ctx.restore();
  }

  function scheduleRedraw() {
    if (!redrawRaf) redrawRaf = requestAnimationFrame(() => { redrawRaf = 0; redraw(); });
  }

  function syncCanvas() {
    syncRaf = 0;
    const frame = zoom?.frame;
    if (!frame || frame.width < 2 || frame.height < 2) return;
    const stageRect = stage.getBoundingClientRect();
    const left = Math.round(frame.left - stageRect.left);
    const top = Math.round(frame.top - stageRect.top);
    const dpr = Math.min(3, window.devicePixelRatio || 1);
    const pxW = Math.round(frame.width * dpr);
    const pxH = Math.round(frame.height * dpr);
    canvas.style.left = `${left}px`;
    canvas.style.top = `${top}px`;
    canvas.style.width = `${frame.width}px`;
    canvas.style.height = `${frame.height}px`;
    if (canvasW !== frame.width || canvasH !== frame.height || canvas.width !== pxW || canvas.height !== pxH) {
      canvas.width = pxW;
      canvas.height = pxH;
      canvasW = frame.width;
      canvasH = frame.height;
    }
    redraw();
  }

  function scheduleSync() {
    if (!syncRaf) syncRaf = requestAnimationFrame(syncCanvas);
  }

  function setButton(label, pressed, disabled) {
    requestButton.setAttribute('aria-pressed', pressed ? 'true' : 'false');
    requestButton.disabled = Boolean(disabled);
    requestButton.dataset.i18n = state === 'pending' ? 'annotate.pending' : 'annotate.button';
    const text = requestButton.querySelector('.btnLabel');
    if (text) text.textContent = label;
    requestButton.dataset.i18nTitle = state === 'pending' ? 'annotate.pending' : 'annotate.buttonTitle';
    requestButton.title = label;
  }

  function setState(next) {
    state = next;
    const active = next === 'active';
    tools.hidden = !active;
    canvas.hidden = !active || !localPreview;
    stage.classList.toggle('annotating', active);
    if (next === 'idle') setButton(t('annotate.button'), false, false);
    else if (next === 'pending') setButton(t('annotate.pending'), false, true);
    else setButton(t('annotate.button'), true, false);
    if (!active) {
      clearPending();
      activeStroke = null;
    }
    redraw();
    if (active) scheduleSync();
  }

  function flushPoints() {
    flushRaf = 0;
    if (!pendingPoints.length || !activeStroke) return;
    const batch = pendingPoints;
    pendingPoints = [];
    for (const frame of encodeAnnotationPoints(activeStroke.id, batch)) send(frame);
  }

  function pointFromEvent(event) {
    const frame = zoom?.frame;
    if (!frame || frame.width < 2 || frame.height < 2) return null;
    return {
      x: normToU16(clamp01((event.clientX - frame.left) / Math.max(1, frame.width - 1))),
      y: normToU16(clamp01((event.clientY - frame.top) / Math.max(1, frame.height - 1))),
    };
  }

  const swallow = (event) => {
    if (state !== 'active') return;
    event.stopPropagation();
    event.preventDefault();
  };

  function onPointerDown(event) {
    if (state !== 'active' || activePointerId !== null || event.button !== 0) return;
    const point = pointFromEvent(event);
    if (!point) return;
    event.stopPropagation();
    event.preventDefault();
    stage.focus?.({ preventScroll: true });
    activePointerId = event.pointerId;
    try { canvas.setPointerCapture(event.pointerId); } catch {}
    const id = (strokeId = (strokeId + 1) & 0xffff) || 1;
    activeStroke = { id, tool, colorIdx, width, points: [point] };
    strokes.push(activeStroke);
    pendingPoints = [];
    send(encodeAnnotationBegin({
      strokeId: id, tool, colorIdx, width,
      x: point.x, y: point.y,
    }));
    scheduleRedraw();
  }

  function onPointerMove(event) {
    if (state !== 'active' || activePointerId !== event.pointerId || !activeStroke) return;
    event.stopPropagation();
    event.preventDefault();
    const point = pointFromEvent(event);
    if (!point) return;
    const last = activeStroke.points[activeStroke.points.length - 1];
    if (last && last.x === point.x && last.y === point.y) return;
    activeStroke.points.push(point);
    pendingPoints.push(point);
    if (!flushRaf) flushRaf = requestAnimationFrame(flushPoints);
    scheduleRedraw();
  }

  function endStroke() {
    flushPoints();
    if (activeStroke) send(encodeAnnotationEnd(activeStroke.id));
    clearPending();
    activeStroke = null;
    scheduleRedraw();
  }

  function onPointerUp(event) {
    if (activePointerId !== event.pointerId) return;
    event.stopPropagation();
    event.preventDefault();
    try { canvas.releasePointerCapture(event.pointerId); } catch {}
    endStroke();
  }

  function onKeyDown(event) {
    if (state !== 'active' || tools.contains(event.target)) return;
    if (event.key === 'Escape') {
      event.stopPropagation();
      event.preventDefault();
      onRequestClick();
      return;
    }
    if ((event.ctrlKey || event.metaKey) && event.key.toLowerCase() === 'z') {
      event.stopPropagation();
      event.preventDefault();
      undo();
      return;
    }
    if (event.key === '[' || event.key === ']') {
      event.stopPropagation();
      event.preventDefault();
      width = Math.max(1, Math.min(64, width + (event.key === ']' ? 2 : -2)));
      const input = tools.querySelector('#annotateWidth');
      if (input) input.value = String(width);
      return;
    }
    event.stopPropagation();
  }

  function undo() {
    if (state !== 'active') return;
    send(encodeAnnotationControl(ANNOT_CONTROL_UNDO));
    strokes.pop();
    redraw();
  }

  function clearAll() {
    if (state !== 'active') return;
    send(encodeAnnotationControl(ANNOT_CONTROL_CLEAR));
    strokes = [];
    activeStroke = null;
    clearPending();
    redraw();
  }

  function onRequestClick() {
    if (state === 'active') {
      send(encodeAnnotationControl(ANNOT_CONTROL_EXIT));
      setState('idle');
      return;
    }
    if (state === 'pending' || Date.now() < cooldownUntil) return;
    if (!send(encodeAnnotationRequest())) return;
    setState('pending');
    clearTimeout(pendingTimer);
    pendingTimer = setTimeout(() => {
      if (state === 'pending') {
        cooldownUntil = Date.now() + 2000;
        setState('idle');
        showToast(t('annotate.denied'), 3500);
      }
    }, 62000);
  }

  function onStatus(code) {
    if (code === ANNOT_STATUS_FALLBACK) {
      localPreview = false;
      strokes = [];
      activeStroke = null;
      canvas.hidden = true;
      redraw();
      return;
    }
    if (state === 'idle') return;
    if (code === ANNOT_STATUS_APPROVED) {
      clearTimeout(pendingTimer);
      localPreview = true;
      strokes = [];
      activeStroke = null;
      setState('active');
      return;
    }
    if (code === ANNOT_STATUS_REJECTED || code === ANNOT_STATUS_TIMEOUT) {
      clearTimeout(pendingTimer);
      cooldownUntil = Date.now() + 2000;
      setState('idle');
      showToast(code === ANNOT_STATUS_TIMEOUT ? t('annotate.timeout') : t('annotate.denied'), 3500);
      return;
    }
    if (code === ANNOT_STATUS_REVOKED) {
      clearTimeout(pendingTimer);
      setState('idle');
      showToast(t('annotate.revoked'), 3500);
    }
  }

  function reset() {
    clearTimeout(pendingTimer);
    cooldownUntil = 0;
    strokes = [];
    activeStroke = null;
    localPreview = true;
    setState('idle');
  }

  requestButton.addEventListener('click', onRequestClick);
  stage.addEventListener('pointerdown', onPointerDown, { capture: true });
  stage.addEventListener('pointermove', onPointerMove, { capture: true });
  stage.addEventListener('pointerup', onPointerUp, { capture: true });
  stage.addEventListener('pointercancel', onPointerUp, { capture: true });
  stage.addEventListener('mousedown', swallow, { capture: true });
  stage.addEventListener('mouseup', swallow, { capture: true });
  stage.addEventListener('wheel', swallow, { capture: true, passive: false });
  stage.addEventListener('contextmenu', swallow, { capture: true });
  window.addEventListener('keydown', onKeyDown, { capture: true });
  window.addEventListener('blur', () => { if (activeStroke) endStroke(); });

  tools.addEventListener('click', (event) => {
    const target = event.target.closest('button');
    if (!target) return;
    if (target.dataset.tool !== undefined) {
      tool = Number(target.dataset.tool);
      for (const btn of tools.querySelectorAll('[data-tool]')) {
        btn.setAttribute('aria-pressed', String(btn === target));
      }
    } else if (target.dataset.color !== undefined) {
      colorIdx = Number(target.dataset.color);
      for (const btn of tools.querySelectorAll('[data-color]')) {
        btn.setAttribute('aria-pressed', String(btn === target));
      }
    } else if (target.dataset.action === 'undo') undo();
    else if (target.dataset.action === 'clear') clearAll();
    else if (target.dataset.action === 'exit') onRequestClick();
  });
  const widthInput = tools.querySelector('#annotateWidth');
  if (widthInput) {
    widthInput.value = String(width);
    widthInput.addEventListener('input', () => { width = widthToWire(Number(widthInput.value)); });
  }
  if (typeof ResizeObserver === 'function') new ResizeObserver(scheduleSync).observe(stage);
  window.addEventListener('resize', scheduleSync);
  video?.addEventListener?.('resize', scheduleSync);
  setState('idle');

  return {
    onStatus,
    reset,
    refreshLabel: () => setState(state),
    get state() { return state; },
  };
}
