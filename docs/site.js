/* WynlandOS site: Material 3 Expressive behaviour.
   Shapes follow Material's RoundedPolygon: straight edges, corners rounded with circular arcs whose cuts are
   shared fairly along each edge. Outlines are sampled as radii around the shape's centre of rotation, and a morph
   is a blend of whole outlines on springs (see "morphing"), so every frame of it is a symmetric shape. */
(function () {
  'use strict';
  var root = document.documentElement;
  var still = matchMedia('(prefers-reduced-motion: reduce)').matches;
  var N = 240, TAU = Math.PI * 2;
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
    /* keep the origin as the centre: shapes turn about it, and a bounding-box centre makes odd ones wobble */
    var m = pts.length, i, j, k = 1 / Math.max.apply(null, pts.map(function (p) { return Math.hypot(p[0], p[1]); }));
    var P = pts.map(function (p) { return [p[0] * k, p[1] * k]; });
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
  /* how many times a shape repeats in one turn; 0 fits everything */
  var FOLD = { circle: 0, square: 4, diamond: 4, triangle: 3, pentagon: 5, gem: 6, sunny: 8, verysunny: 8, cookie4: 4, cookie6: 6, cookie7: 7, cookie9: 9, cookie12: 12, clover4: 4, clover8: 8, burst: 12, softburst: 10, flower: 8 };
  /* a shape = its mean radius + the relative deviation from it */
  var MEAN = {}, DEV = {};
  Object.keys(SHAPES).forEach(function (n) {
    var r = SHAPES[n], sum = 0, d = new Float32Array(N);
    for (var j = 0; j < N; j++) sum += r[j];
    MEAN[n] = sum / N;
    for (j = 0; j < N; j++) d[j] = r[j] / MEAN[n] - 1;
    DEV[n] = d;
  });
  var COS = [], SIN = [];
  for (var q0 = 0; q0 < N; q0++) { COS.push(50 * Math.cos(q0 / N * TAU)); SIN.push(50 * Math.sin(q0 / N * TAU)); }
  function clip(r) {
    var p = new Array(N);
    for (var j = 0; j < N; j++) p[j] = (50 + r[j] * COS[j]).toFixed(2) + '% ' + (50 + r[j] * SIN[j]).toFixed(2) + '%';
    return 'polygon(' + p.join(',') + ')';
  }
  window.WynShapes = { SHAPES: SHAPES, clip: clip };

  /* ================= one clock for everything that moves =================
     A job gets the frame time in seconds and returns false when it has come to rest. */
  var jobs = [], ticking = false, last = 0;
  function run(job) {
    if (jobs.indexOf(job) < 0) jobs.push(job);
    if (!ticking) { ticking = true; last = 0; requestAnimationFrame(tick); }
  }
  function tick(now) {
    var dt = last ? Math.min(.05, Math.max(0, (now - last) / 1000)) : 1 / 60; last = now;
    jobs = jobs.filter(function (j) { return j(dt) !== false; });
    if (jobs.length) requestAnimationFrame(tick); else ticking = false;
  }
  /* spring s = {x, v} towards t; k is stiffness, z damping ratio */
  function spring(s, t, k, z, dt) {
    var n = Math.max(1, Math.ceil(dt / .004)), h = dt / n, c = 2 * z * Math.sqrt(k);
    while (n--) { s.v += (k * (t - s.x) - c * s.v) * h; s.x += s.v * h; }
  }
  function rested(s, t, e) { return Math.abs(s.x - t) < e && Math.abs(s.v) < e * 10; }

  /* ================= morphing =================
     Blending a 9-lobed outline straight into a 12-lobed one gives lopsided frames: the lobes beat against each
     other. So shapes whose lobes do not line up hand over in turn: the old lobes sink into a round, the new ones
     grow out of it, both turning the same way. Shapes that do line up (sunny to verysunny, anything to a circle)
     blend directly. Every layer keeps its own weight, angle and speed, so a morph can be turned round midway. */
  var SPR = { fast: [800, .75], normal: [420, .75], slow: [220, .78], loader: [420, .72] };
  function fits(a, b) { a = FOLD[a]; b = FOLD[b]; return !a || !b || a % b === 0 || b % a === 0; }
  function Morph(el, name, spr, twist) {
    var s = SPR[spr] || SPR.normal, me = this;
    this.el = el; this.k = s[0]; this.z = s[1]; this.twist = twist !== false; this.name = name;
    this.size = { x: MEAN[name], v: 0 };
    this.layers = [{ n: name, w: { x: 1, v: 0 }, a: { x: 0, v: 0 }, at: 0 }];
    this.r = new Float32Array(N);
    this.job = function (dt) { return me.step(dt); };
    this.draw();
  }
  Morph.prototype.draw = function () {
    var r = this.r; r.fill(this.size.x);
    for (var i = 0; i < this.layers.length; i++) {
      var l = this.layers[i], d = DEV[l.n], w = l.w.x * this.size.x;
      if (!FOLD[l.n]) continue;
      var sh = (((-l.a.x / TAU) % 1) + 1) % 1 * N, b = Math.floor(sh), f = sh - b;
      for (var j = 0; j < N; j++) { var p = (j + b) % N, q = p + 1 === N ? 0 : p + 1; r[j] += w * (d[p] + (d[q] - d[p]) * f); }
    }
    for (j = 0; j < N; j++) r[j] = r[j] > 1 ? 1 : r[j] < 0 ? 0 : r[j];
    this.el.style.clipPath = clip(r);
  };
  Morph.prototype.to = function (name) {
    if (!SHAPES[name] || name === this.name) return;
    var from = this.name, turn = this.twist && !fits(from, name), next = null;
    this.name = name;
    if (still) { this.layers = [{ n: name, w: { x: 1, v: 0 }, a: { x: 0, v: 0 }, at: 0 }]; this.size.x = MEAN[name]; this.draw(); return; }
    this.layers.forEach(function (l) { if (l.n === name) next = l; else if (l.n === from && turn) l.at = Math.PI / FOLD[from]; });
    if (next) next.at = 0;
    else this.layers.push({ n: name, w: { x: 0, v: 0 }, a: { x: turn ? -Math.PI / FOLD[name] : 0, v: 0 }, at: 0 });
    run(this.job);
  };
  Morph.prototype.step = function (dt) {
    var me = this, busy = 0, done = true;
    this.layers.forEach(function (l) { if (l.n !== me.name && !fits(l.n, me.name)) busy += Math.abs(l.w.x); });
    spring(this.size, MEAN[this.name], this.k, 1, dt);
    this.layers = this.layers.filter(function (l) {
      var on = l.n === me.name, goal = on ? Math.max(0, 1 - 6 * busy) : 0;
      spring(l.w, goal, on || fits(l.n, me.name) ? me.k : me.k * 3, on ? me.z : 1, dt);
      spring(l.a, l.at, me.k * .6, 1, dt);
      if (!on) { if (rested(l.w, 0, 2e-3)) return false; done = false; }
      else if (!rested(l.w, 1, 1e-3) || !rested(l.a, 0, 1e-3)) done = false;
      return true;
    });
    if (done && rested(this.size, MEAN[this.name], 1e-3)) {
      this.size = { x: MEAN[this.name], v: 0 }; this.layers[0].w = { x: 1, v: 0 }; this.layers[0].a = { x: 0, v: 0 };
      this.draw(); return false;
    }
    this.draw();
  };
  function visible(el, cb) {
    if (!('IntersectionObserver' in window)) return cb(true);
    new IntersectionObserver(function (es) { cb(es[0].isIntersecting); }).observe(el);
  }

  document.querySelectorAll('[data-shape]').forEach(function (el) {
    var names = el.dataset.shape.split(/\s+/), m = new Morph(el, names[0], el.dataset.spring), base = 0, over = false;
    el._morph = m;
    var hover = el.dataset.hover, host = el.closest(el.dataset.hoverHost || '[data-hover-host]') || el;
    function next() { base = (base + 1) % names.length; if (!over) m.to(names[base]); }
    if (hover) { /* a finger has no hover: it would leave the shape stuck or flash it on every tap */
      host.addEventListener('pointerenter', function (e) { if (e.pointerType === 'touch') return; over = true; m.to(hover); });
      host.addEventListener('pointerleave', function () { if (!over) return; over = false; m.to(names[base]); });
    }
    var on = false, timer = 0, dwell = +(el.dataset.dwell || 4000);
    function wait() { clearInterval(timer); timer = setInterval(function () { if (on && !document.hidden) next(); }, dwell); }
    if (names.length > 1 && !still) { visible(el, function (v) { on = v; }); wait(); }
    if (el.dataset.press) el.addEventListener('click', function () { over = false; next(); if (!still) wait(); });
  });

  /* ================= pixel-art mascot =================
     One art pixel must cover a whole number of screen pixels, also at 125% zoom or on a 2.625x phone. */
  document.querySelectorAll('.mascot, .sleeper').forEach(function (box) {
    var img = box.querySelector('img'), part = box.classList.contains('mascot') ? .8 : 1; /* the mascot stays inside its shape */
    function fit() {
      var dpr = window.devicePixelRatio || 1;
      img.style.setProperty('--px', Math.max(1, Math.floor(box.clientWidth * part * dpr / 64)) / dpr + 'px');
    }
    fit(); addEventListener('resize', fit);
  });

  /* ================= New Year =================
     From 15 December to 14 January by the visitor's clock; ?ny=1 and ?ny=0 show it on or off. Nothing of it is in the
     pages themselves, so out of season the site is as it was. */
  (function () {
    var now = new Date(), m = now.getMonth(), day = now.getDate(), ask = /[?&]ny=([01])/.exec(location.search);
    if (ask ? ask[1] === '0' : !(m === 11 && day >= 15 || m === 0 && day <= 14)) return;
    root.classList.add('ny');
    var year = now.getFullYear() + (m > 5 ? 1 : 0);

    /* the manul puts on a hat */
    [['.mascot', 'mascot-ny'], ['.sleeper', 'manul-sleep-ny']].forEach(function (p) {
      var box = document.querySelector(p[0]); if (!box) return;
      box.querySelector('source').srcset = p[1] + '.png?v=18'; box.querySelector('img').src = p[1] + '.gif?v=18';
    });

    /* greeting beside the first chip */
    var chip = document.querySelector('.hero .chip');
    if (chip) {
      var hi = document.createElement('span'); hi.className = 'chip rise ny-chip';
      hi.innerHTML = '<span class="ms" aria-hidden="true">celebration</span><span data-l="ru">С Новым ' + year + ' годом!</span><span data-l="en">Happy New Year ' + year + '!</span>';
      chip.after(hi);
    }

    /* fairy lights along the top of the hero: a cable in swags, sockets, glass bulbs that light up in turn */
    var COL = ['#ff4d4d', '#ffd23f', '#3ddc84', '#ff7ad9'], L = 150, SAG = 72;
    var defs = COL.map(function (c, i) {
      return '<radialGradient id="ny-g' + i + '"><stop offset="0" stop-color="' + c + '" stop-opacity=".75"/><stop offset=".45" stop-color="' + c + '" stop-opacity=".28"/><stop offset="1" stop-color="' + c + '" stop-opacity="0"/></radialGradient>';
    }).join('');
    var GLASS = 'd="M-3.5 5C-9.5 11-7.5 22 0 23C7.5 22 9.5 11 3.5 5Z"', cable = '', bulbs = '', k = 0;
    for (var s = 0; s < 9; s++) { /* 9 swags of 150 cover the widest hero */
      cable += 'M' + s * L + ' -2Q' + (s + .5) * L + ' ' + (SAG / 2 - 2) + ' ' + (s + 1) * L + ' -2';
      [.13, .38, .62, .87].forEach(function (t) {
        var i = k % 4, tilt = -Math.atan(SAG * (1 - 2 * t) / L) * 180 / Math.PI * .5; /* leans out a little where the cable is steep */
        bulbs += '<g transform="translate(' + ((s + t) * L).toFixed(1) + ' ' + (SAG * t * (1 - t) - 2).toFixed(1) + ') rotate(' + tilt.toFixed(1) + ')"><g class="ny-sway" style="--k:' + k % 5 + '">' +
          '<path ' + GLASS + ' fill="' + COL[i] + '" opacity=".4"/>' +
          '<g class="ny-lit" style="--k:' + i + '"><circle cy="14" r="24" fill="url(#ny-g' + i + ')"/><path ' + GLASS + ' fill="' + COL[i] + '"/><ellipse cy="16" rx="3.4" ry="4.6" fill="#fff" opacity=".65"/></g>' +
          '<path d="M-4.5 9.5Q-5.5 13-4.6 16" fill="none" stroke="#fff" stroke-width="1.4" stroke-linecap="round" opacity=".7"/>' +
          '<rect x="-4" y="-2" width="8" height="8" rx="1.8" fill="#123524"/><path d="M-4 1.2H4M-4 3.6H4" stroke="#2c6b4a" stroke-width="1"/></g></g>';
        k++;
      });
    }
    document.querySelectorAll('.hero, .pagehero').forEach(function (h) {
      h.insertAdjacentHTML('beforeend', '<svg class="ny-lights" width="1350" height="64" viewBox="0 0 1350 64" aria-hidden="true"><defs>' + defs + '</defs><path class="ny-cable" d="' + cable + '"/>' + bulbs + '</svg>');
    });

    /* square snowflakes, in the manul's pixel style, behind the text */
    if (!still) document.querySelectorAll('.hero, .pagehero, .bkl-main').forEach(function (h) {
      var c = document.createElement('canvas'), g = c.getContext('2d'), W = 0, H = 0, flakes = [], on = false;
      c.className = 'ny-snow'; c.setAttribute('aria-hidden', 'true'); h.appendChild(c);
      function flake(y) { var s = 2 + Math.floor(Math.random() * 3); return { x: Math.random() * W, y: y, s: s, v: 10 + s * 8 + Math.random() * 10, p: Math.random() * TAU, a: .25 + s * .1 }; }
      function size() {
        if (h.clientWidth === W && h.clientHeight === H) return;
        W = c.width = h.clientWidth; H = c.height = h.clientHeight;
        var n = Math.min(80, Math.round(W * H / 9000)); flakes = [];
        while (n--) flakes.push(flake(Math.random() * H));
      }
      function snow(dt) {
        if (!on) return false;
        g.clearRect(0, 0, W, H); g.fillStyle = '#fff';
        flakes.forEach(function (f, i) {
          f.y += f.v * dt; f.p += dt;
          if (f.y > H) flakes[i] = f = flake(-4);
          g.globalAlpha = f.a; g.fillRect(Math.round(f.x + Math.sin(f.p) * 8), Math.round(f.y), f.s, f.s);
        });
      }
      size(); addEventListener('resize', size);
      if (window.ResizeObserver) new ResizeObserver(size).observe(h);
      visible(h, function (v) { on = v; if (v) run(snow); });
    });
  })();

  /* ================= loading indicator (M3 Expressive) ================= */
  if (!still) document.querySelectorAll('.loader i').forEach(function (el) {
    var seq = ['softburst', 'cookie9', 'pentagon', 'verysunny', 'cookie4', 'circle', 'clover4'], i = 0, on = false;
    var m = new Morph(el, seq[0], 'loader', false), ang = { x: 0, v: 0 }, goal = 0, drift = 0, since = 0;
    function job(dt) {
      if (!on) return false;
      since += dt; drift = (drift + dt * 77) % 360;
      if (since > .8) { since = 0; i = (i + 1) % seq.length; m.to(seq[i]); goal += 90; }
      spring(ang, goal, 160, .9, dt);
      if (goal >= 360 && ang.x >= 360) { goal -= 360; ang.x -= 360; }
      el.style.transform = 'rotate(' + (ang.x + drift).toFixed(2) + 'deg)';
    }
    visible(el, function (v) { on = v; if (v) run(job); });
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
  /* a change that repaints the whole page (colours, language) crossfades as one picture, not piece by piece */
  function repaint(fn) {
    if (still || !document.startViewTransition) return fn();
    root.classList.add('repaint');
    var n = repaint.n = (repaint.n || 0) + 1, t = document.startViewTransition(fn);
    function end() { if (n === repaint.n) root.classList.remove('repaint'); }
    t.ready.catch(function () {}); t.finished.then(end, end);
  }
  function setLang(l) {
    root.dataset.lang = l; root.lang = l; store('wynland-lang', l);
    document.querySelectorAll('[data-setlang]').forEach(function (b) { b.setAttribute('aria-pressed', String(b.dataset.setlang === l)); });
    placeIndicator(); measureFab();
  }
  document.querySelectorAll('[data-setlang]').forEach(function (b) { b.addEventListener('click', function () { if (b.dataset.setlang !== root.dataset.lang) repaint(function () { var back = keepPlace(); setLang(b.dataset.setlang); back(); }); }); });

  /* ================= wiki: both languages have the same headings in the same order ================= */
  function heads(l) { return [].slice.call(document.querySelectorAll('.article > [data-l="' + l + '"] [id]')); }
  function keepPlace() { /* changing the language leaves the reader at the same heading */
    var hs = heads(root.dataset.lang), i = hs.length; while (i-- && hs[i].getBoundingClientRect().top > 200);
    if (i < 0) return function () {};
    var y = hs[i].getBoundingClientRect().top;
    return function () { var h = heads(root.dataset.lang)[i]; if (h) scrollBy({ top: h.getBoundingClientRect().top - y, behavior: 'instant' }); };
  }
  function findPlace() { /* a link to a heading in the language that is not shown */
    var id; try { id = decodeURIComponent(location.hash.slice(1)); } catch (e) { return; }
    var h = id && document.getElementById(id); if (!h || h.offsetParent) return;
    var i = heads(root.dataset.lang === 'ru' ? 'en' : 'ru').indexOf(h), to = i < 0 ? null : heads(root.dataset.lang)[i];
    if (to) to.scrollIntoView({ behavior: 'instant' });
  }
  addEventListener('hashchange', findPlace); addEventListener('load', findPlace);
  document.querySelectorAll('.wk-drop').forEach(function (d) { d.addEventListener('click', function (e) { if (e.target.closest('.wk-toc a')) d.open = false; }); });

  /* ================= nav indicator ================= */
  var nav = document.querySelector('.nav'), ind = nav && nav.querySelector('.ind');
  function placeIndicator(link, glide) {
    if (!ind) return;
    var cur = link && link.nodeType ? link : nav.querySelector('[aria-current="page"]'); if (!cur) return;
    ind.style.transition = glide === true ? '' : 'none';
    ind.style.transform = 'translateX(' + cur.offsetLeft + 'px)'; ind.style.width = cur.offsetWidth + 'px';
    if (glide !== true) void ind.offsetWidth;
  }
  function measureFab() {
    var l = document.querySelector('.fab .lbl'); if (l) l.style.setProperty('--w', l.scrollWidth + 'px');
  }
  setLang(root.dataset.lang || 'ru');
  function settle() { placeIndicator(); measureFab(); }
  addEventListener('resize', settle);
  if (document.fonts) document.fonts.ready.then(settle);
  if (nav) { /* the pill starts under the page we came from and glides to this one */
    var links = [].slice.call(nav.querySelectorAll('a')), here = links.indexOf(nav.querySelector('[aria-current="page"]')), was = null;
    try { was = sessionStorage.getItem('wynland-nav'); sessionStorage.setItem('wynland-nav', here); } catch (e) {}
    if (!still && was !== null && links[was] && +was !== here) {
      placeIndicator(links[was]);
      requestAnimationFrame(function () { requestAnimationFrame(function () { placeIndicator(null, true); }); });
    }
    addEventListener('pageshow', function (e) { if (e.persisted) { try { sessionStorage.setItem('wynland-nav', here); } catch (x) {} } });
  }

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
    b.addEventListener('click', function () { store('wynland-seed', b.dataset.swatch); repaint(function () { root.dataset.seed = b.dataset.swatch; markSeed(); }); });
  });
  document.querySelectorAll('[data-settheme]').forEach(function (b) {
    b.addEventListener('click', function () {
      var m = b.dataset.settheme;
      store('wynland-theme', m);
      repaint(function () { if (m === 'auto') delete root.dataset.theme; else root.dataset.theme = m; markSeed(); });
    });
  });
  markSeed();

  /* ================= time without the big kernel lock ================= */
  document.querySelectorAll('[data-since]').forEach(function (box) {
    var since = Date.parse(box.dataset.since), shown = {};
    var RU = { d: { one: 'день', few: 'дня', many: 'дней' }, h: { one: 'час', few: 'часа', many: 'часов' }, m: { one: 'минута', few: 'минуты', many: 'минут' }, s: { one: 'секунда', few: 'секунды', many: 'секунд' } };
    var EN = { d: ['day', 'days'], h: ['hour', 'hours'], m: ['minute', 'minutes'], s: ['second', 'seconds'] };
    function ru(n) { var a = n % 10, b = n % 100; return a === 1 && b !== 11 ? 'one' : a > 1 && a < 5 && (b < 12 || b > 14) ? 'few' : 'many'; }
    function put(k, n) {
      if (shown[k] === n) return; shown[k] = n;
      box.querySelector('[data-count="' + k + '"]').textContent = n;
      var u = box.querySelector('[data-unit="' + k + '"]');
      u.querySelector('[data-l="ru"]').textContent = RU[k][ru(n)];
      u.querySelector('[data-l="en"]').textContent = EN[k][n === 1 ? 0 : 1];
    }
    function count() {
      var ms = Date.now() - since, s = Math.max(0, Math.floor(ms / 1000));
      put('d', Math.floor(s / 86400)); put('h', Math.floor(s / 3600) % 24); put('m', Math.floor(s / 60) % 60); put('s', s % 60);
      setTimeout(count, 1000 - ((ms % 1000) + 1000) % 1000 + 5); /* right after the next whole second, so none is skipped */
    }
    count();
  });

  /* ================= app bar, FAB, wavy progress ================= */
  var bar = document.querySelector('.top'), fab = document.querySelector('.fab');
  var wave = document.querySelector('.wavy-progress'), wpath = wave && wave.querySelector('.active'), wtrack = wave && wave.querySelector('.track'), wstop = wave && wave.querySelector('.stop');
  var turnY = scrollY, down = false, phase = 0, amp = 0, idle = 1, goalP = 0, prog = { x: 0, v: 0 };
  function drawWave() {
    var W = wave.clientWidth, mid = 7, wl = 40, x = Math.max(0, Math.min(1, prog.x)) * W, d = 'M0 ' + (mid - amp * Math.sin(phase)).toFixed(2);
    for (var px = 2; px <= x; px += 2) d += 'L' + px + ' ' + (mid + amp * Math.sin((px / wl) * TAU - phase)).toFixed(2);
    wpath.setAttribute('d', x > 1 ? d : '');
    var tx = x > 1 ? x + 8 : 2;
    wtrack.setAttribute('d', tx < W - 6 ? 'M' + tx.toFixed(1) + ' ' + mid + 'L' + (W - 6) + ' ' + mid : '');
    wstop.setAttribute('cx', W - 4); wstop.setAttribute('cy', mid);
  }
  /* the wave rises while the page scrolls and lies flat when it stops */
  function waveJob(dt) {
    idle += dt; phase = (phase + dt * 5) % TAU;
    var up = idle < .25 && goalP > .01 && goalP < .99;
    amp += ((up ? 3 : 0) - amp) * (1 - Math.exp(-dt * (up ? 9 : 5)));
    spring(prog, goalP, 500, 1, dt);
    var end = !up && amp < .03 && rested(prog, goalP, 2e-4);
    if (end) { amp = 0; prog = { x: goalP, v: 0 }; }
    drawWave();
    return !end;
  }
  function onScroll() {
    var h = root.scrollHeight - innerHeight, y = Math.max(0, Math.min(h, scrollY));
    if (bar) bar.classList.toggle('lifted', y > 8);
    if (fab) { /* turnY: where the scroll last changed direction */
      if (down ? y > turnY : y < turnY) turnY = y;
      else if (Math.abs(y - turnY) > 24) { down = !down; turnY = y; }
      fab.classList.toggle('small', down && y > 240);
    }
    if (wave) {
      goalP = h > 0 ? y / h : 0; idle = 0;
      if (still) { prog.x = goalP; drawWave(); } else run(waveJob);
    }
  }
  addEventListener('scroll', onScroll, { passive: true });
  addEventListener('resize', function () { onScroll(); if (wave) drawWave(); });
  onScroll(); prog.x = goalP; if (wave) drawWave();

  /* ================= entrances =================
     Web animations, not transitions: they leave the elements' own hover transitions alone, and are gone when done. */
  var DECEL = 'cubic-bezier(.05, .7, .1, 1)';
  function enter(el, delay, dy, dur) {
    el.animate([{ opacity: 0 }, { opacity: 1 }], { duration: dur * .5, delay: delay, easing: 'linear', fill: 'backwards' });
    el.animate([{ transform: 'translateY(' + dy + ')' }, { transform: 'none' }], { duration: dur, delay: delay, easing: DECEL, fill: 'backwards' });
  }
  var rv = document.querySelectorAll('.reveal');
  if (!still && 'IntersectionObserver' in window && root.animate) {
    root.classList.add('js');
    var io = new IntersectionObserver(function (es) {
      var k = 0;
      es.forEach(function (e) {
        if (!e.isIntersecting) return;
        io.unobserve(e.target); e.target.classList.add('in');
        if (e.boundingClientRect.bottom > 0) enter(e.target, Math.min(k++, 5) * 50, '20px', 550);
      });
    }, { rootMargin: '0px 0px -6% 0px' });
    rv.forEach(function (e) { io.observe(e); });

    /* headline: words come up one after another, once; then the markup is put back as it was */
    document.querySelectorAll('.split [data-l]').forEach(function (sp) {
      if (!sp.offsetParent) return; /* the other language */
      var text = sp.textContent, words = text.trim().split(/\s+/), end = 0; sp.textContent = '';
      words.forEach(function (w, i) {
        var s = document.createElement('span'); s.className = 'word'; s.textContent = w;
        sp.appendChild(s); if (i < words.length - 1) sp.appendChild(document.createTextNode(' '));
        enter(s, end = 40 + i * 40, '.4em', 600);
      });
      setTimeout(function () { sp.textContent = text; }, end + 700);
    });
    document.querySelectorAll('.rise').forEach(function (e, i) { enter(e, 120 + i * 60, '16px', 600); });
  }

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
    var P = { x: 0, v: 0 }, target = 0, drag = null, moved = false, samples = [], wheelT = 0, GAP = 8;
    var imgs = items.map(function (it) { return it.querySelector('img'); }), caps = items.map(function (it) { return it.querySelector('figcaption'); });
    var pvb = c.querySelector('[data-prev]'), nxb = c.querySelector('[data-next]'), dots = c.querySelector('.dots');
    function sizes() {
      var W = track.clientWidth + GAP, narrow = W < 640;
      var L = W * (narrow ? .87 : .72), M = W * (narrow ? .13 : .19), S = Math.max(0, W - L - M);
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
      var K = sizes(), p = Math.max(0, Math.min(n - 1, P.x)), a = Math.floor(p), b = Math.min(n - 1, a + 1), f = p - a;
      var wa = state(a, K), wb = state(b, K);
      track.style.height = ((K[0] - GAP) * 9 / 16).toFixed(1) + 'px'; /* the open picture is a whole 16:9 screen */
      items.forEach(function (it, i) {
        var w = wa[i] + (wb[i] - wa[i]) * f;
        it.style.width = w.toFixed(2) + 'px';
        it.style.paddingRight = Math.min(GAP, w).toFixed(2) + 'px'; /* a hidden item takes no room at all */
        imgs[i].style.width = (K[0] - GAP).toFixed(2) + 'px'; /* the frame opens over a still picture; the picture is never rescaled */
        if (caps[i]) { caps[i].style.width = (K[0] - GAP).toFixed(2) + 'px'; caps[i].style.opacity = Math.max(0, Math.min(1, (w - K[0] * .8) / (K[0] * .2))).toFixed(3); }
        it.setAttribute('aria-hidden', w < 2 ? 'true' : 'false');
      });
      track.style.transform = P.x === p ? '' : 'translateX(' + ((p - P.x) * 160).toFixed(2) + 'px)'; /* rubber band */
    }
    function mark() { /* the controls follow where the carousel is going, not where it is */
      if (dots) [].forEach.call(dots.children, function (d, i) { d.classList.toggle('on', i === target); });
      if (pvb) pvb.disabled = target === 0; if (nxb) nxb.disabled = target === n - 1;
    }
    function job(dt) {
      if (drag && moved) return false;
      spring(P, target, 260, 1, dt);
      var end = rested(P, target, 5e-4);
      if (end) P = { x: target, v: 0 };
      layout(); return !end;
    }
    function go(t) {
      target = Math.max(0, Math.min(n - 1, t)); mark();
      if (still) { P = { x: target, v: 0 }; layout(); } else run(job);
    }
    items.forEach(function (it, i) {
      if (dots) { var d = document.createElement('i'); d.addEventListener('click', function () { go(i); }); dots.appendChild(d); }
      it.addEventListener('click', function () { if (!moved) go(i); });
    });
    if (pvb) pvb.addEventListener('click', function () { go(target - 1); });
    if (nxb) nxb.addEventListener('click', function () { go(target + 1); });
    track.addEventListener('pointerdown', function (e) {
      if (e.button > 0 || !e.isPrimary) return;
      drag = { x: e.clientX }; moved = false;
    });
    track.addEventListener('pointermove', function (e) {
      if (!drag || !e.isPrimary) return;
      if (!moved) { /* captured only once it is a drag, so that a tap still reaches the picture */
        if (Math.abs(e.clientX - drag.x) < 6) return;
        moved = true; drag = { x: e.clientX, p: P.x, step: sizes()[0] }; P.v = 0; samples = [];
        track.setPointerCapture(e.pointerId);
      }
      var p = drag.p - (e.clientX - drag.x) / drag.step, now = performance.now();
      if (p < 0) p = p / (1 - p * 2); else if (p > n - 1) p = n - 1 + (p - n + 1) / (1 + (p - n + 1) * 2);
      P.x = p; layout();
      samples.push([now, p]); while (samples.length > 2 && now - samples[0][0] > 90) samples.shift();
    });
    function release() {
      if (!drag) return; drag = null;
      if (!moved) return;
      var a = samples[0], b = samples[samples.length - 1], dt = b[0] - a[0];
      var v = dt > 0 && performance.now() - b[0] < 80 ? (b[1] - a[1]) / dt * 1000 : 0;
      P.v = Math.max(-6, Math.min(6, v));
      go(Math.round(P.x + Math.max(-.6, Math.min(.6, v * .2))));
      setTimeout(function () { moved = false; }, 0);
    }
    addEventListener('pointerup', release); track.addEventListener('pointercancel', release);
    track.addEventListener('wheel', function (e) {
      if (Math.abs(e.deltaX) <= Math.abs(e.deltaY)) return;
      e.preventDefault(); jobs = jobs.filter(function (j) { return j !== job; });
      P = { x: Math.max(0, Math.min(n - 1, P.x + e.deltaX / sizes()[0])), v: 0 }; layout();
      clearTimeout(wheelT); wheelT = setTimeout(function () { go(Math.round(P.x)); }, 120);
    }, { passive: false });
    c.addEventListener('keydown', function (e) { if (e.key === 'ArrowRight') { go(target + 1); e.preventDefault(); } if (e.key === 'ArrowLeft') { go(target - 1); e.preventDefault(); } });
    addEventListener('resize', layout);
    mark(); layout();
  });
})();
