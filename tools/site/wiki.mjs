// Builds docs/wiki/*.html from wiki/ru/*.md and wiki/en/*.md. No dependencies.
// Run from anywhere:  node tools/site/wiki.mjs
// The app bar, menu and footer are taken from docs/hardware.html, the list of pages and their order from 1-home.md.
// Stops on a link to a page or heading that does not exist, and when the two languages have different headings.
import { readFileSync, writeFileSync, readdirSync, mkdirSync, rmSync } from 'node:fs';

const ROOT = new URL('../../', import.meta.url), OUT = new URL('docs/wiki/', ROOT), LANGS = ['ru', 'en'];
const ICONS = { install: 'usb', hardware: 'memory', 'first-steps': 'flag', software: 'apps', troubleshooting: 'build', faq: 'help', build: 'terminal',
  architecture: 'layers', kernel: 'developer_board', desktop: 'desktop_windows', testing: 'bug_report' };
const esc = (s) => s.replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;').replace(/"/g, '&quot;');
const plain = (s) => s.replace(/\[([^\]]*)\]\([^)]*\)/g, '$1').replace(/[*`]/g, '');
const slug = (s) => plain(s).toLowerCase().replace(/[^\p{L}\p{N}\s_-]/gu, '').trim().replace(/\s/g, '-'); // as GitHub does it
const file = (md) => md.replace(/^\d+-/, '').replace(/\.md$/, '').replace(/^home$/, 'index');
const t = (ru, en) => `<span data-l="ru">${ru}</span><span data-l="en">${en}</span>`;
const fail = (m) => { console.error('wiki: ' + m); process.exit(1); };

function inline(s, cx) {
  const code = [];
  s = esc(s.replace(/`([^`]+)`/g, (_, c) => `\0${code.push(c) - 1}\0`));
  s = s.replace(/\*\*(.+?)\*\*/g, '<strong>$1</strong>').replace(/\[([^\]]+)\]\(([^)]+)\)/g, (_, text, to) => {
    if (/^https?:/.test(to)) return `<a href="${to}">${text}</a>`;
    const [md, hash] = to.split('#');
    cx.links.push({ md: md || cx.md, hash });
    return `<a href="${md ? file(md) + '.html' : ''}${hash ? '#' + cx.anchor(md || cx.md, hash) : ''}">${text}</a>`;
  });
  return s.replace(/\0(\d+)\0/g, (_, i) => `<code>${esc(code[i])}</code>`);
}

const MARK = /^(?:([-*])|(\d+)\.)\s+/, cells = (l) => l.trim().replace(/^\||\|$/g, '').split('|').map((c) => c.trim());
function blocks(lines, cx) {
  let out = '', i = 0, m;
  const head = (tag, text, cls = '') => `<${tag} id="${cx.id(text)}"${cls}>${inline(text, cx)}</${tag}>\n`;
  while (i < lines.length) {
    const l = lines[i];
    if (!l.trim()) { i++; continue; }
    if ((m = /^```(\w*)/.exec(l))) {
      const from = ++i; while (i < lines.length && !/^```/.test(lines[i])) i++;
      out += `<div class="code"><pre><code>${esc(lines.slice(from, i++).join('\n'))}</code></pre>` +
        (m[1] ? '<button type="button" class="icon-btn copy rip" data-copy aria-label="Copy"><span class="ms" aria-hidden="true">content_copy</span></button>' : '') + '</div>\n';
    } else if ((m = /^(#{2,4})\s+(.+)/.exec(l))) { out += head('h' + m[1].length, m[2]); i++; }
    else if (/^\|/.test(l)) {
      const from = i; while (i < lines.length && /^\|/.test(lines[i])) i++;
      const [h, , ...rows] = lines.slice(from, i).map(cells), row = (r, tag) => `<tr>${r.map((c) => `<${tag}>${inline(c, cx)}</${tag}>`).join('')}</tr>`;
      out += `<div class="tbl" tabindex="0"><table><thead>${row(h, 'th')}</thead><tbody>${rows.map((r) => row(r, 'td')).join('')}</tbody></table></div>\n`;
    } else if (/^>/.test(l)) {
      const from = i; while (i < lines.length && /^>/.test(lines[i])) i++;
      out += `<div class="note"><span class="ms" aria-hidden="true">info</span><div>${blocks(lines.slice(from, i).map((x) => x.replace(/^> ?/, '')), cx)}</div></div>\n`;
    } else if ((m = MARK.exec(l))) {
      const tag = m[2] ? 'ol' : 'ul', items = [];
      while (i < lines.length && (m = MARK.exec(lines[i])) && !!m[2] === (tag === 'ol')) {
        const w = m[0].length, it = [lines[i++].slice(w)];
        while (i < lines.length && (/^\s{2,}\S/.test(lines[i]) || (!lines[i].trim() && /^\s{2,}\S/.test(lines[i + 1] || '')))) it.push(lines[i++].slice(w));
        while (i < lines.length && !lines[i].trim() && MARK.test(lines[i + 1] || '')) i++;
        items.push(it.length === 1 ? inline(it[0], cx) : blocks(it, cx));
      }
      out += `<${tag}>${items.map((x) => `<li>${x}</li>`).join('')}</${tag}>\n`;
    } else {
      const from = i; while (i < lines.length && lines[i].trim() && (i === from || !/^(#{2,4}\s|```|\||>)/.test(lines[i]) && !MARK.test(lines[i]))) i++;
      const p = lines.slice(from, i);
      if ((m = /^\*\*(.+\?)\*\*$/.exec(p[0]))) { out += head('h2', m[1], ' class="q"'); p.shift(); } // a question of the FAQ
      if (p.length) out += `<p>${inline(p.join(' '), cx)}</p>\n`;
    }
  }
  return out;
}

/* ---------- read both languages ---------- */
const src = Object.fromEntries(LANGS.map((l) => [l, {}]));
for (const l of LANGS) for (const f of readdirSync(new URL(`wiki/${l}/`, ROOT))) if (f.endsWith('.md')) src[l][f] = readFileSync(new URL(`wiki/${l}/${f}`, ROOT), 'utf8').replace(/\r/g, '').split('\n');
const names = Object.keys(src.ru);
if (names.sort().join() !== Object.keys(src.en).sort().join()) fail('wiki/ru and wiki/en hold different files');

// headings: an English one that is spelled like a Russian one on the same page gets "-en", ids have to be unique
const pages = {};
function parse(l, md) {
  const seen = new Set(), cx = { md, ids: {}, order: [], links: [], anchor: (to, hash) => pages[to]?.[l]?.ids[hash] || hash,
    id(text) { const s = slug(text); if (seen.has(s)) fail(`${l}/${md}: two headings "${text}"`); seen.add(s);
      const id = l === 'en' && Object.hasOwn(pages[md].ru.ids, s) ? s + '-en' : s; cx.ids[s] = id; cx.order.push(id); return id; } };
  const h1 = src[l][md].findIndex((x) => x.startsWith('# ')); if (h1 < 0) fail(`${l}/${md}: no title`);
  cx.title = src[l][md][h1].slice(2).trim(); cx.body = src[l][md].slice(h1 + 1); cx.html = blocks(cx.body, cx);
  cx.toc = cx.body.filter((x) => x.startsWith('## ')).map((x) => x.slice(3));
  return cx;
}
for (let pass = 0; pass < 2; pass++) for (const md of names) { const old = pages[md]; pages[md] = { ...old }; for (const l of LANGS) pages[md][l] = parse(l, md); }
for (const md of names) {
  if (pages[md].ru.order.length !== pages[md].en.order.length) fail(`${md}: the languages have different headings`);
  for (const l of LANGS) for (const k of pages[md][l].links) {
    if (!pages[k.md]) fail(`${l}/${md}: no page ${k.md}`);
    if (k.hash && !pages[k.md][l].ids[k.hash]) fail(`${l}/${md}: no heading #${k.hash} in ${k.md}`);
  }
}

/* ---------- page list: the lists of 1-home.md that link to pages ---------- */
const HOME = '1-home.md';
function groups(l) {
  const g = []; let last = false;
  for (const x of src[l][HOME]) { const m = /^- \[(.+)\]\((\d+-[\w-]+\.md)\)$/.exec(x); if (m) { if (!last) g.push([]); g.at(-1).push({ md: m[2], name: m[1] }); } last = !!m; }
  return g;
}
const gr = { ru: groups('ru'), en: groups('en') };
const list = gr.ru.map((g, i) => g.map((p, j) => { const e = gr.en[i]?.[j]; if (e?.md !== p.md) fail('1-home.md: the languages list different pages'); return { ...p, label: t(esc(p.name), esc(e.name)), icon: ICONS[file(p.md)] || 'article' }; }));
const flat = list.flat();
for (const md of names) if (md !== HOME && !flat.some((p) => p.md === md)) fail(`${md} is not listed in 1-home.md`);

const href = (p) => file(p.md) + '.html', ms = (n) => `<span class="ms" aria-hidden="true">${n}</span>`;
const both = (f) => LANGS.map((l) => `<div data-l="${l}" lang="${l}">\n${f(l)}</div>`).join('\n');
function side(md) {
  const toc = (l) => pages[md][l].toc.map((h) => `<a data-l="${l}" href="#${pages[md][l].ids[slug(h)]}">${inline(h, { links: [] })}</a>`).join('');
  return `<a class="wk-i rip" href="index.html">${ms('menu_book')}${t('Вики', 'Wiki')}</a>` + list.map((g, i) => (i ? `<span class="label-l">${t('Для разработчиков', 'For developers')}</span>` : '') +
    g.map((p) => `<a class="wk-i rip" href="${href(p)}"${p.md === md ? ' aria-current="page"' : ''}>${ms(p.icon)}${p.label}</a>` + (p.md === md && pages[md].ru.toc.length ? `<div class="wk-toc">${toc('ru')}${toc('en')}</div>` : '')).join('')).join('');
}
function home() {
  const p = pages[HOME], cut = (l) => p[l].html.indexOf('<h2');
  const row = (x) => `<a class="wk-row rip" href="${href(x)}">${ms(x.icon)}<span>${x.label}</span>${ms('arrow_forward')}</a>`;
  const links = (l) => p[l].html.slice(p[l].html.lastIndexOf('<h2'));
  return `<main class="wrap">
  <section class="pagehero">
    <div>
      <h1 class="display-m split">${t('Вики', 'Wiki')}</h1>
      <div class="lede rise">${both((l) => p[l].html.slice(0, cut(l)))}</div>
    </div>
    <span class="mark" aria-hidden="true"><span data-shape="cookie7 clover4 cookie9 sunny" data-dwell="3800" data-spring="slow"></span>${ms('menu_book')}</span>
    <span class="deco c" data-shape="cookie12" aria-hidden="true"></span>
  </section>
  <section class="sec">
    <h2 class="reveal">${t('Пользователям', 'For users')}</h2>
    <div class="wk-rows reveal">${list[0].map(row).join('\n')}</div>
  </section>
  <section class="sec">
    <h2 class="reveal">${t('Разработчикам', 'For developers')}</h2>
    <div class="wk-rows reveal">${list.slice(1).flat().map(row).join('\n')}</div>
  </section>
  <section class="sec article">${both(links)}</section>
</main>`;
}
function page(md) {
  const i = flat.findIndex((p) => p.md === md), step = (p, cls, icon, label) => (p ? `<a class="wk-step rip ${cls}" href="${href(p)}">${ms(icon)}<span><small>${label}</small>${p.label}</span></a>` : '<span></span>');
  return `<main class="wrap wk">
  <nav class="wk-side" aria-label="Wiki">${side(md)}</nav>
  <details class="wk-drop"><summary class="rip">${ms('menu_book')}${t('Страницы вики', 'Wiki pages')}${ms('expand_more')}</summary><nav aria-label="Wiki">${side(md)}</nav></details>
  <article class="article">
<h1 class="display-m">${t(esc(pages[md].ru.title), esc(pages[md].en.title))}</h1>
${both((l) => pages[md][l].html)}
  <div class="wk-steps">${step(flat[i - 1], 'prev', 'arrow_back', t('Назад', 'Previous'))}${step(flat[i + 1], 'next', 'arrow_forward', t('Дальше', 'Next'))}</div>
  </article>
</main>`;
}

/* ---------- write ---------- */
const shell = readFileSync(new URL('docs/hardware.html', ROOT), 'utf8').replace(' aria-current="page"', '').replace('href="wiki/index.html"', '$& aria-current="page"')
  .replace(/\b(href|src)="(?!https?:|#)/g, '$1="../');
const a = shell.indexOf('<main'), b = shell.indexOf('</main>') + 7;
if (a < 0 || !shell.includes('aria-current="page"')) fail('docs/hardware.html does not look as expected');
rmSync(OUT, { recursive: true, force: true }); mkdirSync(OUT, { recursive: true });
for (const md of names) {
  const p = pages[md], title = md === HOME ? 'WynlandOS · Вики / Wiki' : `${p.ru.title} / ${p.en.title} · WynlandOS`;
  writeFileSync(new URL(file(md) + '.html', OUT), shell.slice(0, a).replace(/<title>.*?<\/title>/, () => `<title>${esc(title)}</title>`) + (md === HOME ? home() : page(md)) + shell.slice(b));
}
console.log(`wiki: ${names.length} pages`);
