/* WynlandOS site, Material 3 Expressive.
   - Material-style shapes (rounded stars and polygons) sampled as radial functions and morphed with a damped spring.
   - Spring physics for shape change; CSS linear() springs for press and hover.
   - Sliding nav indicator, multi-browse carousel, seed-colour picker, word-by-word variable-font headings. */
(function () {
  var root = document.documentElement;
  var still = matchMedia('(prefers-reduced-motion: reduce)').matches;
  var N = 160, TAU = Math.PI * 2;

  /* ---------- shapes ----------
     Each shape is a rounded polygon or star: straight edges, corners rounded by a tangent curve whose cut is
     clamped to half of the adjacent edges (the same rule as Material's RoundedPolygon). The outline is sampled
     densely, then ray-cast from the centre into N radii, so any two shapes can be morphed by interpolating
     their radii, and spun by shifting the sampling angle. */
  function outline(verts, round) {
    var n = verts.length, pts = [];
    for (var i = 0; i < n; i++) {
      var p = verts[(i + n - 1) % n], v = verts[i], q = verts[(i + 1) % n];
      var ax = p[0] - v[0], ay = p[1] - v[1], bx = q[0] - v[0], by = q[1] - v[1];
      var la = Math.hypot(ax, ay), lb = Math.hypot(bx, by);
      var ang = Math.acos(Math.max(-1, Math.min(1, (ax * bx + ay * by) / (la * lb))));
      var cut = Math.min(round / Math.tan(ang / 2), la / 2, lb / 2);
      var p1 = [v[0] + ax / la * cut, v[1] + ay / la * cut], p2 = [v[0] + bx / lb * cut, v[1] + by / lb * cut];
      for (var k = 0; k <= 14; k++) { var t = k / 14, u = 1 - t; pts.push([u * u * p1[0] + 2 * u * t * v[0] + t * t * p2[0], u * u * p1[1] + 2 * u * t * v[1] + t * t * p2[1]]); }
    }
    return pts;
  }
  function radial(pts) {
    var r = new Float32Array(N), m = pts.length;
    for (var j = 0; j < N; j++) {
      var th = (j / N) * TAU, dx = Math.cos(th), dy = Math.sin(th), best = 0;
      for (var i = 0; i < m; i++) {
        var a = pts[i], b = pts[(i + 1) % m], ex = b[0] - a[0], ey = b[1] - a[1], den = dx * ey - dy * ex;
        if (Math.abs(den) < 1e-12) continue;
        var s = (a[0] * ey - a[1] * ex) / den, u = (a[0] * dy - a[1] * dx) / den;
        if (s > 0 && u >= 0 && u <= 1 && s > best) best = s;
      }
      r[j] = best;
    }
    var mx = 0; for (j = 0; j < N; j++) mx = Math.max(mx, r[j]);
    for (j = 0; j < N; j++) r[j] /= mx;
    return r;
  }
  function star(n, inner, round, rot) {
    var v = [];
    for (var i = 0; i < n * 2; i++) { var a = (rot === undefined ? -Math.PI / 2 : rot) + i * Math.PI / n, d = i % 2 ? inner : 1; v.push([d * Math.cos(a), d * Math.sin(a)]); }
    return radial(outline(v, round));
  }
  function poly(n, round, rot) {
    var v = [];
    for (var i = 0; i < n; i++) { var a = (rot === undefined ? -Math.PI / 2 : rot) + i * TAU / n; v.push([Math.cos(a), Math.sin(a)]); }
    return radial(outline(v, round));
  }
  /* fully rounded lobes (cookie, flower, clover): corner-cutting turns the star into a smooth spline */
  function lobes(n, inner, rot) {
    var v = [], a0 = rot === undefined ? -Math.PI / 2 : rot;
    for (var i = 0; i < n * 2; i++) { var a = a0 + i * Math.PI / n, d = i % 2 ? inner : 1; v.push([d * Math.cos(a), d * Math.sin(a)]); }
    for (var it = 0; it < 4; it++) {
      var o = [];
      for (i = 0; i < v.length; i++) { var p = v[i], q = v[(i + 1) % v.length]; o.push([.75 * p[0] + .25 * q[0], .75 * p[1] + .25 * q[1]], [.25 * p[0] + .75 * q[0], .25 * p[1] + .75 * q[1]]); }
      v = o;
    }
    return radial(v);
  }
  var SHAPES = {
    circle: (function () { var r = new Float32Array(N); r.fill(1); return r; })(),
    cookie9: lobes(9, .7), cookie12: lobes(12, .76), sunny: star(8, .68, .1), burst: star(12, .72, .1),
    softburst: lobes(10, .7), clover: lobes(4, .42), flower: lobes(5, .56),
    pentagon: poly(5, .28), gem: poly(6, .22), diamond: poly(4, .3), square: poly(4, .34, Math.PI / 4), triangle: poly(3, .3)
  };
  function clip(r, rot) {
    var p = [], sh = Math.round(((rot || 0) / TAU) * N);
    for (var j = 0; j < N; j++) {
      var th = (j / N) * TAU, v = r[((j - sh) % N + N) % N];
      p.push((50 + 50 * v * Math.cos(th)).toFixed(2) + '% ' + (50 + 50 * v * Math.sin(th)).toFixed(2) + '%');
    }
    return 'polygon(' + p.join(',') + ')';
  }
  window.WynShapes = { SHAPES: SHAPES, clip: clip };
  document.querySelectorAll('[data-shape]').forEach(function (el) { el.style.clipPath = clip(SHAPES[el.dataset.shape] || SHAPES.circle); });

  /* ---------- spring-driven morphing ---------- */
  var morphs = [];
  document.querySelectorAll('[data-morph]').forEach(function (el) {
    var names = el.dataset.morph.split(' ');
    var m = { el: el, list: names.map(function (n) { return SHAPES[n] || SHAPES.circle; }), i: 0, x: 1, v: 0, t: 0, rot: 0, spin: +(el.dataset.spin || 0), dwell: +(el.dataset.dwell || 2600), on: true, buf: new Float32Array(N) };
    m.from = m.to = m.list[0]; m.buf.set(m.list[0]);
    el.style.clipPath = clip(m.buf);
    morphs.push(m);
  });
  if (morphs.length && !still) {
    if ('IntersectionObserver' in window) {
      var vis = new IntersectionObserver(function (es) { es.forEach(function (e) { morphs.forEach(function (m) { if (m.el === e.target) m.on = e.isIntersecting; }); }); });
      morphs.forEach(function (m) { vis.observe(m.el); });
    }
    var last = performance.now(), K = 190, C = 15; /* a little under critical damping: one soft overshoot */
    (function frame(now) {
      var dt = Math.min(.033, (now - last) / 1000); last = now;
      morphs.forEach(function (m) {
        if (!m.on) return;
        var dirty = false;
        m.t += dt * 1000;
        if (m.t > m.dwell) { m.t = 0; m.from = m.buf.slice(); m.i = (m.i + 1) % m.list.length; m.to = m.list[m.i]; m.x = 0; m.v = 0; }
        if (m.x !== 1 || m.v !== 0) {
          for (var s = 0; s < 4; s++) { var a = -K * (m.x - 1) - C * m.v; m.v += a * dt / 4; m.x += m.v * dt / 4; }
          if (Math.abs(m.x - 1) < .0006 && Math.abs(m.v) < .003) { m.x = 1; m.v = 0; }
          for (var j = 0; j < N; j++) m.buf[j] = Math.min(1.04, m.from[j] + (m.to[j] - m.from[j]) * m.x);
          dirty = true;
        }
        if (m.spin) { m.rot = (m.rot + dt * m.spin) % TAU; dirty = true; }
        if (dirty) m.el.style.clipPath = clip(m.buf, m.rot);
      });
      requestAnimationFrame(frame);
    })(last);
  }

  /* ---------- reveal, ripple, progress ---------- */
  root.classList.add('js');
  var items = document.querySelectorAll('.reveal');
  if (still || !('IntersectionObserver' in window)) items.forEach(function (e) { e.classList.add('in'); });
  else {
    var io = new IntersectionObserver(function (es) { es.forEach(function (e) { if (e.isIntersecting) { e.target.classList.add('in'); io.unobserve(e.target); } }); }, { threshold: 0, rootMargin: '0px 0px -6% 0px' });
    items.forEach(function (e, i) { e.style.setProperty('--i', i % 4); io.observe(e); });
  }
  document.addEventListener('pointerdown', function (ev) {
    var host = ev.target.closest && ev.target.closest('.btn, .nav a, .spec, .lang button, .chip, .ctrl button, .huebtn');
    if (!host || still) return;
    var r = host.getBoundingClientRect(), d = Math.max(r.width, r.height) * 2.2, s = document.createElement('span');
    s.className = 'ripple';
    s.style.cssText = 'width:' + d + 'px;height:' + d + 'px;left:' + (ev.clientX - r.left - d / 2) + 'px;top:' + (ev.clientY - r.top - d / 2) + 'px';
    host.appendChild(s); setTimeout(function () { s.remove(); }, 700);
  });
  var top = document.querySelector('.top');
  function onScroll() {
    var h = root.scrollHeight - innerHeight;
    root.style.setProperty('--p', (h > 0 ? Math.min(1, scrollY / h) : 0).toFixed(4));
    if (top) top.classList.toggle('scrolled', scrollY > 30);
  }
  addEventListener('scroll', onScroll, { passive: true }); onScroll();

  /* ---------- headings: words rise in while the variable font widens and thickens ---------- */
  if (!still) document.querySelectorAll('h1').forEach(function (h) {
    var k = 0;
    h.querySelectorAll('[data-l]').forEach(function (sp) {
      var words = sp.textContent.trim().split(/\s+/);
      sp.textContent = '';
      words.forEach(function (w, i) {
        var s = document.createElement('span'); s.className = 'w'; s.style.setProperty('--k', i); s.textContent = w;
        sp.appendChild(s); if (i < words.length - 1) sp.appendChild(document.createTextNode(' '));
      });
    });
  });

  /* ---------- nav: sliding indicator ---------- */
  var nav = document.querySelector('.nav');
  if (nav) {
    var ind = document.createElement('i'); ind.className = 'ind'; nav.prepend(ind);
    var cur = nav.querySelector('[aria-current="page"]');
    function put(a) { if (!a) return; ind.style.left = a.offsetLeft + 'px'; ind.style.width = a.offsetWidth + 'px'; ind.style.height = a.offsetHeight + 'px'; ind.style.top = a.offsetTop + 'px'; }
    nav.querySelectorAll('a').forEach(function (a) { a.addEventListener('pointerenter', function () { put(a); }); a.addEventListener('focus', function () { put(a); }); });
    nav.addEventListener('pointerleave', function () { put(cur); });
    addEventListener('resize', function () { put(cur); }); addEventListener('load', function () { put(cur); }); put(cur);
    if (document.fonts && document.fonts.ready) document.fonts.ready.then(function () { put(cur); });
  }

  /* ---------- seed colour ---------- */
  var hue = null; try { hue = localStorage.getItem('wynland-hue'); } catch (e) {}
  if (hue) root.style.setProperty('--h', hue);
  var hb = document.querySelector('.huebtn'), hs = document.querySelector('.hues');
  if (hb) hb.addEventListener('click', function () { var o = hs.classList.toggle('open'); hb.setAttribute('aria-expanded', String(o)); });
  document.querySelectorAll('[data-hue]').forEach(function (b) {
    b.addEventListener('click', function () {
      root.style.setProperty('--h', b.dataset.hue);
      try { localStorage.setItem('wynland-hue', b.dataset.hue); } catch (e) {}
      document.querySelectorAll('[data-hue]').forEach(function (x) { x.setAttribute('aria-pressed', String(x === b)); });
    });
  });

  /* ---------- multi-browse carousel ---------- */
  document.querySelectorAll('[data-carousel]').forEach(function (c) {
    var its = [].slice.call(c.querySelectorAll('.item')), a = 0, sx = null;
    function set(n) {
      a = Math.max(0, Math.min(its.length - 1, n));
      its.forEach(function (it, i) { var p = i - a; it.dataset.pos = p < 0 ? 'gone' : Math.min(p, 3); it.setAttribute('aria-current', p === 0 ? 'true' : 'false'); });
      var pv = c.querySelector('[data-prev]'), nx = c.querySelector('[data-next]');
      if (pv) pv.disabled = a === 0; if (nx) nx.disabled = a === its.length - 1;
      c.querySelectorAll('.dots i').forEach(function (d, i) { d.classList.toggle('on', i === a); });
    }
    var dots = c.querySelector('.dots');
    if (dots) its.forEach(function (_, i) { var d = document.createElement('i'); d.addEventListener('click', function () { set(i); }); dots.appendChild(d); });
    its.forEach(function (it, i) { it.addEventListener('click', function () { if (i !== a) set(i); }); });
    var pv = c.querySelector('[data-prev]'), nx = c.querySelector('[data-next]');
    if (pv) pv.addEventListener('click', function () { set(a - 1); });
    if (nx) nx.addEventListener('click', function () { set(a + 1); });
    c.addEventListener('pointerdown', function (e) { sx = e.clientX; });
    c.addEventListener('pointerup', function (e) { if (sx === null) return; var d = e.clientX - sx; sx = null; if (Math.abs(d) > 40) set(a + (d < 0 ? 1 : -1)); });
    c.addEventListener('keydown', function (e) { if (e.key === 'ArrowRight') set(a + 1); if (e.key === 'ArrowLeft') set(a - 1); });
    set(0);
  });
})();
