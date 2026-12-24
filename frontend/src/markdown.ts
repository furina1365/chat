import MarkdownIt, { type Token } from 'markdown-it';
import { tex } from '@mdit/plugin-tex';
import katex from 'katex';
import DOMPurify from 'dompurify';
import highlight from 'highlight.js/lib/common';
import taskLists from 'markdown-it-task-lists';

type WidgetPart =
  | { marker: string; kind: 'math'; source: string; display: boolean; markup: string }
  | { marker: string; kind: 'code'; source: string; language: string; markup: string };

type WidgetRender = { prefix: string; parts: WidgetPart[] };
type RenderEnv = { widgets?: WidgetRender };

const htmlPreviewPolicy = "default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; img-src data: blob:; font-src data:; media-src data: blob:; base-uri 'none'; form-action 'none'";

function highlightCode(code: string, language: string) {
  if (!language || !highlight.getLanguage(language)) return '';
  return highlight.highlight(code, { language, ignoreIllegals: true }).value;
}

const markdown = new MarkdownIt({
  html: false,
  linkify: true,
  breaks: true,
  highlight: highlightCode,
}).use(taskLists).use(tex, {
  delimiters: 'all',
  mathFence: true,
  render(source, displayMode, env) {
    const markup = katex.renderToString(source, {
      displayMode,
      throwOnError: false,
      trust: false,
      strict: 'ignore',
      maxSize: 20,
      maxExpand: 1000,
      // 每个公式独立，模型定义的宏不会污染其他公式或其他会话。
      macros: {},
    });
    const widgets = (env as RenderEnv | undefined)?.widgets;
    if (!widgets) return markup;
    const marker = widgets.prefix + widgets.parts.length + 'END';
    widgets.parts.push({ marker, kind: 'math', source, display: displayMode, markup });
    return displayMode ? `<p>${marker}</p>\n` : marker;
  },
});

// markdown-it 的 map 包含起止围栏，content 只有代码行。由解析结果判断，兼容列表和引用内的围栏。
function openFence(token: Token) {
  if (!token.map) return false;
  let lines = !token.content || token.content.endsWith('\n') ? 0 : 1;
  for (let i = token.content.indexOf('\n'); i !== -1; i = token.content.indexOf('\n', i + 1)) ++lines;
  return token.map[1] - token.map[0] === lines + 1;
}

for (const rule of ['fence', 'code_block'] as const) {
  const render = markdown.renderer.rules[rule]!;
  markdown.renderer.rules[rule] = (tokens, index, options, env, self) => {
    const token = tokens[index]!;
    const widgets = (env as RenderEnv | undefined)?.widgets;
    if (rule === 'fence' && env?.streaming && token.content.length >= 4096 && openFence(token)) {
      return render(tokens, index, { ...options, highlight: null }, env, self);
    }
    if (!widgets || (rule === 'fence' && token.info.trim() === 'math')) {
      return render(tokens, index, options, env, self);
    }
    const language = markdown.utils.unescapeAll(token.info).trim().split(/\s+/)[0]!.toLowerCase();
    const marker = widgets.prefix + widgets.parts.length + 'END';
    const source = token.content;
    widgets.parts.push({ marker, kind: 'code', source, language, markup: highlightCode(source, language) });
    return `<p>${marker}</p>\n`;
  };
}

// 图片只接受普通网页地址或相对路径，不接受 data/file 等来源。
const validateLink = markdown.validateLink.bind(markdown);
markdown.validateLink = (url) => {
  const scheme = url.match(/^([a-z][a-z\d+.-]*):/i)?.[1]?.toLowerCase();
  return validateLink(url) && (!scheme || ['http', 'https', 'mailto'].includes(scheme));
};

function svgImage(source: string): HTMLImageElement | undefined {
  const parsed = new DOMParser().parseFromString(source, 'image/svg+xml');
  if (parsed.querySelector('parsererror') || parsed.documentElement.localName !== 'svg') return;
  const clean = DOMPurify.sanitize(source, {
    USE_PROFILES: { svg: true, svgFilters: true },
    FORBID_TAGS: ['foreignObject'],
  });
  const svg = new DOMParser().parseFromString(clean, 'image/svg+xml').documentElement;
  if (svg.localName !== 'svg') return;
  svg.setAttribute('xmlns', 'http://www.w3.org/2000/svg');
  const image = document.createElement('img');
  image.className = 'svg-preview';
  image.alt = parsed.querySelector('title')?.textContent || 'SVG 图形';
  // 使用图片上下文，SVG 内的样式和元素 ID 不会影响聊天页面。
  image.src = `data:image/svg+xml;charset=utf-8,${encodeURIComponent(new XMLSerializer().serializeToString(svg))}`;
  return image;
}

function svgPreview(language: string, source: string) {
  const isSvg = language === 'svg' || (['xml', ''].includes(language) && /^\s*(?:<\?xml[^?]*\?>\s*)?<svg[\s>]/i.test(source));
  return isSvg ? svgImage(source) : undefined;
}

export function htmlPreviewDocument(source: string) {
  return `<!doctype html><meta charset="utf-8"><meta http-equiv="Content-Security-Policy" content="${htmlPreviewPolicy}"><meta name="viewport" content="width=device-width, initial-scale=1">${source}`;
}

export function renderForWidgets(source: string, prefix: string) {
  const widgets: WidgetRender = { prefix, parts: [] };
  const html = DOMPurify.sanitize(markdown.render(source, { widgets }), {
    USE_PROFILES: { html: true },
    FORBID_TAGS: ['style', 'img'],
  });
  return {
    html,
    parts: widgets.parts.map((part) => {
      if (part.kind === 'math') return part;
      const image = svgPreview(part.language, part.source);
      return { ...part, svg: image?.src, alt: image?.alt };
    }),
  };
}

function createCodeCopy(source: string, label = '复制代码') {
  const copy = document.createElement('button');
  copy.type = 'button';
  copy.className = 'code-copy';
  copy.textContent = '复制';
  copy.setAttribute('aria-label', label);
  let resetTimer: number | undefined;
  copy.addEventListener('click', async () => {
    try {
      if (navigator.clipboard?.writeText) await navigator.clipboard.writeText(source);
      else {
        const field = document.createElement('textarea');
        field.value = source;
        field.style.position = 'fixed';
        field.style.opacity = '0';
        document.body.append(field);
        field.select();
        const ok = document.execCommand('copy');
        field.remove();
        if (!ok) throw new Error('copy failed');
      }
      copy.textContent = '已复制';
      clearTimeout(resetTimer);
      resetTimer = window.setTimeout(() => { copy.textContent = '复制'; }, 1600);
    } catch {
      copy.textContent = '复制失败';
      clearTimeout(resetTimer);
      resetTimer = window.setTimeout(() => { copy.textContent = '复制'; }, 1600);
    }
  });
  return copy;
}

function enhanceCodeBlocks(fragment: DocumentFragment) {
  for (const code of fragment.querySelectorAll<HTMLElement>('pre > code')) {
    const language = [...code.classList].find((name) => name.startsWith('language-'))?.slice(9).toLowerCase() || '';
    const source = code.textContent || '';
    const pre = code.parentElement!;
    const image = svgPreview(language, source);
    if (image) {
      const figure = document.createElement('figure');
      figure.className = 'svg-artifact';
      const details = document.createElement('details');
      const summary = document.createElement('summary');
      summary.textContent = '查看 SVG 源码';
      const toolbar = document.createElement('div');
      toolbar.className = 'artifact-toolbar';
      toolbar.append(createCodeCopy(source, '复制 SVG 源码'));
      pre.replaceWith(figure);
      details.append(summary, toolbar, pre);
      figure.append(image, details);
    } else if (['html', 'htm'].includes(language)) {
      const panel = document.createElement('section');
      panel.className = 'html-artifact';
      const toolbar = document.createElement('div');
      toolbar.className = 'artifact-toolbar';
      const label = document.createElement('span');
      label.textContent = 'HTML';
      const toggle = document.createElement('button');
      toggle.type = 'button';
      toggle.textContent = '预览';
      toggle.setAttribute('aria-expanded', 'false');
      let frame: HTMLIFrameElement | undefined;
      toggle.addEventListener('click', () => {
        if (!frame) {
          frame = document.createElement('iframe');
          frame.className = 'html-preview';
          frame.title = 'HTML 预览';
          frame.setAttribute('sandbox', 'allow-scripts');
          frame.referrerPolicy = 'no-referrer';
          // 独立来源运行内联脚本，禁止访问聊天数据和加载外部资源。
          frame.srcdoc = htmlPreviewDocument(source);
          panel.append(frame);
        }
        const previewing = !pre.hidden;
        pre.hidden = previewing;
        frame.hidden = !previewing;
        toggle.textContent = previewing ? '查看源码' : '预览';
        toggle.setAttribute('aria-expanded', String(previewing));
      });
      const actions = document.createElement('div');
      actions.className = 'artifact-actions';
      actions.append(toggle, createCodeCopy(source, '复制 HTML 源码'));
      toolbar.append(label, actions);
      pre.replaceWith(panel);
      panel.append(toolbar, pre);
    } else {
      const wrapper = document.createElement('div');
      wrapper.className = 'code-block';
      const header = document.createElement('div');
      header.className = 'code-header';
      const lang = document.createElement('span');
      lang.className = 'code-lang';
      lang.textContent = language || 'text';
      header.append(lang, createCodeCopy(source));
      pre.replaceWith(wrapper);
      wrapper.append(header, pre);
    }
  }
}

function renderFragment(html: string) {
  const fragment = DOMPurify.sanitize(html, {
    RETURN_DOM_FRAGMENT: true,
    USE_PROFILES: { html: true, mathMl: true, svg: true },
    FORBID_TAGS: ['style'],
  });
  for (const link of fragment.querySelectorAll('a')) {
    link.target = '_blank';
    link.rel = 'noopener noreferrer';
  }
  for (const image of fragment.querySelectorAll('img')) {
    image.loading = 'lazy';
    image.decoding = 'async';
    image.referrerPolicy = 'no-referrer';
  }
  // 表格在窄屏上局部滚动，保留 table 本身的语义。
  for (const table of fragment.querySelectorAll('table')) {
    const scroll = document.createElement('div');
    scroll.className = 'table-scroll';
    scroll.tabIndex = 0;
    scroll.setAttribute('role', 'region');
    scroll.setAttribute('aria-label', '表格，可横向滚动');
    table.replaceWith(scroll);
    scroll.append(table);
  }
  enhanceCodeBlocks(fragment);
  return fragment;
}

type StreamBatch = { until: number; key: string; end: ChildNode | null };
const streamBatches = new WeakMap<HTMLElement, StreamBatch[]>();

// 只缓存正在增长的顶层表格。按渲染后的 HTML 比较，后出现的引用定义也会使旧行失效。
const streamTables = new WeakMap<HTMLElement, { prefix: string; body: HTMLTableSectionElement }>();

export function renderInto(parent: HTMLElement, source: string, streaming = false) {
  if (!streaming) {
    streamBatches.delete(parent);
    streamTables.delete(parent);
    parent.replaceChildren(renderFragment(markdown.render(source)));
    return;
  }

  // 后续的引用定义等可能改变前面的解析结果。保留完整解析，按解析结果复用未变化的 DOM 前缀。
  const env = { streaming: true };
  const tokens = markdown.parse(source, env);
  const batches = streamBatches.get(parent) ?? [];
  let start = 0;
  let keep = 0;
  for (const batch of batches) {
    if (batch.until > tokens.length || JSON.stringify(tokens.slice(start, batch.until)) !== batch.key) break;
    start = batch.until;
    ++keep;
  }
  if (keep < batches.length) streamTables.delete(parent);
  batches.length = keep;
  const end = batches.at(-1)?.end ?? null;

  // 最后一个顶层块通常还在增长。之前的块合并清洗和插入，避免长续写逐段调用 DOMPurify。
  let tail = tokens.length;
  while (tail > start) {
    const token = tokens[--tail]!;
    if (token.level !== 0 || token.nesting === -1) continue;
    if (token.type === 'fence' && !openFence(token)) tail = tokens.length;
    break;
  }
  const html = tail < tokens.length ? markdown.renderer.render(tokens.slice(tail), markdown.options, env) : '';
  const lastRow = tokens[tail]?.type === 'table_open' && tokens.at(-2)?.type === 'tbody_close'
    ? html.lastIndexOf('<tr>') : -1;
  const previous = streamTables.get(parent);
  if (tail === start && previous && lastRow >= previous.prefix.length && html.startsWith(previous.prefix)) {
    // 旧末行可能还在生成。保留表头、完整行和横向滚动位置，新行仍经过同一套清洗。
    const changed = renderFragment('<table><tbody>' + html.slice(previous.prefix.length)).querySelector('tbody');
    const row = previous.body.lastElementChild;
    if (row && changed) {
      row.nextSibling?.remove(); // 行尾换行
      row.remove();
      while (changed.firstChild) previous.body.append(changed.firstChild);
      previous.prefix = html.slice(0, lastRow);
      return;
    }
  }
  streamTables.delete(parent);
  while (parent.lastChild && parent.lastChild !== end) parent.lastChild.remove();
  if (tail > start) {
    const stable = tokens.slice(start, tail);
    const key = JSON.stringify(stable);
    parent.append(renderFragment(markdown.renderer.render(stable, markdown.options, env)));
    batches.push({ until: tail, key, end: parent.lastChild });
  }
  if (html) {
    const fragment = renderFragment(html);
    const body = lastRow >= 0 && fragment.querySelector('tbody');
    if (body) streamTables.set(parent, { prefix: html.slice(0, lastRow), body });
    parent.append(fragment);
  }
  streamBatches.set(parent, batches);
}
