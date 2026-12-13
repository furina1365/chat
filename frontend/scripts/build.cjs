// 生成的浏览器脚本与 vendor 资源随项目提交。
const crypto = require('node:crypto');
const fs = require('node:fs');
const path = require('node:path');
const esbuild = require('esbuild');

const VERSIONED_ASSETS = [
  ['/favicon.svg', 'favicon.svg'],
  ['/vendor/katex.css', 'vendor/katex.css'],
  ['/src/styles.css', 'src/styles.css'],
  ['/src/library-tools.css', 'src/library-tools.css'],
  ['/src/admin.css', 'src/admin.css'],
  ['/vendor/markdown.js', 'vendor/markdown.js'],
  ['/src/app.js', 'src/app.js'],
  ['/src/admin.js', 'src/admin.js'],
];

function assetVersion(filename) {
  return crypto.createHash('sha256').update(fs.readFileSync(filename)).digest('hex').slice(0, 10);
}

// Preserve the cascade and the single, versioned stylesheet served by the backend.
function buildStyles(root) {
  const sections = [
    'base', 'controls', 'sidebar', 'workspace', 'messages', 'markdown', 'actions',
    'composer', 'models', 'coast', 'landing', 'auth', 'account', 'responsive', 'library',
  ];
  const styles = sections.map(name => fs.readFileSync(path.join(root, 'src/styles', `${name}.css`), 'utf8'));
  const source = styles.join('\n').replace(/url\("(\/assets\/[\w-]+\.webp)"\)/g, (_, url) =>
    `url("${url}?v=${assetVersion(path.join(root, url))}")`);
  // Qt WebEngine 6.4 uses Chromium 102, which still needs prefixed CSS masks.
  const { code } = esbuild.transformSync(source, { loader: 'css', minify: true, target: ['es2020', 'chrome102'] });
  fs.writeFileSync(path.join(root, 'src/styles.css'), code);
}

function stampHtmlAssetVersions(root) {
  const hashes = new Map(
    VERSIONED_ASSETS.map(([urlPath, relPath]) => [urlPath, assetVersion(path.join(root, relPath))])
  );

  for (const htmlFile of ['index.html', 'admin.html']) {
    const htmlPath = path.join(root, htmlFile);
    let html = fs.readFileSync(htmlPath, 'utf8');
    for (const [urlPath, hash] of hashes) {
      const escaped = urlPath.replace(/[.*+?^${}()|[\]\\]/g, '\\$&');
      const pattern = new RegExp(`((?:href|src)=")${escaped}(?:\\?v=[0-9a-f]+)?(")`, 'g');
      html = html.replace(pattern, `$1${urlPath}?v=${hash}$2`);
    }
    fs.writeFileSync(htmlPath, html);
  }
}

async function build() {
  const root = path.resolve(__dirname, '..');
  const vendor = path.join(root, 'vendor');
  const katexDist = path.join(root, 'node_modules/katex/dist');
  fs.mkdirSync(path.join(vendor, 'fonts'), { recursive: true });
  await esbuild.build({
    absWorkingDir: root,
    entryPoints: ['src/markdown.ts'],
    outfile: 'vendor/markdown.js',
    bundle: true,
    format: 'iife',
    globalName: 'ChatMarkdown',
    target: ['es2020'],
    supported: { 'template-literal': false },
    minify: true,
    legalComments: 'inline',
  });
  await esbuild.build({
    absWorkingDir: root,
    entryPoints: ['src/library-tools.ts'],
    outfile: 'vendor/library-tools.js',
    bundle: true,
    format: 'esm',
    target: ['es2020'],
    supported: { 'template-literal': false },
    minify: true,
    legalComments: 'inline',
  });
  await esbuild.build({
    absWorkingDir: root,
    entryPoints: ['src/app.ts'],
    outfile: 'src/app.js',
    bundle: true,
    minify: true,
    format: 'iife',
    target: ['es2020'],
    banner: { js: '// Generated from TypeScript by npm run build; edit src/*.ts.' },
  });
  await esbuild.build({
    absWorkingDir: root,
    entryPoints: ['src/admin.ts'],
    outfile: 'src/admin.js',
    bundle: true,
    format: 'iife',
    target: ['es2020'],
    banner: { js: '// Generated from TypeScript by npm run build; edit src/*.ts.' },
  });
  fs.rmSync(path.join(vendor, 'markdown.js.LEGAL.txt'), { force: true });
  // 现代浏览器使用 WOFF2；不复制重复的 WOFF/TTF 字体。
  const css = fs.readFileSync(path.join(katexDist, 'katex.min.css'), 'utf8')
    .replace(/,url\([^)]*\.(?:woff|ttf)\) format\("[^"]*"\)/g, '');
  fs.writeFileSync(path.join(vendor, 'katex.css'), css);
  for (const filename of fs.readdirSync(path.join(katexDist, 'fonts'))) {
    if (filename.endsWith('.woff2')) fs.copyFileSync(path.join(katexDist, 'fonts', filename), path.join(vendor, 'fonts', filename));
  }
  // 保存运行时依赖的版本与许可证，便于复核本地资源的来源。
  const lock = JSON.parse(fs.readFileSync(path.join(root, 'package-lock.json'), 'utf8'));
  const notices = [];
  for (const [name, info] of Object.entries(lock.packages)) {
    if (!name || info.dev) continue;
    const folder = path.join(root, name);
    const license = fs.readdirSync(folder).find((file) => /^licen[sc]e(?:[.-].*)?$/i.test(file));
    const licenseText = license ? fs.readFileSync(path.join(folder, license), 'utf8') : `License: ${info.license}`;
    notices.push(`${name} ${info.version}\n${info.resolved}\n${licenseText.replace(/[ \t\r]+(?=\n|$)/g, '')}\n`);
  }
  fs.writeFileSync(path.join(vendor, 'THIRD-PARTY-NOTICES.txt'), notices.join('\n--------------------\n\n'));
  buildStyles(root);
  stampHtmlAssetVersions(root);
}

build().catch((error) => { console.error(error); process.exitCode = 1; });
