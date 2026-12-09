/* WynlandOS site, Material 3 Expressive.
   - Material-style shapes (rounded stars and polygons) sampled as radial functions and morphed with a damped spring.
   - Spring physics for shape change; CSS linear() springs for press and hover.
   - Sliding nav indicator, multi-browse carousel, seed-colour picker, word-by-word variable-font headings. */
(function () {
  var root = document.documentElement;
  var still = matchMedia('(prefers-reduced-motion: reduce)').matches;
  var N = 120, TAU = Math.PI * 2;

  /* ---------- shapes ---------- */
  function radial(verts) {
    var r = new Float32Array(N);
    for (var j = 0; j < N; j++) {
      var th = (j / N) * TAU, dx = Math.cos(th), dy = Math.sin(th), best = 0;
      for (var i = 0; i < verts.length; i++) {
        var a = verts[i], b = verts[(i + 1) % verts.length];
        var ex = b[0] - a[0], ey = b[1] - a[1], den = dx * ey - dy * ex;
        if (Math.abs(den) < 1e-9) continue;
        var s = (a[0] * ey - a[1] * ex) / den, u = (a[0] * dy - a[1] * dx) / den;
        if (s > 0 && u >= -1e-9 && u <= 1 + 1e-9 && s > best) best = s;
      }
      r[j] = best || 1;
    }
    return r;
  }
  function smooth(r, w, passes) {
    for (var p = 0; p < passes; p++) {
      var o = new Float32Array(N);
      for (var j = 0; j < N; j++) { var s = 0; for (var k = -w; k <= w; k++) s += r[(j + k + N) % N]; o[j] = s / (2 * w + 1); }
      r = o;
    }
    return r;
  }
  function norm(r) { var m = 0; for (var j = 0; j < N; j++) m = Math.max(m, r[j]); for (j = 0; j < N; j++) r[j] /= m; return r; }
  function star(n, inner, round, rot) {
    var v = [];
    for (var i = 0; i < n * 2; i++) { var a = (rot || 0) + i * Math.PI / n, d = i % 2 ? inner : 1; v.push([d * Math.cos(a), d * Math.sin(a)]); }
    return norm(smooth(radial(v), Math.max(1, Math.round(round * N / n / 2)), 3));
  }
  function poly(n, round, rot) {
    var v = [];
    for (var i = 0; i < n; i++) { var a = (rot || 0) + i * TAU / n; v.push([Math.cos(a), Math.sin(a)]); }
    return norm(smooth(radial(v), Math.max(1, Math.round(round * N / n / 2)), 3));
  }
  var SHAPES = {
    circle: (function () { var r = new Float32Array(N); r.fill(1); return r; })(),
    cookie9: star(9, .8, .9), cookie12: star(12, .86, .9), sunny: star(8, .72, .35), burst: star(12, .66, .2),
    softburst: star(10, .7, .55), clover: star(4, .46, .9), flower: star(5, .6, .8),
    pentagon: poly(5, .7, -Math.PI / 2), gem: poly(6, .5, 0), diamond: poly(4, .45, 0), square: poly(4, .6, Math.PI / 4), triangle: poly(3, .8, -Math.PI / 2), arch: star(2, .6, .7)
  };
  function clip(r) {
    var p = [];
    for (var j = 0; j < N; j++) { var th = (j / N) * TAU, v = Math.max(.12, r[j]); p.push((50 + 50 * v * Math.cos(th)).toFixed(1) + '% ' + (50 + 50 * v * Math.sin(th)).toFixed(1) + '%'); }
    return 'polygon(' + p.join(',') + ')';
  }
  document.querySelectorAll('[data-shape]').forEach(function (el) { el.style.clipPath = clip(SHAPES[el.dataset.shape] || SHAPES.circle); });

  /* ---------- spring-driven morphing ---------- */
  var morphs = [];
  document.querySelectorAll('[data-morph]').forEach(function (el) {
    var names = el.dataset.morph.split(' ');
    var m = { el: el, list: names.map(function (n) { return SHAPES[n] || SHAPES.circle; }), i: 0, from: null, to: null, x: 1, v: 0, t: 0, dwell: +(el.dataset.dwell || 2800), on: true, buf: new Float32Array(N) };
    m.from = m.to = m.list[0]; m.buf.set(m.list[0]);
    el.style.clipPath = clip(m.list[0]);
    morphs.push(m);
  });
  if (morphs.length && !still) {
    if ('IntersectionObserver' in window) {
      var vis = new IntersectionObserver(function (es) { es.forEach(function (e) { morphs.forEach(function (m) { if (m.el === e.target) m.on = e.isIntersecting; }); }); });
      morphs.forEach(function (m) { vis.observe(m.el); });
    }
    var last = performance.now(), K = 150, C = 11; /* underdamped: overshoots like the Expressive spatial spring */
    (function frame(now) {
      var dt = Math.min(.034, (now - last) / 1000); last = now;
      morphs.forEach(function (m, idx) {
        if (!m.on) return;
        m.t += dt * 1000;
        if (m.t > m.dwell + idx * 37 % 400) {
          m.t = 0; m.from = m.buf.slice(); m.i = (m.i + 1) % m.list.length; m.to = m.list[m.i]; m.x = 0; m.v = 0;
          if (m.el.dataset.first !== 'done') m.el.dataset.first = 'done';
        }
        if (m.x === 1 && m.v === 0) return;
        for (var s = 0; s < 3; s++) { var a = -K * (m.x - 1) - C * m.v; m.v += a * dt / 3; m.x += m.v * dt / 3; }
        if (Math.abs(m.x - 1) < .0008 && Math.abs(m.v) < .002) { m.x = 1; m.v = 0; }
        for (var j = 0; j < N; j++) m.buf[j] = m.from[j] + (m.to[j] - m.from[j]) * m.x;
        m.el.style.clipPath = clip(m.buf);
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
