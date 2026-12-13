export function apiOrigin(location: Pick<Location, 'hostname' | 'protocol' | 'port' | 'origin'>, serverTag: string) {
  const host = location.hostname || 'localhost';
  const localAssetPreview = !serverTag && location.protocol === 'http:' && location.port === '8000' &&
    ['localhost', '127.0.0.1', '[::1]'].includes(host);
  return location.protocol !== 'file:' && !localAssetPreview
    ? location.origin : `http://${host.includes(':') ? `[${host.replace(/^\[|\]$/g, '')}]` : host}:53411`;
}

export function clipboardText(text: string | Promise<string>) {
  if (typeof text !== 'string' && navigator.clipboard?.write && typeof ClipboardItem !== 'undefined') {
    const data = text.then((value) => new Blob([value], { type: 'text/plain' }));
    const writing = navigator.clipboard.write([new ClipboardItem({ 'text/plain': data })]);
    return Promise.all([text, writing]).then(() => {});
  }
  if (typeof text === 'string') return writeClipboardText(text);
  return text.then(writeClipboardText);
}

async function writeClipboardText(text: string) {
  if (navigator.clipboard?.writeText) {
    await navigator.clipboard.writeText(text);
    return;
  }
  const field = document.createElement('textarea');
  field.value = text;
  field.readOnly = true;
  field.className = 'library-copy-field';
  const focused = document.activeElement;
  (document.querySelector('dialog[open]') ?? document.body).append(field);
  try {
    field.select();
    if (!document.execCommand('copy')) throw new Error('copy failed');
  } finally {
    field.remove();
    if (focused instanceof HTMLElement) focused.focus({ preventScroll: true });
  }
}

export function downloadBlob(blob: Blob, filename: string) {
  const objectUrl = URL.createObjectURL(blob);
  const link = document.createElement('a');
  link.href = objectUrl;
  link.download = filename;
  link.click();
  window.setTimeout(() => URL.revokeObjectURL(objectUrl), 1000);
}
