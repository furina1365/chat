'use strict';

let mathStyle = '';

function configureRaster(css) {
  mathStyle = css;
  const style = document.createElement('style');
  style.textContent = css;
  document.head.append(style);
}

function loadImage(source) {
  const image = new Image();
  image.src = source;
  return image.decode().then(() => image);
}

function rasterImage(image, width, height, budget) {
  if (width <= 0 || height <= 0 || budget.remaining === 0) return {};
  const fit = Math.min(1, 1800 / width, 700 / height);
  width = Math.max(1, Math.ceil(width * fit));
  height = Math.max(1, Math.ceil(height * fit));
  const scale = Math.min(2, Math.sqrt(budget.remaining / (width * height)));
  if (scale < 1) return {};
  const canvas = document.createElement('canvas');
  canvas.width = Math.floor(width * scale);
  canvas.height = Math.floor(height * scale);
  canvas.getContext('2d').drawImage(image, 0, 0, canvas.width, canvas.height);
  budget.remaining -= canvas.width * canvas.height;
  return { width, height, png: canvas.toDataURL('image/png').slice('data:image/png;base64,'.length) };
}

async function mathImage(markup, color, pixels, budget) {
  const box = document.createElement('div');
  box.innerHTML = markup;
  const node = box.querySelector('.katex');
  if (!node || budget.remaining === 0) return {};
  // Measure and rasterize with the same styles and WOFF2 fonts as the web UI.
  Object.assign(node.style, {
    display: 'inline-block', padding: '2px 1px', whiteSpace: 'nowrap',
    fontSize: `${pixels}px`, color,
  });
  document.body.append(node);
  try {
    await document.fonts.ready;
    const bounds = node.getBoundingClientRect();
    const width = Math.ceil(bounds.width);
    const height = Math.ceil(bounds.height);
    if (!width || !height) return {};
    const content = new XMLSerializer().serializeToString(node);
    const svg = `<svg xmlns="http://www.w3.org/2000/svg" width="${width}" height="${height}"><foreignObject width="100%" height="100%"><div xmlns="http://www.w3.org/1999/xhtml"><style>${mathStyle}</style>${content}</div></foreignObject></svg>`;
    const image = await loadImage('data:image/svg+xml,' + encodeURIComponent(svg));
    return rasterImage(image, width, height, budget);
  } finally {
    node.remove();
  }
}

const syntaxRoles = new Map([
  ['comment', 'comment'], ['quote', 'comment'],
  ['keyword', 'keyword'], ['selector-tag', 'keyword'],
  ['string', 'string'], ['regexp', 'string'],
  ['number', 'number'], ['literal', 'number'],
  ['title', 'symbol'], ['built_in', 'symbol'],
  ['attr', 'type'], ['type', 'type'],
]);

function syntaxRuns(markup) {
  const template = document.createElement('template');
  template.innerHTML = markup;
  const runs = [];
  function visit(node, role) {
    if (node.nodeType === Node.TEXT_NODE) {
      if (node.textContent) runs.push([node.textContent, role]);
      return;
    }
    for (const name of node.classList ?? []) {
      if (name.startsWith('hljs-') && syntaxRoles.has(name.slice(5))) role = syntaxRoles.get(name.slice(5));
    }
    for (const child of node.childNodes) visit(child, role);
  }
  visit(template.content, '');
  return runs;
}

let rasterResult;
let liveRasterCache;

function clearLiveRasterCache() {
  liveRasterCache = undefined;
}

async function renderMath(markup, request, budget, cache) {
  const cached = cache?.images.get(markup);
  if (cached && cached.pixels <= budget.remaining) {
    budget.remaining -= cached.pixels;
    return cached.image;
  }
  const before = budget.remaining;
  const image = await mathImage(markup, request.color, request.pixels, budget).catch(() => ({}));
  if (cache && image.png && !cached && image.png.length <= 2_000_000) {
    while (cache.bytes + image.png.length > 2_000_000 || cache.images.size >= 100) {
      const oldest = cache.images.keys().next().value;
      cache.bytes -= cache.images.get(oldest).image.png.length;
      cache.images.delete(oldest);
    }
    cache.images.set(markup, { image, pixels: before - budget.remaining });
    cache.bytes += image.png.length;
  }
  return image;
}

async function rasterReply(request) {
  const budget = { remaining: 4_000_000 };
  if (request.streamKey && liveRasterCache?.key !== request.streamKey) {
    liveRasterCache = { key: request.streamKey, images: new Map(), bytes: 0 };
  }
  const cache = request.streamKey ? liveRasterCache : undefined;
  try {
    const result = ChatMarkdown.renderForWidgets(request.source, request.prefix);
    const parts = [];
    const formulaCache = new Map();
    for (const { marker, kind, source, display, markup, svg, alt, language } of result.parts) {
      if (kind === 'math') {
        if (!formulaCache.has(markup)) {
          formulaCache.set(markup, await renderMath(markup, request, budget, cache));
        }
        parts.push({ marker, kind, source, display, ...formulaCache.get(markup) });
      } else if (svg) {
        const image = await loadImage(svg).then((item) => rasterImage(item, item.naturalWidth, item.naturalHeight, budget)).catch(() => ({}));
        parts.push({ marker, kind: image.png ? 'svg' : 'code', source, language, alt, ...image, runs: syntaxRuns(markup) });
      } else {
        const html = language === 'html' || language === 'htm' ? ChatMarkdown.htmlPreviewDocument(source) : undefined;
        parts.push({ marker, kind: html ? 'html' : 'code', source, language, html, runs: syntaxRuns(markup) });
      }
    }
    rasterResult = JSON.stringify({ html: result.html, parts });
  } catch (error) {
    rasterResult = JSON.stringify({ error: String(error) });
  }
  document.title = request.prefix;
}
