/* WynlandOS site: Material 3 Expressive behaviour.
   Shapes follow Material's RoundedPolygon: straight edges, corners rounded with circular arcs whose cuts are
   shared fairly along each edge. Outlines are sampled as radii around the shape's centre, so two shapes morph by
   moving every radius on its own spring (damping and stiffness from the M3 Expressive motion scheme). */
(function () {
  'use strict';
  var root = document.documentElement;
  var still = matchMedia('(prefers-reduced-motion: reduce)').matches;
  var N = 180, TAU = Math.PI * 2;
  function store(k, v) { try { if (v === undefined) return localStorage.getItem(k); localStorage.setItem(k, v); } catch (e) { return null; } }

  /* ================= shapes ================= */
  function rounded(verts, rounds) {
    var n = verts.length, cut = [], tanh = [], pts = [];
    for (var i = 0; i < n; i++) {
      var p = verts[(i + n - 1) % n], v = verts[i], q = verts[(i + 1) % n];
      var ax = p[0] - v[0], ay = p[1] - v[1], bx = q[0] - v[0], by = q[1] - v[1];
      var la = Math.hypot(ax, ay), lb = Math.hypot(bx, by);
      var th = Math.acos(Math.max(-1, Math.min(1, (ax * bx + ay * by) / (la * lb))));
      tanh[i] = Math.tan(th / 2);
      cut[i] = rounds[i] / tanh[i];
    }
    var scale = [];
    for (i = 0; i < n; i++) { /* edge i joins vertex i and i+1 */
      var j = (i + 1) % n, L = Math.hypot(verts[j][0] - verts[i][0], verts[j][1] - verts[i][1]);
      scale[i] = Math.min(1, L / (cut[i] + cut[j] || 1));
    }
    for (i = 0; i < n; i++) {
      var d = cut[i] * Math.min(scale[i], scale[(i + n - 1) % n]);
      var pv = verts[(i + n - 1) % n], vv = verts[i], qv = verts[(i + 1) % n];
      var ux = pv[0] - vv[0], uy = pv[1] - vv[1], wx = qv[0] - vv[0], wy = qv[1] - vv[1];
      var lu = Math.hypot(ux, uy), lw = Math.hypot(wx, wy); ux /= lu; uy /= lu; wx /= lw; wy /= lw;
      if (d < 1e-6) { pts.push([vv[0], vv[1]]); continue; }
      var r = d * tanh[i], bxn = ux + wx, byn = uy + wy, lb2 = Math.hypot(bxn, byn) || 1;
      var h = Math.sqrt(r * r + d * d);
      var cx = vv[0] + bxn / lb2 * h, cy = vv[1] + byn / lb2 * h;
      var p1x = vv[0] + ux * d, p1y = vv[1] + uy * d, p2x = vv[0] + wx * d, p2y = vv[1] + wy * d;
      var a1 = Math.atan2(p1y - cy, p1x - cx), a2 = Math.atan2(p2y - cy, p2x - cx), da = a2 - a1;
      while (da > Math.PI) da -= TAU; while (da < -Math.PI) da += TAU;
      var steps = Math.max(4, Math.ceil(Math.abs(da) / 0.05));
      for (var s = 0; s <= steps; s++) { var a = a1 + da * s / steps; pts.push([cx + r * Math.cos(a), cy + r * Math.sin(a)]); }
    }
    return pts;
  }
  function radial(pts) {
    /* centre on the bounding box, fit into the unit square, then cast N rays */
    var x0 = 1e9, x1 = -1e9, y0 = 1e9, y1 = -1e9, m = pts.length, i, j;
    for (i = 0; i < m; i++) { x0 = Math.min(x0, pts[i][0]); x1 = Math.max(x1, pts[i][0]); y0 = Math.min(y0, pts[i][1]); y1 = Math.max(y1, pts[i][1]); }
    var cx = (x0 + x1) / 2, cy = (y0 + y1) / 2, k = 2 / Math.max(x1 - x0, y1 - y0);
    var P = pts.map(function (p) { return [(p[0] - cx) * k, (p[1] - cy) * k]; });
    var r = new Float32Array(N);
    for (j = 0; j < N; j++) {
      var th = (j / N) * TAU, dx = Math.cos(th), dy = Math.sin(th), best = 0;
      for (i = 0; i < m; i++) {
        var a = P[i], b = P[(i + 1) % m], ex = b[0] - a[0], ey = b[1] - a[1], den = dx * ey - dy * ex;
        if (Math.abs(den) < 1e-12) continue;
        var t = (a[0] * ey - a[1] * ex) / den, u = (a[0] * dy - a[1] * dx) / den;
        if (t > 0 && u >= -1e-9 && u <= 1 + 1e-9 && t > best) best = t;
      }
      r[j] = best;
    }
    return r;
  }
  function star(n, inner, rOut, rIn, rot) {
    var v = [], rr = [], a0 = rot === undefined ? -Math.PI / 2 : rot;
    for (var i = 0; i < 2 * n; i++) { var a = a0 + i * Math.PI / n, d = i % 2 ? inner : 1; v.push([d * Math.cos(a), d * Math.sin(a)]); rr.push(i % 2 ? rIn : rOut); }
    return radial(rounded(v, rr));
  }
  function poly(n, round, rot) {
    var v = [], rr = [], a0 = rot === undefined ? -Math.PI / 2 : rot;
    for (var i = 0; i < n; i++) { var a = a0 + i * TAU / n; v.push([Math.cos(a), Math.sin(a)]); rr.push(round); }
    return radial(rounded(v, rr));
  }
  var circle = new Float32Array(N); circle.fill(1);
  var SHAPES = {
    circle: circle,
    square: poly(4, .3, -Math.PI / 4),
    diamond: poly(4, .28),
    triangle: poly(3, .22),
    pentagon: poly(5, .2),
    gem: poly(6, .26, 0),
    sunny: star(8, .8, .15, .15),
    verysunny: star(8, .66, .12, .12),
    cookie4: star(4, .64, .5, .5, -Math.PI / 4),
    cookie6: star(6, .8, .5, .5),
    cookie7: star(7, .75, .5, .5),
    cookie9: star(9, .8, .5, .5),
    cookie12: star(12, .8, .5, .5),
    clover4: star(4, .3, .5, .02, -Math.PI / 4),
    clover8: star(8, .58, .3, .02),
    burst: star(12, .74, .03, .03),
    softburst: star(10, .72, .1, .1),
    flower: star(8, .6, .3, .14)
  };
  function clip(r) {
    var p = new Array(N);
    for (var j = 0; j < N; j++) { var th = (j / N) * TAU; p[j] = (50 + 50 * r[j] * Math.cos(th)).toFixed(2) + '% ' + (50 + 50 * r[j] * Math.sin(th)).toFixed(2) + '%'; }
    return 'polygon(' + p.join(',') + ')';
  }
  window.WynShapes = { SHAPES: SHAPES, clip: clip };

  /* ================= morphing on springs ================= */
  var SPR = { fast: [800, .6], normal: [380, .8], slow: [200, .8], loader: [200, .6] };
  var active = [], running = false;
  function Morph(el, name, spring) {
    this.el = el; this.r = new Float32Array(SHAPES[name] || circle); this.v = new Float32Array(N); this.t = this.r;
    var s = SPR[spring] || SPR.normal; this.k = s[0]; this.c = 2 * s[1] * Math.sqrt(s[0]);
    el.style.clipPath = clip(this.r);
  }
  Morph.prototype.to = function (name) {
    var t = SHAPES[name]; if (!t || t === this.t) return;
    this.t = t;
    if (still) { this.r.set(t); this.el.style.clipPath = clip(this.r); return; }
    if (active.indexOf(this) < 0) active.push(this);
    if (!running) { running = true; last = performance.now(); requestAnimationFrame(tick); }
  };
  var last = 0;
  function tick(now) {
    var dt = Math.min(.032, (now - last) / 1000); last = now;
    for (var a = active.length - 1; a >= 0; a--) {
      var m = active[a], done = true, sub = 4, h = dt / sub;
      for (var j = 0; j < N; j++) {
        var r = m.r[j], v = m.v[j], t = m.t[j];
        for (var s = 0; s < sub; s++) { v += (-m.k * (r - t) - m.c * v) * h; r += v * h; }
        m.r[j] = r; m.v[j] = v;
        if (Math.abs(r - t) > 2e-4 || Math.abs(v) > 2e-3) done = false;
      }
      if (done) { m.r.set(m.t); m.v.fill(0); active.splice(a, 1); }
      m.el.style.clipPath = clip(m.r);
    }
    if (active.length) requestAnimationFrame(tick); else running = false;
  }
  function visible(el, cb) {
    if (!('IntersectionObserver' in window)) return cb(true);
    new IntersectionObserver(function (es) { cb(es[0].isIntersecting); }).observe(el);
  }

  document.querySelectorAll('[data-shape]').forEach(function (el) {
    var names = el.dataset.shape.split(/\s+/), m = new Morph(el, names[0], el.dataset.spring);
    el._morph = m;
    var hover = el.dataset.hover, host = el.closest(el.dataset.hoverHost || '[data-hover-host]') || el;
    if (hover) {
      host.addEventListener('pointerenter', function () { m.to(hover); });
      host.addEventListener('pointerleave', function () { m.to(m.base || names[0]); });
    }
    if (names.length > 1 && !still) { /* slow idle cycle, only while on screen */
      var i = 0, on = false, dwell = +(el.dataset.dwell || 4000);
      visible(el, function (v) { on = v; });
      setInterval(function () { if (!on || document.hidden || (host.matches && host.matches(':hover'))) return; i = (i + 1) % names.length; m.base = names[i]; m.to(names[i]); }, dwell);
    }
    if (el.dataset.press) el.addEventListener('click', function () { var i2 = (names.indexOf(m.base || names[0]) + 1) % names.length; m.base = names[i2]; m.to(names[i2]); });
  });

  /* ================= loading indicator (M3 Expressive) ================= */
  document.querySelectorAll('.loader i').forEach(function (el) {
    var seq = ['softburst', 'cookie9', 'pentagon', 'verysunny', 'cookie4', 'circle', 'clover4'], i = 0;
    var m = new Morph(el, seq[0], 'loader'), ang = 0, av = 0, target = 0, on = true, t0 = performance.now(), prev = t0;
    if (still) return;
    visible(el, function (v) { on = v; });
    setInterval(function () { if (!on || document.hidden) return; i = (i + 1) % seq.length; m.to(seq[i]); target += 90; }, 650);
    (function spin(now) {
      var dt = Math.min(.032, (now - prev) / 1000); prev = now;
      if (on) { av += (-200 * (ang - target) - 2 * .6 * Math.sqrt(200) * av) * dt; ang += av * dt; el.style.transform = 'rotate(' + (ang + (now - t0) * 360 / 4666) + 'deg)'; }
      requestAnimationFrame(spin);
    })(t0);
  });

  /* ================= ripple + state layer ================= */
  document.addEventListener('pointerdown', function (ev) {
    var host = ev.target.closest && ev.target.closest('.rip');
    if (!host || still || ev.button > 0) return;
    var r = host.getBoundingClientRect(), d = Math.hypot(r.width, r.height) * 2, s = document.createElement('span');
    s.className = 'ripple';
    s.style.cssText = 'width:' + d + 'px;height:' + d + 'px;left:' + (ev.clientX - r.left - d / 2) + 'px;top:' + (ev.clientY - r.top - d / 2) + 'px';
    host.appendChild(s);
    var gone = false;
    function out() { if (gone) return; gone = true; s.classList.add('out'); setTimeout(function () { s.remove(); }, 400); }
    host.addEventListener('pointerup', out, { once: true }); host.addEventListener('pointerleave', out, { once: true });
    setTimeout(out, 1600);
  });

  /* ================= language ================= */
  function setLang(l) {
    root.dataset.lang = l; root.lang = l; store('wynland-lang', l);
    document.querySelectorAll('[data-setlang]').forEach(function (b) { b.setAttribute('aria-pressed', String(b.dataset.setlang === l)); });
    placeIndicator();
  }
  document.querySelectorAll('[data-setlang]').forEach(function (b) { b.addEventListener('click', function () { setLang(b.dataset.setlang); }); });

  /* ================= nav indicator ================= */
  var nav = document.querySelector('.nav'), ind = nav && nav.querySelector('.ind');
  function placeIndicator() {
    if (!ind) return;
    var cur = nav.querySelector('[aria-current="page"]'); if (!cur) return;
    ind.style.transform = 'translateX(' + cur.offsetLeft + 'px)'; ind.style.width = cur.offsetWidth + 'px';
  }
  setLang(root.dataset.lang || 'ru');
  addEventListener('resize', placeIndicator);
  if (document.fonts) document.fonts.ready.then(placeIndicator);

  /* ================= theme menu: seed colour + light/dark ================= */
  var menuBtn = document.querySelector('[data-menu]'), menu = document.getElementById('theme-menu');
  function openMenu(o) {
    if (!menu) return;
    menu.classList.toggle('open', o); menuBtn.setAttribute('aria-expanded', String(o));
    if (o) { var f = menu.querySelector('[aria-pressed="true"]'); if (f) f.focus({ preventScroll: true }); }
  }
  if (menuBtn) {
    menuBtn.addEventListener('click', function (e) { e.stopPropagation(); openMenu(!menu.classList.contains('open')); });
    document.addEventListener('click', function (e) { if (!menu.contains(e.target)) openMenu(false); });
    document.addEventListener('keydown', function (e) { if (e.key === 'Escape' && menu.classList.contains('open')) { openMenu(false); menuBtn.focus(); } });
  }
  function markSeed() {
    var cur = root.dataset.seed || 'blue';
    document.querySelectorAll('[data-swatch]').forEach(function (b) {
      var on = b.dataset.swatch === cur; b.setAttribute('aria-pressed', String(on));
      var sh = b.querySelector('[data-shape]'); if (sh && sh._morph) sh._morph.to(on ? 'circle' : 'cookie9');
    });
    var mode = root.dataset.theme || 'auto';
    document.querySelectorAll('[data-settheme]').forEach(function (b) { b.setAttribute('aria-pressed', String(b.dataset.settheme === mode)); });
  }
  document.querySelectorAll('[data-swatch]').forEach(function (b) {
    b.addEventListener('click', function () { root.dataset.seed = b.dataset.swatch; store('wynland-seed', b.dataset.swatch); markSeed(); });
  });
  document.querySelectorAll('[data-settheme]').forEach(function (b) {
    b.addEventListener('click', function () {
      var m = b.dataset.settheme;
      if (m === 'auto') delete root.dataset.theme; else root.dataset.theme = m;
      store('wynland-theme', m); markSeed();
    });
  });
  markSeed();

  /* ================= app bar, FAB, wavy progress ================= */
  var bar = document.querySelector('.top'), fab = document.querySelector('.fab');
  var wave = document.querySelector('.wavy-progress'), wpath = wave && wave.querySelector('.active'), wtrack = wave && wave.querySelector('.track'), wstop = wave && wave.querySelector('.stop');
  var lastY = scrollY, phase = 0, waveUntil = 0, waving = false, prog = 0;
  function drawWave() {
    var W = wave.clientWidth, H = 14, mid = H / 2, amp = 3, wl = 40, x = Math.max(0, prog * W), gap = 6;
    var d = 'M0 ' + mid;
    for (var px = 0; px <= x; px += 2) d += ' L' + px.toFixed(1) + ' ' + (mid + amp * Math.sin((px / wl) * TAU - phase)).toFixed(2);
    wpath.setAttribute('d', x > 1 ? d : '');
    var tx = Math.min(W - 6, x + gap);
    wtrack.setAttribute('d', tx < W - 6 ? 'M' + tx + ' ' + mid + ' L' + (W - 6) + ' ' + mid : '');
    wstop.setAttribute('cx', W - 4); wstop.setAttribute('cy', mid);
  }
  function waveLoop(now) {
    phase = (phase + .08) % TAU; drawWave();
    if (now < waveUntil) requestAnimationFrame(waveLoop); else waving = false;
  }
  function onScroll() {
    var y = scrollY, h = root.scrollHeight - innerHeight;
    if (bar) bar.classList.toggle('lifted', y > 8);
    if (fab) { if (y > lastY + 4 && y > 240) fab.classList.add('small'); else if (y < lastY - 4 || y < 240) fab.classList.remove('small'); }
    lastY = y;
    if (wave) {
      prog = h > 0 ? Math.min(1, y / h) : 0;
      waveUntil = performance.now() + 900;
      if (!waving && !still) { waving = true; requestAnimationFrame(waveLoop); } else if (still) drawWave();
    }
  }
  addEventListener('scroll', onScroll, { passive: true });
  addEventListener('resize', function () { if (wave) drawWave(); });
  onScroll(); if (wave) drawWave();

  /* ================= reveal on scroll ================= */
  root.classList.add('js');
  var rv = document.querySelectorAll('.reveal');
  if (still || !('IntersectionObserver' in window)) rv.forEach(function (e) { e.classList.add('in'); });
  else {
    var io = new IntersectionObserver(function (es) {
      var k = 0;
      es.forEach(function (e) { if (e.isIntersecting) { e.target.style.setProperty('--d', (k++ * 60) + 'ms'); e.target.classList.add('in'); io.unobserve(e.target); } });
    }, { rootMargin: '0px 0px -8% 0px' });
    rv.forEach(function (e) { io.observe(e); });
  }

  /* ================= headline: words rise in sequence ================= */
  if (!still) document.querySelectorAll('.split').forEach(function (h) {
    h.querySelectorAll('[data-l]').forEach(function (sp) {
      var words = sp.textContent.trim().split(/\s+/); sp.textContent = '';
      words.forEach(function (w, i) {
        var o = document.createElement('span'), s = document.createElement('span');
        o.className = 'wo'; s.className = 'wi'; s.style.setProperty('--k', i); s.textContent = w;
        o.appendChild(s); sp.appendChild(o); if (i < words.length - 1) sp.appendChild(document.createTextNode(' '));
      });
    });
  });

  /* ================= copy code ================= */
  document.querySelectorAll('[data-copy]').forEach(function (b) {
    b.addEventListener('click', function () {
      var pre = b.parentNode.querySelector('pre'), ic = b.querySelector('.ms');
      (navigator.clipboard ? navigator.clipboard.writeText(pre.innerText) : Promise.reject()).then(function () {
        ic.textContent = 'check'; setTimeout(function () { ic.textContent = 'content_copy'; }, 1600);
      }, function () {});
    });
  });

  /* ================= multi-browse carousel ================= */
  document.querySelectorAll('[data-carousel]').forEach(function (c) {
    var track = c.querySelector('.track'), items = [].slice.call(track.children), n = items.length;
    var pos = 0, vel = 0, target = 0, anim = false, drag = null, wheelT = 0, GAP = 8;
    function sizes() {
      var W = track.clientWidth + GAP, narrow = W < 640;
      var L = W * (narrow ? .7 : .58), M = W * (narrow ? .2 : .28), S = W - L - M;
      return [L, M, S];
    }
    function state(p, K) { /* widths at an integer position p */
      var w = new Array(n).fill(0);
      if (p <= n - 3) { w[p] = K[0]; w[p + 1] = K[1]; w[p + 2] = K[2]; }
      else if (p === n - 2) { w[n - 3] = K[1]; w[n - 2] = K[0]; w[n - 1] = K[2]; }
      else { w[n - 3] = K[2]; w[n - 2] = K[1]; w[n - 1] = K[0]; }
      return w;
    }
    function layout() {
      var K = sizes(), p = Math.max(0, Math.min(n - 1, pos)), a = Math.floor(p), b = Math.min(n - 1, a + 1), f = p - a;
      var wa = state(a, K), wb = state(b, K), over = pos - p;
      items.forEach(function (it, i) {
        var w = wa[i] + (wb[i] - wa[i]) * f;
        if (over < 0 && i === 0) w += -over * 60; else if (over > 0 && i === n - 1) w += over * 60; /* rubber band */
        it.style.width = Math.max(0, w).toFixed(2) + 'px';
        var cap = it.querySelector('figcaption'); if (cap) cap.style.opacity = Math.max(0, Math.min(1, (w - K[0] * .8) / (K[0] * .2))).toFixed(3);
        it.setAttribute('aria-hidden', w < 2 ? 'true' : 'false');
      });
      var ai = Math.round(p);
      c.querySelectorAll('.dots i').forEach(function (d, i) { d.classList.toggle('on', i === ai); });
      var pv = c.querySelector('[data-prev]'), nx = c.querySelector('[data-next]');
      if (pv) pv.disabled = ai === 0; if (nx) nx.disabled = ai === n - 1;
    }
    function go(t) {
      target = Math.max(0, Math.min(n - 1, t));
      if (still) { pos = target; vel = 0; layout(); return; }
      if (!anim) { anim = true; var prev = performance.now(); requestAnimationFrame(function step(now) {
        var dt = Math.min(.032, (now - prev) / 1000); prev = now;
        for (var s = 0; s < 4; s++) { vel += (-380 * (pos - target) - 2 * .8 * Math.sqrt(380) * vel) * dt / 4; pos += vel * dt / 4; }
        if (Math.abs(pos - target) < 1e-4 && Math.abs(vel) < 1e-3) { pos = target; vel = 0; anim = false; }
        layout(); if (anim && !drag) requestAnimationFrame(step); else anim = false;
      }); }
    }
    var dots = c.querySelector('.dots');
    items.forEach(function (it, i) {
      if (dots) { var d = document.createElement('i'); d.addEventListener('click', function () { go(i); }); dots.appendChild(d); }
      it.addEventListener('click', function () { if (!moved) go(i); });
    });
    var pvb = c.querySelector('[data-prev]'), nxb = c.querySelector('[data-next]');
    if (pvb) pvb.addEventListener('click', function () { go(Math.round(pos) - 1); });
    if (nxb) nxb.addEventListener('click', function () { go(Math.round(pos) + 1); });
    var moved = false, samples = [];
    track.addEventListener('pointerdown', function (e) {
      if (e.button > 0) return;
      drag = { x: e.clientX, p: pos, step: sizes()[0] }; moved = false; samples = [[performance.now(), pos]]; vel = 0;
      track.setPointerCapture(e.pointerId);
    });
    track.addEventListener('pointermove', function (e) {
      if (!drag) return;
      var dx = e.clientX - drag.x; if (Math.abs(dx) > 6) moved = true;
      var p = drag.p - dx / drag.step;
      if (p < 0) p = -Math.sqrt(-p) * .25; if (p > n - 1) p = n - 1 + Math.sqrt(p - n + 1) * .25;
      pos = p; layout();
      samples.push([performance.now(), pos]); if (samples.length > 6) samples.shift();
    });
    function release() {
      if (!drag) return; drag = null;
      var a = samples[0], b = samples[samples.length - 1], v = b && a && b[0] > a[0] ? (b[1] - a[1]) / ((b[0] - a[0]) / 1000) : 0;
      vel = v; go(Math.round(pos + v * .18));
      setTimeout(function () { moved = false; }, 0);
    }
    track.addEventListener('pointerup', release); track.addEventListener('pointercancel', release);
    track.addEventListener('wheel', function (e) {
      if (Math.abs(e.deltaX) <= Math.abs(e.deltaY)) return;
      e.preventDefault(); pos = Math.max(-.2, Math.min(n - .8, pos + e.deltaX / sizes()[0])); layout();
      clearTimeout(wheelT); wheelT = setTimeout(function () { go(Math.round(pos)); }, 120);
    }, { passive: false });
    c.addEventListener('keydown', function (e) { if (e.key === 'ArrowRight') { go(Math.round(pos) + 1); e.preventDefault(); } if (e.key === 'ArrowLeft') { go(Math.round(pos) - 1); e.preventDefault(); } });
    addEventListener('resize', layout);
    layout();
  });
})();
