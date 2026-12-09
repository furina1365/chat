import { $ } from './dom';

type ItemKind = 'file' | 'text';
type ShareAccess = 'public' | 'owner';
interface LibraryItem {
  id: string;
  kind: ItemKind;
  name: string;
  size: number;
  expires_at?: number | null;
  access_override?: ShareAccess | null;
}
interface LibraryList {
  items: LibraryItem[];
  next_before: string | null;
  used_bytes: number;
  quota_bytes: number;
  max_file_bytes: number;
  max_text_bytes: number;
  server_now?: number;
  default_access?: ShareAccess;
  retention_seconds?: number;
}
interface LibraryShare {
  token: string;
  expires_at: number;
  server_now?: number;
  share_base_url?: string | null;
  lan_origins?: string[];
  access: ShareAccess;
}
interface ReceiverItem {
  item: Pick<LibraryItem, 'kind' | 'name' | 'size'>;
  expires_at: number;
  server_now?: number;
}
interface LibrarySession {
  id: string;
  controller: AbortController;
}
interface Upload {
  kind: ItemKind;
  name: string;
  body: Blob;
  requestId: string;
}
type TransferPhase = 'uploading' | 'saving' | 'idle';
interface Transfer extends Upload {
  row: HTMLLIElement;
  progress: HTMLProgressElement;
  status: HTMLElement;
  cancel: HTMLButtonElement;
  retry: HTMLButtonElement;
  remove: HTMLButtonElement;
  phase: TransferPhase;
  request?: XMLHttpRequest;
}

const dateFormat = new Intl.DateTimeFormat('zh-CN', { dateStyle: 'medium', timeStyle: 'short' });
const sizeFormat = new Intl.NumberFormat('zh-CN', { maximumFractionDigits: 1 });
const sharedPrefix = '#library-share=';
const toolsPath = '/vendor/library-tools.js';
type LibraryTools = typeof import('./library-tools');

class LibraryError extends Error {
  constructor(readonly status: number, readonly code?: string, message?: string) {
    super(message || '操作失败，请稍后重试。');
  }
}

function requestError(status: number, body: unknown) {
  const data = body as { code?: string; error?: string } | null;
  return new LibraryError(status, data?.code, data?.error);
}

function failure(error: unknown) {
  return error instanceof LibraryError ? error.message : '无法完成操作，请重试。';
}

function formatSize(bytes: number) {
  if (bytes < 1024) return `${bytes} B`;
  if (bytes < 1024 ** 2) return `${sizeFormat.format(bytes / 1024)} KiB`;
  if (bytes < 1024 ** 3) return `${sizeFormat.format(bytes / 1024 ** 2)} MiB`;
  return `${sizeFormat.format(bytes / 1024 ** 3)} GiB`;
}

function itemDetails(item: Pick<LibraryItem, 'kind' | 'size'>) {
  return `${item.kind === 'file' ? '文件' : '文本'} · ${formatSize(item.size)}`;
}

function serverClock(serverNow?: number) {
  const start = performance.now();
  const anchor = typeof serverNow === 'number' && Number.isFinite(serverNow) ? serverNow : Date.now();
  return () => anchor + (performance.now() - start);
}

function formatCountdown(ms: number) {
  const seconds = Math.max(0, Math.ceil(ms / 1000));
  const days = Math.floor(seconds / 86400);
  const hours = Math.floor(seconds / 3600) % 24;
  const pad = (unit: number) => String(unit).padStart(2, '0');
  const time = `${pad(Math.floor(seconds / 60) % 60)}:${pad(seconds % 60)}`;
  return `${days ? `${days} 天 ` : ''}${days || hours ? `${pad(hours)}:` : ''}${time}`;
}

function formatRemaining(ms: number) {
  return ms <= 0 ? '已到期' : `剩余 ${formatCountdown(ms)}`;
}

function retentionDescription(seconds: number) {
  if (!seconds) return '新条目长期保留';
  const units = [[86400, '天'], [3600, '小时'], [60, '分钟'], [1, '秒']] as const;
  const parts = units.map(([divisor, label]) => {
    const count = Math.floor(seconds / divisor);
    seconds %= divisor;
    return count ? `${count} ${label}` : '';
  }).filter(Boolean);
  return `新条目在 ${parts.join(' ')}后自动清理`;
}

function accessLabel(access: ShareAccess) {
  return access === 'public' ? '知道链接的人' : '仅自己';
}

function countdown(update: () => boolean) {
  let timer: number | undefined;
  const tick = () => { if (update()) timer = window.setTimeout(tick, 1000); };
  tick();
  return () => window.clearTimeout(timer);
}

function remainingTime(expiresAt: number, serverNow?: number) {
  const now = serverClock(serverNow);
  const remaining = () => expiresAt - now();
  // Older previews lack a server clock. A skewed local clock should not lock a fresh link.
  if (serverNow === undefined && remaining() <= 0) return undefined;
  return remaining;
}

function httpOrigin(value?: string | null) {
  if (!value) return undefined;
  try {
    const url = new URL(value);
    if ((url.protocol === 'http:' || url.protocol === 'https:') &&
        !url.username && !url.password && url.href === `${url.origin}/`) return url;
  } catch {
    return undefined;
  }
}

function localShareOrigin(url: URL) {
  const host = url.hostname.replace(/\.$/, '');
  return host === 'localhost' || host.endsWith('.localhost') || /^127(?:\.\d{1,3}){3}$/.test(host) ||
    host === '0.0.0.0' || host === '[::]' || host === '[::1]' || /^\[::ffff:(?:0:0|7f[\da-f]{2}:[\da-f]{1,4})\]$/.test(host);
}

function shareOrigins(share: LibraryShare, apiBase: string) {
  const configured = httpOrigin(share.share_base_url);
  if (configured) return [configured];
  const current = httpOrigin(location.origin) ?? httpOrigin(apiBase);
  if (current && !localShareOrigin(current)) return [current];
  const lan = new Map<string, URL>();
  for (const value of share.lan_origins ?? []) {
    const origin = httpOrigin(value);
    if (origin && !localShareOrigin(origin)) lan.set(origin.origin, origin);
  }
  if (lan.size) return [...lan.values()];
  if (!current) return [];
  if (current.hostname === '0.0.0.0') current.hostname = '127.0.0.1';
  if (current.hostname === '[::]') current.hostname = '[::1]';
  return [current];
}

async function requireSuccess(response: Response) {
  if (!response.ok) throw requestError(response.status, await response.json().catch(() => null));
  return response;
}

async function readText(response: Response) {
  return new TextDecoder('utf-8', { ignoreBOM: true }).decode(await response.arrayBuffer());
}

function clipboardText(text: string | Promise<string>) {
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

function downloadBlob(blob: Blob, filename: string) {
  const objectUrl = URL.createObjectURL(blob);
  const link = document.createElement('a');
  link.href = objectUrl;
  link.download = filename;
  link.click();
  window.setTimeout(() => URL.revokeObjectURL(objectUrl), 1000);
}

function libraryButton(label: string, className: string, run: () => void) {
  const button = document.createElement('button');
  button.type = 'button';
  button.className = className;
  button.textContent = label;
  button.addEventListener('click', run);
  return button;
}

function libraryIcon(name: ItemKind | 'clock') {
  const icon = document.createElementNS('http://www.w3.org/2000/svg', 'svg');
  const use = document.createElementNS(icon.namespaceURI, 'use');
  use.setAttribute('href', `#icon-${name}`);
  icon.append(use);
  icon.setAttribute('aria-hidden', 'true');
  return icon;
}

function itemIcon(kind: ItemKind) {
  const tile = document.createElement('span');
  tile.className = 'library-file-icon';
  tile.append(libraryIcon(kind));
  return tile;
}

export function bindLibrary(apiBase: string, onSessionFailure: (code?: string) => void) {
  const page = $('#library-page');
  const title = $('#library-title');
  const navigation = $('#open-library');
  const search = $<HTMLInputElement>('#library-search');
  const list = $('#library-item-list');
  const listMessage = $('#library-list-message');
  const status = $('#library-status');
  const quota = $('#library-quota');
  const retention = $('#library-retention');
  const permissions = $<HTMLButtonElement>('#library-permissions');
  const retryList = $('#library-retry-list');
  const more = $<HTMLButtonElement>('#library-more');
  const files = $<HTMLInputElement>('#library-files');
  const transfersPanel = $('#library-transfers');
  const transfersList = $('#library-transfer-list');
  const dropzone = $('#library-dropzone');
  const textDialog = $<HTMLDialogElement>('#library-text-dialog');
  const textForm = $<HTMLFormElement>('#library-text-form');
  const previewDialog = $<HTMLDialogElement>('#library-preview-dialog');
  const previewTitle = $('#library-preview-title');
  const previewStatus = $('#library-preview-status');
  const previewContent = $('#library-preview-content');
  const permissionDialog = $<HTMLDialogElement>('#library-permission-dialog');
  const permissionForm = $<HTMLFormElement>('#library-permission-form');
  const permissionAccess = $<HTMLSelectElement>('#library-permission-access');
  const permissionSave = $<HTMLButtonElement>('#library-permission-save');
  const permissionStatus = $('#library-permission-status');
  const shareDialog = $<HTMLDialogElement>('#library-share-dialog');
  const shareSave = $<HTMLButtonElement>('#library-share-save');
  const shareContent = $('#library-share-content');
  const shareOriginsField = $('#library-share-origins');
  const shareOriginSelect = $<HTMLSelectElement>('#library-share-origin');
  const shareLink = $<HTMLInputElement>('#library-share-link');
  const shareCode = $<HTMLImageElement>('#library-share-code');
  const shareLocal = $('#library-share-local');
  const shareQrStatus = $('#library-share-qr-status');
  const shareStatus = $('#library-share-status');
  const shareExpiration = $('#library-share-expiration');
  const copyShareLink = $<HTMLButtonElement>('#library-copy-link');
  const deleteDialog = $<HTMLDialogElement>('#library-delete-dialog');
  const deleteForm = $<HTMLFormElement>('#library-delete-form');
  const fileLimit = $('#library-file-limit');
  const textLimit = $('#library-text-limit');
  let session: LibrarySession | undefined;
  let limits: Pick<LibraryList, 'max_file_bytes' | 'max_text_bytes'> | undefined;
  let listRequest: AbortController | undefined;
  let previewRequest: AbortController | undefined;
  let searchTimer: number | undefined;
  let next: string | null = null;
  let listLength = 0;
  let dragDepth = 0;
  let shareRequest: { owner: LibrarySession; item: LibraryItem } | undefined;
  let permissionTarget: { owner: LibrarySession; item?: LibraryItem } | undefined;
  let defaultAccess: ShareAccess | undefined;
  let usedBytes = 0;
  let quotaBytes = 0;
  let shareVersion = 0;
  let shareTime: (() => number) | undefined;
  let stopShareCountdown: (() => void) | undefined;
  let copyingShare = false;
  let listNow = serverClock();
  let stopListCountdown: (() => void) | undefined;
  const itemExpirations = new Map<LibraryItem, { row: HTMLLIElement; label: HTMLElement; expiresAt: number }>();
  let deleting: LibraryItem | undefined;
  let deleteRequest: object | undefined;
  let pdfOpening: object | undefined;
  let tools: LibraryTools | undefined;
  const transfers = new Set<Transfer>();

  function requireCurrent(owner: LibrarySession) {
    owner.controller.signal.throwIfAborted();
  }

  function reportError(owner: LibrarySession, error: unknown, target = status) {
    if (owner !== session) return;
    if (error instanceof LibraryError && ['session_changed', 'unauthenticated'].includes(error.code ?? '')) {
      onSessionFailure(error.code);
    } else {
      target.textContent = failure(error);
    }
  }

  async function ownerRequest(owner: LibrarySession, path: string, body?: object, signal = owner.controller.signal) {
    requireCurrent(owner);
    const headers: Record<string, string> = { 'X-Chat-Session': owner.id };
    if (body) {
      headers['Content-Type'] = 'application/json';
      headers['X-Chat-Request'] = '1';
    }
    const response = await fetch(`${apiBase}${path}`, {
      credentials: 'include', signal, headers,
      method: body ? 'POST' : 'GET', body: body ? JSON.stringify(body) : undefined,
    });
    requireCurrent(owner);
    return requireSuccess(response);
  }

  async function readOwnerItem(item: LibraryItem, button: HTMLButtonElement, hasExpired: () => boolean) {
    const owner = session;
    if (!owner || page.hidden || hasExpired()) return;
    button.disabled = true;
    status.textContent = '';
    const content = ownerRequest(owner, `/api/library/content?id=${item.id}`);
    try {
      if (item.kind === 'text') {
        await clipboardText(content.then(readText).then((text) => {
          requireCurrent(owner);
          return text;
        }));
        if (owner === session) status.textContent = '已复制文本。';
      } else {
        const blob = await (await content).blob();
        requireCurrent(owner);
        downloadBlob(blob, item.name);
      }
    } catch (error) {
      reportError(owner, error);
    } finally {
      button.disabled = hasExpired();
    }
  }

  function clearPreview() {
    previewRequest?.abort();
    previewRequest = undefined;
    previewTitle.textContent = '';
    previewStatus.textContent = '';
    previewContent.textContent = '';
    previewContent.hidden = true;
  }

  async function previewText(item: LibraryItem) {
    const owner = session;
    if (!owner || page.hidden || previewDialog.open) return;
    clearPreview();
    const controller = new AbortController();
    previewRequest = controller;
    previewTitle.textContent = item.name;
    previewStatus.textContent = '正在加载…';
    previewDialog.showModal();
    try {
      const response = await ownerRequest(owner, `/api/library/content?id=${item.id}`, undefined, controller.signal);
      const text = await readText(response);
      if (previewRequest !== controller || !previewDialog.open) return;
      previewContent.textContent = text;
      previewContent.hidden = false;
      previewContent.scrollTop = 0;
      previewStatus.textContent = '';
    } catch (error) {
      if (previewRequest === controller && previewDialog.open) reportError(owner, error, previewStatus);
    }
  }

  function displayItem(item: LibraryItem) {
    const row = document.createElement('li');
    const description = document.createElement('div');
    description.className = 'library-item-description';
    const expiresAt = item.expires_at;
    const hasExpired = () => typeof expiresAt === 'number' && expiresAt <= listNow();
    const name = item.kind === 'text'
      ? libraryButton(item.name, 'library-item-preview', () => { if (!hasExpired()) void previewText(item); })
      : document.createElement('strong');
    if (name instanceof HTMLButtonElement) name.setAttribute('aria-haspopup', 'dialog');
    else name.textContent = item.name;
    name.title = item.name;
    const metadata = document.createElement('span');
    metadata.className = 'library-muted';
    metadata.textContent = itemDetails(item);
    description.append(name, metadata);
    const info = document.createElement('div');
    info.className = 'library-item-info';
    info.append(itemIcon(item.kind), description);
    const actions = document.createElement('div');
    actions.className = 'library-item-actions';
    const lifetime = document.createElement('div');
    lifetime.className = 'library-item-lifetime';
    const timeLabel = document.createElement('span');
    timeLabel.className = 'library-time-label';
    timeLabel.textContent = '剩余时间';
    timeLabel.setAttribute('aria-hidden', 'true');
    const time = document.createElement('span');
    lifetime.append(timeLabel, time);
    const read = libraryButton(item.kind === 'file' ? '下载' : '复制文本', 'text-button', () => void readOwnerItem(item, read, hasExpired));
    const share = libraryButton('分享', 'text-button', () => { if (!hasExpired()) void shareItem(item); });
    if (typeof expiresAt === 'number' && Number.isFinite(expiresAt)) {
      lifetime.classList.add('is-timed');
      lifetime.setAttribute('role', 'timer');
      lifetime.setAttribute('aria-label', '剩余时间');
      lifetime.title = `${dateFormat.format(expiresAt)} 到期`;
      lifetime.insertBefore(libraryIcon('clock'), time);
      itemExpirations.set(item, { expiresAt, row, label: time });
    } else {
      time.textContent = '长期保留';
    }
    actions.append(read, share, libraryButton('权限', 'text-button', () => showPermissions(item)),
      libraryButton('删除', 'text-button danger-text', () => showDelete(item)));
    row.append(info, lifetime, actions);
    return row;
  }

  function updateQuota() {
    quota.textContent = `已用 ${formatSize(usedBytes)} / ${formatSize(quotaBytes)}`;
  }

  function updateListCountdown() {
    const now = listNow();
    let removed = false;
    for (const [item, { expiresAt, row, label }] of itemExpirations) {
      const remaining = expiresAt - now;
      if (remaining <= 0) {
        removed = true;
        usedBytes = Math.max(0, usedBytes - item.size);
        itemExpirations.delete(item);
        const focused = row.contains(document.activeElement);
        row.remove();
        if (focused && !document.querySelector('dialog[open]')) search.focus({ preventScroll: true });
        continue;
      }
      const text = formatCountdown(remaining);
      if (label.textContent !== text) label.textContent = text;
      row.querySelector('.library-item-lifetime')?.classList.toggle('is-expiring', remaining <= 60000);
    }
    if (removed) {
      updateQuota();
      listLength = list.childElementCount;
      if (!listLength) listMessage.textContent = search.value.trim() ? '没有匹配的项目。' : '还没有保存项目。';
    }
    return itemExpirations.size > 0;
  }

  async function loadItems(append = false) {
    const owner = session;
    if (!owner || page.hidden || (append && !next)) return;
    window.clearTimeout(searchTimer);
    listRequest?.abort();
    const controller = new AbortController();
    listRequest = controller;
    const params = new URLSearchParams();
    const query = search.value.trim();
    if (query) params.set('q', query);
    if (append && next) params.set('before', next);
    list.setAttribute('aria-busy', 'true');
    retryList.hidden = true;
    more.disabled = true;
    listMessage.textContent = listLength ? '' : '正在加载…';
    try {
      const response = await ownerRequest(owner, `/api/library/items${params.size ? `?${params}` : ''}`, undefined, controller.signal);
      const data: LibraryList = await response.json();
      if (listRequest !== controller || owner !== session) return;
      stopListCountdown?.();
      if (!append) itemExpirations.clear();
      if (!append || data.server_now !== undefined) listNow = serverClock(data.server_now);
      const rows = data.items.map(displayItem);
      if (append) list.append(...rows);
      else list.replaceChildren(...rows);
      usedBytes = data.used_bytes;
      quotaBytes = data.quota_bytes;
      updateQuota();
      quota.hidden = false;
      stopListCountdown = countdown(updateListCountdown);
      listLength = list.childElementCount;
      listMessage.textContent = listLength ? '' : query ? '没有匹配的项目。' : '还没有保存项目。';
      next = data.next_before;
      more.hidden = !next;
      limits = { max_file_bytes: data.max_file_bytes, max_text_bytes: data.max_text_bytes };
      defaultAccess = data.default_access;
      permissions.disabled = !defaultAccess;
      if (data.retention_seconds !== undefined) {
        retention.textContent = retentionDescription(data.retention_seconds);
        retention.hidden = false;
      }
      fileLimit.textContent = `单个文件上限 ${formatSize(data.max_file_bytes)}`;
      fileLimit.hidden = false;
      textLimit.textContent = `单条文本上限 ${formatSize(data.max_text_bytes)}`;
      textLimit.hidden = false;
    } catch (error) {
      if (listRequest !== controller || owner !== session) return;
      reportError(owner, error, listMessage);
      if (owner === session) {
        retryList.hidden = append;
        if (append) more.hidden = false;
      }
    } finally {
      if (listRequest === controller) {
        listRequest = undefined;
        list.removeAttribute('aria-busy');
        more.disabled = false;
      }
    }
  }

  function removeTransfer(transfer: Transfer) {
    const hadFocus = transfer.row.contains(document.activeElement);
    transfer.row.remove();
    transfers.delete(transfer);
    transfersPanel.hidden = transfers.size === 0;
    if (hadFocus && !page.hidden) $('#library-choose-files').focus({ preventScroll: true });
  }

  function updateTransfer(transfer: Transfer, phase: TransferPhase, message: string) {
    const focused = document.activeElement;
    const active = phase !== 'idle';
    transfer.phase = phase;
    transfer.progress.hidden = !active;
    transfer.cancel.hidden = phase !== 'uploading';
    transfer.retry.hidden = active;
    transfer.remove.hidden = active;
    transfer.status.textContent = message;
    if (!page.hidden && focused instanceof HTMLElement && focused.hidden && transfer.row.contains(focused)) {
      const target = phase === 'saving' ? transfer.status : active ? transfer.cancel : transfer.retry;
      target.focus({ preventScroll: true });
    }
  }

  function transferRequest(owner: LibrarySession, upload: Upload, request: XMLHttpRequest, progress?: (ratio: number) => void) {
    requireCurrent(owner);
    const { signal } = owner.controller;
    const abort = () => request.abort();
    return new Promise<void>((resolve, reject) => {
      const params = new URLSearchParams({ kind: upload.kind });
      if (upload.kind === 'file') params.set('name', upload.name);
      params.set('request_id', upload.requestId);
      request.open('POST', `${apiBase}/api/library/items?${params}`);
      request.withCredentials = true;
      request.responseType = 'json';
      request.setRequestHeader('Content-Type', 'application/octet-stream');
      request.setRequestHeader('X-Chat-Request', '1');
      request.setRequestHeader('X-Chat-Session', owner.id);
      if (progress) {
        request.upload.addEventListener('progress', (event) => {
          if (event.lengthComputable) progress(event.total ? event.loaded / event.total : 1);
        });
        request.upload.addEventListener('load', () => progress(1));
      }
      request.addEventListener('load', () => {
        if (request.status === 201) resolve();
        else reject(requestError(request.status, request.response));
      });
      request.addEventListener('error', () => reject(new LibraryError(0, undefined, '连接已断开，保存结果尚未确认，可以重试。')));
      request.addEventListener('abort', () => reject(new DOMException('Upload cancelled', 'AbortError')));
      signal.addEventListener('abort', abort, { once: true });
      request.send(upload.body);
    }).finally(() => signal.removeEventListener('abort', abort));
  }

  async function saveUpload(owner: LibrarySession, upload: Upload, request: XMLHttpRequest, progress?: (ratio: number) => void) {
    try {
      await transferRequest(owner, upload, request, progress);
      requireCurrent(owner);
      status.textContent = `已保存 ${upload.name}`;
      void loadItems();
    } catch (error) {
      if (owner === session) {
        const cancelled = error instanceof DOMException && error.name === 'AbortError';
        if (error instanceof LibraryError && ['session_changed', 'unauthenticated'].includes(error.code ?? '')) {
          onSessionFailure(error.code);
        } else if (cancelled || (error instanceof LibraryError && (error.status === 0 || error.status >= 500))) {
          void loadItems();
        }
      }
      throw error;
    }
  }

  async function startTransfer(owner: LibrarySession, transfer: Transfer) {
    requireCurrent(owner);
    const request = new XMLHttpRequest();
    transfer.request = request;
    transfer.progress.removeAttribute('value');
    updateTransfer(transfer, 'uploading', '正在上传…');
    try {
      await saveUpload(owner, transfer, request, (ratio) => {
        if (owner !== session || transfer.phase !== 'uploading') return;
        transfer.progress.value = ratio;
        if (ratio >= 1) updateTransfer(transfer, 'saving', '正在保存…');
        else transfer.status.textContent = `${Math.floor(100 * ratio)}%`;
      });
      removeTransfer(transfer);
    } catch (error) {
      if (owner === session) {
        const cancelled = error instanceof DOMException && error.name === 'AbortError';
        updateTransfer(transfer, 'idle', cancelled ? '已取消上传，可以重试。' : failure(error));
      }
      throw error;
    } finally {
      transfer.request = undefined;
    }
  }

  function prepareUpload(owner: LibrarySession, kind: ItemKind, name: string, body: Blob): Upload {
    requireCurrent(owner);
    if (kind === 'file' && (!name.trim() || new TextEncoder().encode(name).byteLength > 255 || /[/\\\u0000-\u001f\u007f]/.test(name))) {
      throw new LibraryError(0, undefined, '名称不能为空，不得超过 255 字节或包含斜杠和控制字符。');
    }
    const limit = kind === 'file' ? limits?.max_file_bytes : limits?.max_text_bytes;
    if (limit !== undefined && body.size > limit) {
      throw new LibraryError(0, undefined, `${name} 超过 ${formatSize(limit)} 上限。`);
    }
    const requestId = Array.from(crypto.getRandomValues(new Uint8Array(16)), (byte) => byte.toString(16).padStart(2, '0')).join('');
    return { kind, name, body, requestId };
  }

  function queueTransfer(owner: LibrarySession, kind: ItemKind, name: string, body: Blob) {
    const upload = prepareUpload(owner, kind, name, body);
    const row = document.createElement('li');
    const label = document.createElement('strong');
    label.textContent = name;
    const progress = document.createElement('progress');
    progress.max = 1;
    progress.setAttribute('aria-label', `${name} 上传进度`);
    const state = document.createElement('span');
    state.className = 'library-muted';
    state.setAttribute('role', 'status');
    state.tabIndex = -1;
    const cancel = libraryButton('取消', 'text-button', () => {
      if (transfer.phase === 'uploading') transfer.request?.abort();
    });
    cancel.setAttribute('aria-label', `取消 ${name}`);
    const retry = libraryButton('重试', 'text-button', () => void startTransfer(owner, transfer).catch(() => {}));
    retry.setAttribute('aria-label', `重试 ${name}`);
    const remove = libraryButton('移除', 'text-button', () => removeTransfer(transfer));
    remove.setAttribute('aria-label', `移除 ${name}`);
    const actions = document.createElement('div');
    actions.className = 'library-item-actions';
    actions.append(cancel, retry, remove);
    const main = document.createElement('div');
    main.className = 'library-item-description';
    main.append(label, progress, state);
    row.append(itemIcon(kind), main, actions);
    const transfer: Transfer = { ...upload, row, progress, status: state, cancel, retry, remove, phase: 'idle' };
    transfers.add(transfer);
    transfersList.append(row);
    transfersPanel.hidden = false;
    return startTransfer(owner, transfer);
  }

  function queueFiles(selected: FileList | File[]) {
    const owner = session;
    if (!owner || page.hidden) return;
    status.textContent = '';
    for (const file of selected) {
      try {
        void queueTransfer(owner, 'file', file.name, file).catch(() => {});
      } catch (error) {
        reportError(owner, error);
      }
    }
  }

  async function shareItem(item: LibraryItem) {
    const owner = session;
    if (!owner || page.hidden || shareDialog.open) return;
    clearShare();
    const action = { owner, item };
    shareRequest = action;
    $('#library-share-name').textContent = item.name;
    const effective = item.access_override ?? defaultAccess;
    $('#library-share-access-hint').textContent = effective ? `访问范围：${accessLabel(effective)}` : '';
    shareStatus.textContent = '正在读取分享链接…';
    shareDialog.showModal();
    try {
      const response = await ownerRequest(owner, `/api/library/share?${new URLSearchParams({ id: item.id })}`);
      const { share }: { share: LibraryShare | null } = await response.json();
      if (shareRequest !== action || !shareDialog.open) return;
      shareStatus.textContent = '';
      if (share) useSavedShare(share);
      shareSave.disabled = false;
    } catch (error) {
      if (shareRequest === action && shareDialog.open) reportError(owner, error, shareStatus);
    }
  }

  async function createShareLink() {
    const action = shareRequest;
    if (!action || shareSave.disabled) return;
    const { owner, item } = action;
    shareSave.disabled = true;
    shareStatus.textContent = '正在生成分享链接…';
    try {
      const response = await ownerRequest(owner, '/api/library/share', { id: item.id });
      const share: LibraryShare = await response.json();
      if (shareRequest !== action || !shareDialog.open) return;
      useSavedShare(share);
    } catch (error) {
      if (shareRequest === action && shareDialog.open) reportError(owner, error, shareStatus);
    } finally {
      if (shareRequest === action && shareDialog.open) shareSave.disabled = false;
    }
  }

  function useSavedShare(shared: LibraryShare) {
    clearShareLink();
    $('#library-share-access-hint').textContent = `访问范围：${accessLabel(shared.access)}`;
    const origins = shareOrigins(shared, apiBase);
    const initial = origins[0];
    if (!initial) {
      shareStatus.textContent = '无法确定分享地址。请从可访问的 Library 网站重新分享。';
      return;
    }
    shareOriginSelect.replaceChildren(...origins.map((origin) => new Option(origin.origin, origin.origin)));
    shareOriginsField.hidden = origins.length < 2;
    shareOriginSelect.onchange = () => {
      const selected = origins.find((origin) => origin.origin === shareOriginSelect.value);
      if (selected) void setShareLink(selected, shared.token);
    };
    shareExpiration.title = `${dateFormat.format(shared.expires_at)} 到期`;
    shareTime = remainingTime(shared.expires_at, shared.server_now);
    shareExpiration.textContent = shareExpiration.title;
    shareOriginSelect.disabled = false;
    shareLink.disabled = false;
    copyShareLink.disabled = copyingShare;
    shareContent.hidden = false;
    shareSave.hidden = true;
    if (shareTime) {
      stopShareCountdown = countdown(() => {
        if (!shareDialog.open || !shareTime) return false;
        const remaining = shareTime();
        shareExpiration.textContent = formatRemaining(remaining);
        if (remaining > 0) return true;
        expireShare();
        return false;
      });
    }
    void setShareLink(initial, shared.token);
  }

  function expireShare() {
    ++shareVersion;
    stopShareCountdown?.();
    shareExpiration.textContent = '已到期';
    shareOriginSelect.disabled = true;
    shareLink.disabled = true;
    copyShareLink.disabled = true;
    shareCode.hidden = true;
    shareCode.removeAttribute('src');
    shareQrStatus.textContent = '';
    shareStatus.textContent = '分享链接已到期。';
    shareSave.textContent = '重新生成链接';
    shareSave.hidden = false;
  }

  async function setShareLink(origin: URL, token: string) {
    if (shareTime && shareTime() <= 0) {
      expireShare();
      return;
    }
    const version = ++shareVersion;
    const url = new URL(`/${sharedPrefix}${token}`, origin).href;
    shareLink.value = url;
    shareStatus.textContent = '';
    shareQrStatus.textContent = '';
    shareCode.hidden = true;
    shareCode.removeAttribute('src');
    shareLocal.hidden = !localShareOrigin(origin);
    if (!shareLocal.hidden) return;
    try {
      tools ??= await import(toolsPath) as LibraryTools;
      const code = await tools.makeLibraryQrCode(url);
      if (shareVersion !== version || !shareDialog.open) return;
      if (shareTime && shareTime() <= 0) {
        expireShare();
        return;
      }
      shareCode.src = code;
      shareCode.hidden = false;
    } catch {
      if (shareVersion === version && shareDialog.open) shareQrStatus.textContent = '无法生成二维码，可以直接复制链接。';
    }
  }

  function clearShareLink() {
    ++shareVersion;
    stopShareCountdown?.();
    stopShareCountdown = undefined;
    shareTime = undefined;
    shareContent.hidden = true;
    shareOriginsField.hidden = true;
    shareOriginSelect.replaceChildren();
    shareOriginSelect.onchange = null;
    shareCode.hidden = true;
    shareCode.removeAttribute('src');
    shareLocal.hidden = true;
    shareLink.value = '';
    shareStatus.textContent = '';
    shareQrStatus.textContent = '';
    shareExpiration.textContent = '';
    shareExpiration.removeAttribute('title');
  }

  function clearShare() {
    shareRequest = undefined;
    clearShareLink();
    shareSave.textContent = '生成链接';
    shareSave.disabled = true;
    shareSave.hidden = false;
    $('#library-share-name').textContent = '';
    $('#library-share-access-hint').textContent = '';
  }

  function showPermissions(item?: LibraryItem) {
    const owner = session;
    if (!owner || !defaultAccess || page.hidden || permissionDialog.open) return;
    permissionTarget = { owner, item };
    $('#library-permission-title').textContent = item ? '项目权限' : '权限设置';
    const name = $('#library-permission-item');
    name.textContent = item?.name ?? '';
    name.hidden = !item;
    $('#library-permission-label').textContent = item ? '访问范围' : '默认访问范围';
    const choices = [new Option(accessLabel('owner'), 'owner'), new Option(accessLabel('public'), 'public')];
    if (item) choices.unshift(new Option(`跟随 Library 默认权限（${accessLabel(defaultAccess)}）`, 'default'));
    permissionAccess.replaceChildren(...choices);
    permissionAccess.value = item ? item.access_override ?? 'default' : defaultAccess;
    permissionAccess.disabled = false;
    permissionSave.disabled = false;
    permissionStatus.textContent = '';
    $('#library-permission-hint').textContent = item
      ? '访问范围改变后，此项目之前的链接会失效。'
      : '默认权限适用于未单独设置的项目。访问范围改变后，这些项目之前的链接会失效。';
    permissionDialog.showModal();
  }

  async function savePermissions() {
    const target = permissionTarget;
    if (!target || permissionSave.disabled) return;
    const { owner, item } = target;
    const access = permissionAccess.value === 'default' ? null : permissionAccess.value as ShareAccess;
    permissionAccess.disabled = permissionSave.disabled = true;
    permissionStatus.textContent = '正在保存…';
    try {
      if (item) {
        const result = await ownerRequest(owner, '/api/library/item/access', { id: item.id, access });
        const { access_override }: { access_override: ShareAccess | null } = await result.json();
        if (permissionTarget !== target || !permissionDialog.open) return;
        item.access_override = access_override;
      } else {
        const result = await ownerRequest(owner, '/api/library/settings', { default_access: access });
        const data: { default_access: ShareAccess } = await result.json();
        if (permissionTarget !== target || !permissionDialog.open) return;
        defaultAccess = data.default_access;
      }
      permissionDialog.close();
      status.textContent = '权限设置已保存。';
      if (listRequest) void loadItems();
    } catch (error) {
      if (permissionTarget === target && permissionDialog.open) reportError(owner, error, permissionStatus);
    } finally {
      if (permissionTarget === target && permissionDialog.open) permissionAccess.disabled = permissionSave.disabled = false;
    }
  }

  function showDelete(item: LibraryItem) {
    if (!session || page.hidden || deleteDialog.open || deleteRequest) return;
    deleting = item;
    $('#library-delete-name').textContent = item.name;
    $('#library-delete-status').textContent = '';
    deleteDialog.showModal();
  }

  async function addPdf(kind: 'image' | 'pdf') {
    const owner = session;
    if (!owner || page.hidden || pdfOpening) return;
    const action = {};
    pdfOpening = action;
    try {
      tools ??= await import(toolsPath) as LibraryTools;
      if (owner !== session || page.hidden || pdfOpening !== action) return;
      const uploads = new WeakMap<File, Upload>();
      tools.openLibraryPdf(kind, async (file) => {
        const upload = uploads.get(file) ?? prepareUpload(owner, 'file', file.name, file);
        uploads.set(file, upload);
        await saveUpload(owner, upload, new XMLHttpRequest());
      });
    } catch (error) {
      reportError(owner, error);
    } finally {
      if (pdfOpening === action) pdfOpening = undefined;
    }
  }

  function clearList() {
    listRequest?.abort();
    listRequest = undefined;
    window.clearTimeout(searchTimer);
    stopListCountdown?.();
    stopListCountdown = undefined;
    itemExpirations.clear();
    list.replaceChildren();
    list.removeAttribute('aria-busy');
    listMessage.textContent = '';
    more.hidden = true;
    retryList.hidden = true;
    listLength = 0;
    next = null;
  }

  function close() {
    page.hidden = true;
    navigation.removeAttribute('aria-current');
    clearList();
    shareDialog.close();
    clearShare();
    permissionDialog.close();
    permissionTarget = undefined;
    $('#library-permission-item').textContent = '';
    permissionStatus.textContent = '';
    deleteDialog.close();
    deleting = undefined;
    $('#library-delete-name').textContent = '';
    $('#library-delete-status').textContent = '';
    textDialog.close();
    textForm.reset();
    $('#library-text-status').textContent = '';
    previewDialog.close();
    clearPreview();
    pdfOpening = undefined;
    tools?.closeLibraryPdf();
    dragDepth = 0;
    dropzone.classList.remove('is-dragging');
  }

  function setSession(id?: string) {
    session?.controller.abort();
    session = id ? { id, controller: new AbortController() } : undefined;
    transfers.clear();
    transfersList.replaceChildren();
    transfersPanel.hidden = true;
    files.value = '';
    search.value = '';
    status.textContent = '';
    limits = undefined;
    defaultAccess = undefined;
    permissions.disabled = true;
    retention.textContent = '';
    retention.hidden = true;
    quota.textContent = '';
    quota.hidden = true;
    fileLimit.textContent = '';
    fileLimit.hidden = true;
    textLimit.textContent = '';
    textLimit.hidden = true;
    deleteRequest = undefined;
    $<HTMLButtonElement>('#library-delete-form button[type="submit"]').disabled = false;
    close();
  }

  $('#library-choose-files').addEventListener('click', () => files.click());
  files.addEventListener('change', () => {
    if (files.files) queueFiles(files.files);
    files.value = '';
  });
  dropzone.addEventListener('dragenter', (event) => {
    if (!event.dataTransfer?.types.includes('Files')) return;
    event.preventDefault();
    ++dragDepth;
    dropzone.classList.add('is-dragging');
  });
  dropzone.addEventListener('dragover', (event) => {
    if (!event.dataTransfer?.types.includes('Files')) return;
    event.preventDefault();
    event.dataTransfer.dropEffect = 'copy';
  });
  dropzone.addEventListener('dragleave', () => {
    dragDepth = Math.max(0, dragDepth - 1);
    if (!dragDepth) dropzone.classList.remove('is-dragging');
  });
  dropzone.addEventListener('drop', (event) => {
    if (!event.dataTransfer?.types.includes('Files')) return;
    event.preventDefault();
    dragDepth = 0;
    dropzone.classList.remove('is-dragging');
    queueFiles(event.dataTransfer.files);
  });
  search.addEventListener('input', () => {
    clearList();
    searchTimer = window.setTimeout(() => void loadItems(), 180);
  });
  retryList.addEventListener('click', () => void loadItems());
  more.addEventListener('click', () => void loadItems(true));
  for (const dialog of [textDialog, previewDialog, shareDialog, deleteDialog, permissionDialog]) {
    dialog.querySelector('[data-library-close]')?.addEventListener('click', () => dialog.close());
  }
  previewDialog.addEventListener('close', () => { if (!previewDialog.open) clearPreview(); });
  $('#library-save-text').addEventListener('click', () => {
    $('#library-text-status').textContent = '';
    textDialog.showModal();
  });
  textDialog.addEventListener('close', () => textForm.reset());
  textForm.addEventListener('submit', (event) => {
    event.preventDefault();
    const owner = session;
    if (!owner || page.hidden) return;
    const text = $<HTMLTextAreaElement>('#library-text-form textarea').value;
    if (!text.trim()) {
      $('#library-text-status').textContent = '请输入要保存的文本。';
      return;
    }
    try {
      void queueTransfer(owner, 'text', '文本', new Blob([text])).catch(() => {});
      textDialog.close();
    } catch (error) {
      reportError(owner, error, $('#library-text-status'));
    }
  });
  shareDialog.addEventListener('close', () => { if (!shareDialog.open) clearShare(); });
  shareSave.addEventListener('click', () => void createShareLink());
  permissions.addEventListener('click', () => showPermissions());
  permissionDialog.addEventListener('close', () => { if (!permissionDialog.open) permissionTarget = undefined; });
  permissionForm.addEventListener('submit', (event) => {
    event.preventDefault();
    void savePermissions();
  });
  copyShareLink.addEventListener('click', async () => {
    const version = shareVersion;
    if (copyShareLink.disabled || !shareLink.value) return;
    if (shareTime && shareTime() <= 0) {
      expireShare();
      return;
    }
    copyingShare = copyShareLink.disabled = true;
    try {
      await clipboardText(shareLink.value);
      if (shareVersion === version && shareDialog.open) shareStatus.textContent = '已复制链接。';
    } catch {
      if (shareVersion !== version || !shareDialog.open) return;
      shareStatus.textContent = '无法访问剪贴板，请选择链接复制。';
      shareLink.select();
    } finally {
      copyingShare = false;
      copyShareLink.disabled = !!shareTime && shareTime() <= 0;
    }
  });
  deleteForm.addEventListener('submit', async (event) => {
    event.preventDefault();
    const owner = session;
    const item = deleting;
    if (!owner || page.hidden || !item || deleteRequest) return;
    const button = $<HTMLButtonElement>('#library-delete-form button[type="submit"]');
    const action = {};
    deleteRequest = action;
    button.disabled = true;
    const feedback = $('#library-delete-status');
    feedback.textContent = '正在删除…';
    try {
      await ownerRequest(owner, '/api/library/delete', { id: item.id });
      requireCurrent(owner);
      deleteDialog.close();
      status.textContent = `已删除 ${item.name}`;
      await loadItems();
      if (owner === session && !page.hidden) search.focus({ preventScroll: true });
    } catch (error) {
      if (owner !== session) return;
      reportError(owner, error, deleteDialog.open ? feedback : status);
    } finally {
      if (deleteRequest === action) {
        deleteRequest = undefined;
        button.disabled = false;
      }
    }
  });
  for (const button of page.querySelectorAll<HTMLButtonElement>('[data-library-pdf]')) {
    button.addEventListener('click', () => void addPdf(button.dataset.libraryPdf === 'image' ? 'image' : 'pdf'));
  }

  return {
    open() {
      if (!session || !page.hidden) return;
      page.hidden = false;
      navigation.setAttribute('aria-current', 'page');
      title.focus({ preventScroll: true });
      $('#library-scroll').scrollTop = 0;
      void loadItems();
    },
    close,
    setSession,
    isOpen: () => !page.hidden,
    hasActivity: () => !page.hidden || transfers.size > 0,
  };
}

export function isLibraryShareLocation() {
  return location.pathname === '/' && location.hash.startsWith(sharedPrefix);
}

export function openLibraryReceiver(apiBase: string, openLogin: () => void) {
  const page = $('#library-receiver');
  const title = $('#library-receiver-title');
  const details = $('#library-receiver-details');
  const status = $('#library-receiver-status');
  const action = $<HTMLButtonElement>('#library-receiver-action');
  const login = $<HTMLButtonElement>('#library-receiver-login');
  const token = location.hash.slice(sharedPrefix.length);
  const access = new AbortController();
  const expiry = document.createElement('span');
  let stopCountdown: (() => void) | undefined;
  page.hidden = false;
  document.title = 'Chat · Library 分享';
  login.addEventListener('click', openLogin);
  const expire = () => {
    stopCountdown?.();
    access.abort();
    expiry.textContent = '已到期';
    status.textContent = '分享链接已失效。';
    action.disabled = true;
  };
  const showError = (error: unknown) => {
    if (error instanceof LibraryError && (error.code === 'share_login_required' || error.code === 'share_access_denied')) {
      stopCountdown?.();
      access.abort();
      title.textContent = 'Library 分享';
      details.replaceChildren();
      details.hidden = true;
      action.hidden = true;
      const denied = error.code === 'share_access_denied';
      status.textContent = denied ? '当前账号无权查看此分享。' : '请登录有访问权限的 Chat 账号。';
      login.textContent = denied ? '切换账号' : '登录';
      login.hidden = false;
    } else if (error instanceof LibraryError && error.status === 404) {
      expire();
    } else {
      status.textContent = failure(error);
    }
  };
  if (!/^[a-f0-9]{64}$/.test(token)) {
    showError(new LibraryError(404));
    return;
  }
  const base = `${apiBase}/api/library/shared?token=${token}`;
  const readShare = (content: boolean) => fetch(content ? `${base}&download=1` : base, {
    credentials: 'include', cache: 'no-store', signal: access.signal,
  }).then(requireSuccess);
  status.textContent = '正在读取分享…';
  void readShare(false).then((response) => response.json()).then(({ item, expires_at, server_now }: ReceiverItem) => {
    title.textContent = item.name;
    expiry.title = `${dateFormat.format(expires_at)} 到期`;
    expiry.textContent = expiry.title;
    details.replaceChildren(`${itemDetails(item)} · `, expiry);
    details.hidden = false;
    status.textContent = '';
    action.textContent = item.kind === 'file' ? '下载文件' : '复制文本';
    action.hidden = false;
    const remaining = remainingTime(expires_at, server_now);
    const isExpired = () => !!remaining && remaining() <= 0;
    if (remaining) {
      stopCountdown = countdown(() => {
        const left = remaining();
        if (left <= 0) {
          expire();
          return false;
        }
        expiry.textContent = formatRemaining(left);
        return true;
      });
    }
    const requireUnexpired = () => {
      if (isExpired()) expire();
      access.signal.throwIfAborted();
    };
    action.addEventListener('click', async () => {
      if (isExpired()) expire();
      if (access.signal.aborted) return;
      status.textContent = '';
      action.disabled = true;
      const content = readShare(true);
      try {
        if (item.kind === 'file') {
          const blob = await (await content).blob();
          requireUnexpired();
          downloadBlob(blob, item.name);
        } else {
          await clipboardText(content.then(readText).then((text) => {
            requireUnexpired();
            return text;
          }));
          if (!access.signal.aborted) status.textContent = '已复制文本。';
        }
      } catch (error) {
        if (!access.signal.aborted) showError(error);
      } finally {
        action.disabled = access.signal.aborted;
      }
    });
  }).catch(showError);
}
