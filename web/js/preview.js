// Cam-screen live preview: frame polling, canvas painting and the preview
// lifecycle. All state is private to this module — other modules drive it
// through the returned controller only. deps: {host, showBanner,
// beginPreviewStatus, canReconnect, now?}.
function createPreview(deps) {
  var H = deps.host;
  var showBanner = deps.showBanner;
  var beginPreviewStatus = deps.beginPreviewStatus;

  var viewing = false, lastB64 = '', lastFacesJson = '', timer = 0, faceImg = null;
  var pendingFacesJson = '';
  var lastVersion = '';
  var drawnWidth = -1, drawnHeight = -1, drawnDpr = 0, drawnFacesJson = '';
  var camReady = false;
  var consentGranted = false;
  var generation = 0, loadingTimer = 0;
  var healthTimer = 0, reconnectTimer = 0;
  var failed = false, paused = false, reconnecting = false;
  var lastTransportAt = 0, lastDecodedAt = 0, lastHealthAt = 0, decoding = false;
  var errorKind = '';
  var now = deps.now || function() {
    return window.performance ? window.performance.now() : Date.now();
  };
  var canReconnect = deps.canReconnect || function() { return true; };
  var staleAfterMs = 200;
  var startupTimeoutMs = 5000;
  var healthIntervalMs = 100;
  var previewStatus = null;

  var calibrating = false, calibrationAuth = false, calibrationResult = '';
  function updateCalibration(health) {
    var panel = document.getElementById('calibration-panel');
    if (!panel) return;
    var active = health.running && health.calibration >= 0;
    var retry = document.getElementById('calibration-retry');
    retry.hidden = active || !health.canCalibrate || !canReconnect();
    retry.onclick = function() {
      if (!viewing || !consentGranted || !canReconnect() || calibrating) return;
      calibrationResult = '';
      if (H.RecalibrateCamera()) beginLoop(beginPreviewStatus());
      else showBanner('cam', lfT('calibration_failed'), 'error');
    };
    panel.hidden = !active;
    if (active || calibrating) {
      document.getElementById('btn-capture').disabled = !!active;
      if (!calibrating || !active || calibrationAuth !== health.authMode || health.hasFrame === false)
        lastTransportAt = lastDecodedAt = now();
    }
    calibrating = !!active;
    calibrationAuth = health.authMode;
    if (active) {
      var motion = health.calibration >= 7;
      var mode = health.authMode ? lfT('calibration_auth') : lfT('calibration_preview');
      document.getElementById('calibration-prompt').textContent = mode + ' · ' +
        (motion ? lfT('calibration_move') :
          lfT(health.frameAgeMs >= staleAfterMs || health.sourceAgeMs >= staleAfterMs ?
            'calibration_adjusting' : 'calibration_still'));
      document.getElementById('calibration-progress').value =
        (health.authMode ? 0 : 9) + health.calibration;
      var skip = document.getElementById('calibration-skip');
      skip.textContent = motion ? lfT('calibration_skip_motion') : lfT('calibration_skip');
      skip.onclick = function() { if (calibrating) H.SkipCalibration(); };
    }
    if (health.calibrationResult && health.calibrationResult !== calibrationResult) {
      calibrationResult = health.calibrationResult;
      showBanner('cam', lfT(calibrationResult),
        calibrationResult === 'calibration_failed' ? 'error' : 'ok', 5000);
    }
  }

  function hideError() {
    failed = false;
    document.getElementById('preview-error').hidden = true;
  }

  function showError(startFailed, delayed) {
    var kind = startFailed ? 'preview_unavailable' : delayed ? 'preview_delayed' : 'preview_interrupted';
    if (!failed || errorKind !== kind) {
      document.getElementById('preview-error-title').textContent = lfT(kind);
      document.getElementById('preview-error-hint').textContent = lfT(delayed ? 'preview_delayed_hint' : 'preview_reconnect_hint');
      errorKind = kind;
      if (previewStatus) {
        if (startFailed) previewStatus.failed();
        else if (previewStatus.interrupted) previewStatus.interrupted(kind);
      }
    }
    failed = true;
    clearTimeout(loadingTimer);
    document.getElementById('cam-loading').style.display = 'none';
    var button = document.getElementById('btn-preview-reconnect');
    button.textContent = lfT('preview_reconnect');
    button.disabled = !canReconnect();
    document.getElementById('preview-error').hidden = false;
  }

  // JPEG/version equality says nothing about source freshness: a stationary
  // scene may encode identically. Only native source age can trigger teardown.
  function checkHealth(expected) {
    if (!viewing || generation !== expected) return;
    var timeoutMs = camReady && !calibrating ? staleAfterMs : startupTimeoutMs;
    if (!reconnecting) {
      try {
        var health = JSON.parse(H.GetPreviewHealth());
        if (typeof health.running !== 'boolean' ||
            (health.running && (typeof health.frameAgeMs !== 'number' ||
             !isFinite(health.frameAgeMs) || health.frameAgeMs < 0))) {
          throw new Error('Invalid preview health');
        }
        // WebView2 can suspend all JS timers while hidden. On return, allow
        // decoding/transport to run again; native source age still detects an
        // actual stalled camera immediately, without inheriting hidden time.
        if (now() - lastHealthAt > startupTimeoutMs) {
          lastTransportAt = lastDecodedAt = now();
        }
        // The native resume may have waited for exposure settling while this
        // synchronous health call was in flight.
        if (paused && health.running) lastTransportAt = lastDecodedAt = now();
        updateCalibration(health);
        timeoutMs = camReady && !calibrating ? staleAfterMs : startupTimeoutMs;
        // Native sample delivery and the processed preview have separate clocks.
        var sourceAge = typeof health.sourceAgeMs === 'number' ? health.sourceAgeMs :
          (health.hasFrame === false ? -1 : health.frameAgeMs);
        paused = !health.running && health.paused === true;
        if (paused) {
          // Minimize/session lock deliberately releases the camera. Its native
          // restart resets the source age; never offer reconnection while off.
          hideError();
          lastTransportAt = lastDecodedAt = now();
        } else if (!health.running) {
          // A native resume can fail after lock/minimize. Once that pause has
          // ended, an off camera needs an action rather than quiet waiting.
          showError(true);
        } else if (sourceAge >= 1000 &&
                   consentGranted && canReconnect()) {
          // Allow a brief stall to recover. Release a dead graph on the UI
          // thread and invalidate pending decodes until a manual reconnect.
          H.StopPreview();
          stopLoop();
          showError(false);
          return;
        } else if (sourceAge >= timeoutMs ||
                   health.frameAgeMs >= (health.hasFrame === false || health.observingExposure ? startupTimeoutMs : timeoutMs) ||
                   now() - lastTransportAt >= timeoutMs ||
                   ((!camReady || decoding) && now() - lastDecodedAt >= timeoutMs)) {
          showError(false, sourceAge >= 0 && sourceAge < staleAfterMs);
        } else if (camReady) {
          if (failed && previewStatus) previewStatus.ready();
          hideError();
        }
        lastHealthAt = now();
      } catch(e) {
        // Even a failed health bridge must eventually become visible.
        if (now() - lastHealthAt >= timeoutMs) showError(false);
      }
    }
    healthTimer = setTimeout(function previewHealthTick() { checkHealth(expected); }, healthIntervalMs);
  }

  // Compute the contain-fit mapping for the video frame inside the viewport:
  // scale = min(cw/sw, ch/sh), then center the scaled image. Returns {sx,sy,ox,oy}
  // where frame point (x,y) → (x*sx+ox, y*sy+oy). BOTH the background draw and
  // the overlay draw MUST use this same mapping so the face box/landmarks always
  // line up with the visible face. (Changed from stretch → contain in 1.4.1 so a
  // portrait/rotated frame isn't distorted: 90/270 rotation makes the JPEG
  // portrait, and stretching that into a 16:9 box squashes the face.)
  function containMapping(srcW, srcH, cw, ch) {
    if (srcW <= 0 || srcH <= 0 || cw <= 0 || ch <= 0) return { sx: 1, sy: 1, ox: 0, oy: 0 };
    var s = Math.min(cw / srcW, ch / srcH);
    var ox = (cw - srcW * s) / 2;
    var oy = (ch - srcH * s) / 2;
    return { sx: s, sy: s, ox: ox, oy: oy };
  }

  // Tell the backend the canvas backing size (CSS viewport × dpr) whenever it
  // changes: preview JPEGs are encoded at this size, so the bridge carries
  // exactly the pixels the canvas shows instead of full camera frames.
  var lastReportedW = 0, lastReportedH = 0;
  function reportPreviewSize(w, h) {
    if (w <= 0 || h <= 0 || (w === lastReportedW && h === lastReportedH)) return;
    lastReportedW = w;
    lastReportedH = h;
    try { H.SetPreviewSize(w, h); } catch(e) {}
  }

  // Draw the background image AND its paired overlay (same frame). The frame is
  // contain-fit over a blurred cover-scaled backdrop, and the overlay uses the
  // SAME contain mapping so the face box/landmarks always line up with the
  // visible face.
  function drawBackgroundAndOverlay(imageChanged) {
    var c = document.getElementById('bg-canvas');
    var vp = document.getElementById('viewport');
    // The viewport stays a flex-fitted full area; the frame is drawn contain-fit
    // on top of a blurred, darkened cover-scaled copy of itself. Ratio mismatch
    // (portrait/rotated cameras, stretched box) must leave padding SOMEWHERE —
    // solid black/white reads as broken letterboxing, so the padding is filled
    // with a continuation of the picture instead: no hard bars, no crop.
    var srcW = faceImg.naturalWidth || 1280;
    var srcH = faceImg.naturalHeight || 720;
    // Backing store at PHYSICAL resolution (devicePixelRatio), drawing coords
    // still CSS px — without this a 125/150% display upscales the 1x bitmap and
    // the overlay text goes fuzzy. CSS pins both canvases to 100% of the
    // viewport, so a larger bitmap renders sharper, never larger.
    var dpr = window.devicePixelRatio || 1;
    var cw = vp.clientWidth, ch = vp.clientHeight;
    if (cw <= 0 || ch <= 0) return;
    var resized = cw !== drawnWidth || ch !== drawnHeight || dpr !== drawnDpr;
    if (!imageChanged && !resized) {
      if (lastFacesJson !== drawnFacesJson) {
        drawOverlay(lastFacesJson);
        drawnFacesJson = lastFacesJson;
      }
      return;
    }
    var bw = Math.round(cw * dpr), bh = Math.round(ch * dpr);
    // Assigning even the same width/height clears the bitmap and resets state.
    if (c.width !== bw) c.width = bw;
    if (c.height !== bh) c.height = bh;
    reportPreviewSize(c.width, c.height);
    drawnWidth = cw;
    drawnHeight = ch;
    drawnDpr = dpr;
    var m = containMapping(srcW, srcH, cw, ch);
    // Coverage test: when the contain-fit frame already spans the whole
    // canvas (16:9 camera in the 16:9 viewport — the normal shape), the
    // blurred backdrop and darkening wash underneath are fully covered, so
    // drawing them is a full-frame filter pass for zero visible pixels.
    var coversCanvas = srcW * m.sx >= cw && srcH * m.sy >= ch;
    var ctx = c.getContext('2d');
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.fillStyle = '#000';
    ctx.fillRect(0, 0, cw, ch);
    if (faceImg.naturalWidth > 0 && !coversCanvas) {
      // Backdrop: cover-scale, ~15% oversized so the blur never samples past the
      // image edge into transparency, then darken so the sharp image reads on top.
      ctx.save();
      ctx.filter = 'blur(24px)';
      var cover = Math.max(cw / srcW, ch / srcH) * 1.15;
      ctx.drawImage(faceImg, (cw - srcW * cover) / 2, (ch - srcH * cover) / 2,
                    srcW * cover, srcH * cover);
      ctx.restore();
      ctx.fillStyle = 'rgba(0, 0, 0, 0.35)';
      ctx.fillRect(0, 0, cw, ch);
    }
    ctx.drawImage(faceImg, m.ox, m.oy, srcW * m.sx, srcH * m.sy);
    drawOverlay(lastFacesJson);
    drawnFacesJson = lastFacesJson;
  }

  function renderFrame(expected) {
    if (!viewing || generation !== expected) return;
    try {
      // Get the frame AND its face overlay atomically (same frame, no desync).
      // The version stays a string, so even long-running sessions do not
      // lose integer precision through JS/COM. Unchanged polls return empty.
      var combined = H.GetLatestFrameAndFaces(lastVersion);
      if (combined) {
        var first = combined.indexOf('\x1e');
        var second = combined.indexOf('\x1e', first + 1);
        if (first < 0 || second < 0) throw new Error('Invalid preview snapshot');
        var b64 = combined.substring(first + 1, second);
        pendingFacesJson = combined.substring(second + 1);
        if (b64 && b64 !== lastB64) {
          lastB64 = b64;
          decoding = true;
          faceImg.src = b64;   // async load; onload redraws bg + overlay
        }
        lastVersion = combined.substring(0, first);
      }
      lastTransportAt = now();
      if (lastB64 && faceImg.complete && faceImg.naturalWidth > 0) {
        // Keep overlay-only updates and layout/DPI changes responsive without
        // painting the unchanged JPEG again. Pending images draw on load.
        lastFacesJson = pendingFacesJson;
        drawBackgroundAndOverlay(false);
      }
    } catch(e) {}
    timer = setTimeout(function renderFrameTick() { renderFrame(expected); }, 33);
  }

  // Path helper for the guidance pill (arcTo rounding works on every WebView2
  // runtime, unlike ctx.roundRect which needs a newer Chromium).
  function roundedRectPath(ctx, x, y, w, h, r) {
    r = Math.min(r, w / 2, h / 2);
    ctx.beginPath();
    ctx.moveTo(x + r, y);
    ctx.arcTo(x + w, y, x + w, y + h, r);
    ctx.arcTo(x + w, y + h, x, y + h, r);
    ctx.arcTo(x, y + h, x, y, r);
    ctx.arcTo(x, y, x + w, y, r);
    ctx.closePath();
  }

  function drawOverlay(json) {
    var canvas = document.getElementById('face-canvas');
    var vp = document.getElementById('viewport');
    var ctx = canvas.getContext('2d');
    // Same physical-resolution backing store as the background canvas — see
    // drawBackgroundAndOverlay. Coordinates below stay in CSS px; only the
    // bitmap is dpr-dense, so text/lines render crisp on scaled displays.
    var dpr = window.devicePixelRatio || 1;
    var cw = vp.clientWidth, ch = vp.clientHeight;
    var bw = Math.round(cw * dpr), bh = Math.round(ch * dpr);
    if (canvas.width !== bw || canvas.height !== bh) {
      canvas.width = bw;
      canvas.height = bh;
    }
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);

    var faces;
    try { faces = JSON.parse(json); } catch(e) { return; }
    if (faces.length === 0) { ctx.clearRect(0, 0, cw, ch); return; }

    // Use the ACTUAL video frame size (from the loaded image), NOT a hardcoded
    // 1280x720 — the camera may negotiate a different resolution. And use the
    // SAME contain mapping as drawBackgroundAndOverlay, so the overlay always
    // lines up with the visible face (a contain/letterbox background would drift
    // from a stretch overlay, so both share containMapping()).
    var srcW = faceImg.naturalWidth || 1280;
    var srcH = faceImg.naturalHeight || 720;
    var m = containMapping(srcW, srcH, cw, ch);
    var sx = m.sx, sy = m.sy, ox = m.ox, oy = m.oy;

    ctx.clearRect(0, 0, cw, ch);

    for (var fi = 0; fi < faces.length; fi++) {
      var f = faces[fi];
      var bx = f.x * sx + ox, by = f.y * sy + oy;
      var bw = f.w * sx, bh = f.h * sy;

      // Gate state drives the frame color: green in gate, amber = keep turning.
      // targetYaw is only present while capturing (backend contract).
      var col = '#1bb253', hint = '';
      if (typeof f.targetYaw !== 'undefined' && typeof f.yaw !== 'undefined') {
        var diff = f.targetYaw - f.yaw;      // >0 keep turning own-left, <0 own-right
        var inGate = Math.abs(diff) <= 10;   // same ±10° gate the collector uses
        col = inGate ? '#1bb253' : '#f59e0b';
        hint = inGate ? lfT("angle_reached_hold_still")
                      : lfT(diff > 0 ? "preview_turn_left" : "preview_turn_right",
                            {degrees: Math.round(Math.abs(diff))});
      }

      // Viewfinder-style corner brackets instead of the old hard rectangle —
      // same gate color, crisp square ends and near-square corners.
      ctx.save();
      ctx.strokeStyle = col;
      ctx.lineCap = 'butt';
      ctx.lineJoin = 'miter';
      ctx.lineWidth = 3.5;
      var cl = Math.max(20, Math.min(bw, bh) * 0.26);   // bracket arm length (uniform)
      var cr = 6;                                        // corner rounding
      ctx.beginPath();
      ctx.moveTo(bx, by + cl); ctx.lineTo(bx, by + cr);
      ctx.quadraticCurveTo(bx, by, bx + cr, by); ctx.lineTo(bx + cl, by);
      ctx.moveTo(bx + bw - cl, by); ctx.lineTo(bx + bw - cr, by);
      ctx.quadraticCurveTo(bx + bw, by, bx + bw, by + cr); ctx.lineTo(bx + bw, by + cl);
      ctx.moveTo(bx + bw, by + bh - cl); ctx.lineTo(bx + bw, by + bh - cr);
      ctx.quadraticCurveTo(bx + bw, by + bh, bx + bw - cr, by + bh); ctx.lineTo(bx + bw - cl, by + bh);
      ctx.moveTo(bx + cl, by + bh); ctx.lineTo(bx + cr, by + bh);
      ctx.quadraticCurveTo(bx, by + bh, bx, by + bh - cr); ctx.lineTo(bx, by + bh - cl);
      ctx.stroke();
      ctx.restore();

      // Guidance pill above the box (capturing only): tells the user what to DO
      // instead of exposing the raw "+12.3° / 目标 +30°" numbers.
      if (hint) {
        ctx.save();
        ctx.font = '600 14px "Segoe UI", "Microsoft YaHei UI", "Microsoft YaHei", sans-serif';
        var tw = ctx.measureText(hint).width;
        var padX = 12, pillH = 26, dotR = 4, dotGap = 8;
        var pillW = padX * 2 + dotR * 2 + dotGap + tw;
        var px = Math.max(8, Math.min(bx + bw / 2 - pillW / 2, cw - pillW - 8));
        var py = by - pillH - 10;
        if (py < 8) py = 8;   // box near the top edge — pin the pill to the top
        roundedRectPath(ctx, px, py, pillW, pillH, 13);
        ctx.fillStyle = 'rgba(24, 24, 24, 0.82)';
        ctx.fill();
        ctx.beginPath();
        ctx.arc(px + padX + dotR, py + pillH / 2, dotR, 0, Math.PI * 2);
        ctx.fillStyle = col;
        ctx.fill();
        ctx.fillStyle = '#fff';
        ctx.textBaseline = 'middle';
        ctx.fillText(hint, px + padX + dotR * 2 + dotGap, py + pillH / 2 + 0.5);
        ctx.restore();
      }
    }
  }

  // Both (re)start entries go through this so every new viewing session re-arms
  // the cam-loading dismiss: the overlay can come back mid-session (consent
  // withdraw → re-grant re-shows it as "正在启动摄像头"), and a camReady left
  // over from the previous session would keep the first new frame from
  // clearing it — live video stuck behind the spinner forever.
  function beginLoop(status) {
    stopLoop();
    var expected = generation;
    previewStatus = status;
    var loading = document.getElementById('cam-loading');
    loading.style.display = 'flex';
    loading.classList.remove('fade');
    loading.classList.remove('is-blocked');
    faceImg = new Image();
    faceImg.onload = function() {
      if (!viewing || generation !== expected) return;
      lastDecodedAt = now();
      decoding = false;
      lastFacesJson = pendingFacesJson;
      drawBackgroundAndOverlay(true);
      if (!camReady) {
        camReady = true;
        status.ready();
        document.getElementById('cam-loading').classList.add('fade');
        loadingTimer = setTimeout(function() {
          if (!viewing || generation !== expected) return;
          var el = document.getElementById('cam-loading');
          if (el) el.style.display = 'none';
        }, 350);
      }
    };
    camReady = false;
    // Re-load even an identical first JPEG so the loading overlay is dismissed
    // for every new session, including consent withdrawal and re-grant.
    lastB64 = '';
    lastVersion = '';  // force the first snapshot even if backend data is identical
    viewing = true;
    paused = false;
    lastTransportAt = lastDecodedAt = lastHealthAt = now();
    renderFrame(expected);
    healthTimer = setTimeout(function previewHealthTick() { checkHealth(expected); }, healthIntervalMs);
  }

  // Start the cam-screen live preview and kick the frame loop. Every restart
  // site (tab return, save/append/cancel flows, camera switch, boot) shares
  // this and the same banner wording for the failure shapes. viewing is set
  // on success — all callers run while the cam screen is active, which is
  // exactly when the 33ms loop should run.
  function restartPreview() {
    if (!consentGranted) return false;
    stopLoop();
    var status = beginPreviewStatus();
    try {
      if (H.StartPreview()) { beginLoop(status); return true; }
    } catch(e) {}
    status.failed();
    // The startup overlay sits above the banner; dismiss it on failure so
    // the error and its recovery guidance are actually visible.
    document.getElementById('cam-loading').style.display = 'none';
    showBanner('cam', lfT("unable_to_start_preview_check_camera_use"), 'error', 15000);
    showError(true);
    return false;
  }

  function reconnect() {
    if (!failed || reconnecting || !consentGranted || !canReconnect()) return;
    var expected = generation;
    reconnecting = true;
    var button = document.getElementById('btn-preview-reconnect');
    button.disabled = true;
    button.textContent = lfT('preview_reconnecting');
    // Let the pending state paint before synchronous native camera work.
    var deadline = now() + 3000;
    var attempts = 0;
    reconnectTimer = setTimeout(function attempt() {
      if (generation !== expected || !consentGranted) return;
      if (!canReconnect() || now() >= deadline) {
        reconnecting = false;
        showError(attempts > 0);
        return;
      }
      var status = beginPreviewStatus();
      var ok = false;
      try {
        ok = H.ReconnectPreview() === true;
        // Each native call already covers ~800ms. Yield between calls so
        // navigation and consent changes can cancel the remaining attempts.
        if (!ok && ++attempts < 3 && now() + 200 < deadline &&
            !JSON.parse(H.GetPreviewHealth()).paused) {
          reconnectTimer = setTimeout(attempt, 200);
          return;
        }
      } catch(e) {}
      reconnecting = false;
      if (ok) beginLoop(status);
      else { status.failed(); showError(true); }
    }, 50);
  }

  // Loop guards: viewing/timer are private. The host-side camera off/on call
  // stays at the call sites — tab switch and finishCapture wrap H.StopPreview
  // in different try/catch shapes, which is deliberate.
  function stopLoop() {
    updateCalibration({});
    calibrationResult = '';
    generation++;
    viewing = false;
    clearTimeout(timer);
    clearTimeout(loadingTimer);
    clearTimeout(healthTimer);
    clearTimeout(reconnectTimer);
    reconnecting = false;
    hideError();
  }
  function startLoop() {
    if (!consentGranted) return;
    beginLoop(beginPreviewStatus());
  }

  return {
    restartPreview: restartPreview,
    reconnect: reconnect,
    isCalibrating: function() { return calibrating; },
    hasError: function() { return failed; },
    isViewing: function() { return viewing; },
    isReady: function() { return viewing && camReady && !failed && !paused; },
    stopLoop: stopLoop,
    startLoop: startLoop,
    setConsentGranted: function(value) { consentGranted = !!value; },
    consentGranted: function() { return consentGranted; }
  };
}
