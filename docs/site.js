/* WynlandOS site: Material 3 Expressive behaviour. Shape morphing, spring reveals, ripples, wavy scroll progress. */
(function () {
  var root = document.documentElement;
  var still = matchMedia('(prefers-reduced-motion: reduce)').matches;

  /* shapes: polygons with the same number of points, so the browser can morph between them */
  function poly(k, a, b, rot) {
    var n = 96, pts = [], max = 1 + a + Math.abs(b || 0);
    for (var i = 0; i < n; i++) {
      var t = (i / n) * Math.PI * 2;
      var r = (1 + a * Math.cos(k * t + (rot || 0)) + (b || 0) * Math.cos(2 * k * t)) / max;
      pts.push((50 + 50 * r * Math.cos(t)).toFixed(2) + '% ' + (50 + 50 * r * Math.sin(t)).toFixed(2) + '%');
    }
    return 'polygon(' + pts.join(',') + ')';
  }
  var SHAPES = {
    cookie9: poly(9, .06), cookie12: poly(12, .045), sunny: poly(8, .12), clover: poly(4, .22),
    flower: poly(5, .16), burst: poly(12, .1, .03), gem: poly(6, .08), pill: poly(2, .22), circle: poly(1, 0)
  };
  document.querySelectorAll('[data-shape]').forEach(function (el) { el.style.clipPath = SHAPES[el.dataset.shape] || SHAPES.circle; });
  document.querySelectorAll('[data-morph]').forEach(function (el) {
    var names = el.dataset.morph.split(' ');
    el.style.clipPath = SHAPES[names[0]];
    if (still || !el.animate) return;
    var frames = names.concat(names[0]).map(function (n) { return { clipPath: SHAPES[n], easing: 'cubic-bezier(.34,1.56,.64,1)' }; });
    el.animate(frames, { duration: names.length * 3600, iterations: Infinity });
  });

  /* spring reveal when a block scrolls into view */
  root.classList.add('js');
  var items = document.querySelectorAll('.reveal');
  if (still || !('IntersectionObserver' in window)) {
    items.forEach(function (e) { e.classList.add('in'); });
  } else {
    var io = new IntersectionObserver(function (es) {
      es.forEach(function (e) { if (e.isIntersecting) { e.target.classList.add('in'); io.unobserve(e.target); } });
    }, { threshold: 0, rootMargin: "0px 0px -6% 0px" });
    items.forEach(function (e, i) { e.style.setProperty('--i', i % 4); io.observe(e); });
  }

  /* ripple state layer */
  document.addEventListener('pointerdown', function (ev) {
    var host = ev.target.closest && ev.target.closest('.btn, .nav a, .spec, .lang button, .chip');
    if (!host || still) return;
    var r = host.getBoundingClientRect(), d = Math.max(r.width, r.height) * 2.2;
    var s = document.createElement('span');
    s.className = 'ripple';
    s.style.cssText = 'width:' + d + 'px;height:' + d + 'px;left:' + (ev.clientX - r.left - d / 2) + 'px;top:' + (ev.clientY - r.top - d / 2) + 'px';
    host.appendChild(s);
    setTimeout(function () { s.remove(); }, 700);
  });

  /* wavy scroll progress */
  var bar = document.querySelector('.progress i');
  function prog() {
    var h = root.scrollHeight - innerHeight;
    root.style.setProperty('--p', (h > 0 ? Math.min(1, scrollY / h) : 0).toFixed(4));
    root.style.setProperty('--sy', scrollY + 'px');
  }
  if (bar) { addEventListener('scroll', prog, { passive: true }); prog(); }
})();
