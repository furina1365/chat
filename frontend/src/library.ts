import { clipboardText, downloadBlob } from './browser';
import { $, icon } from './dom';
import { createLibraryClient, readText, requireCurrent } from './library/client';
import { countdown, dateFormat, formatCountdown, formatSize, itemDetails, itemIcon, libraryButton, retentionDescription, serverClock } from './library/display';
import { bindSharing } from './library/sharing';
import type { LibraryItem, LibraryList } from './library/types';
import { bindUploads } from './library/uploads';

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
  const retryList = $('#library-retry-list');
  const more = $<HTMLButtonElement>('#library-more');
  const previewDialog = $<HTMLDialogElement>('#library-preview-dialog');
  const previewTitle = $('#library-preview-title');
  const previewStatus = $('#library-preview-status');
  const previewContent = $('#library-preview-content');
  const deleteDialog = $<HTMLDialogElement>('#library-delete-dialog');
  const deleteForm = $<HTMLFormElement>('#library-delete-form');
  const fileLimit = $('#library-file-limit');
  const textLimit = $('#library-text-limit');
  let listRequest: AbortController | undefined;
  let previewRequest: AbortController | undefined;
  let searchTimer: number | undefined;
  let next: string | null = null;
  let listLength = 0;
  let usedBytes = 0;
  let quotaBytes = 0;
  let listNow = serverClock();
  let stopListCountdown: (() => void) | undefined;
  const itemExpirations = new Map<LibraryItem, { row: HTMLLIElement; label: HTMLElement; expiresAt: number }>();
  let deleting: LibraryItem | undefined;
  let deleteRequest: object | undefined;

  const client = createLibraryClient(apiBase, onSessionFailure, status);
  const { ownerRequest, reportError } = client;
  const uploads = bindUploads(client, loadItems);
  const sharing = bindSharing(client, () => { if (listRequest) void loadItems(); });

  async function readOwnerItem(item: LibraryItem, button: HTMLButtonElement, hasExpired: () => boolean) {
    const owner = client.session;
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
        if (owner === client.session) status.textContent = '已复制文本。';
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
    const owner = client.session;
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
    const share = libraryButton('分享', 'text-button', () => { if (!hasExpired()) void sharing.shareItem(item); });
    if (typeof expiresAt === 'number' && Number.isFinite(expiresAt)) {
      lifetime.classList.add('is-timed');
      lifetime.setAttribute('role', 'timer');
      lifetime.setAttribute('aria-label', '剩余时间');
      lifetime.title = `${dateFormat.format(expiresAt)} 到期`;
      lifetime.insertBefore(icon('clock'), time);
      itemExpirations.set(item, { expiresAt, row, label: time });
    } else {
      time.textContent = '长期保留';
    }
    actions.append(read, share, libraryButton('权限', 'text-button', () => sharing.showPermissions(item)),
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
    const owner = client.session;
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
      const response = await ownerRequest(owner, `/api/library/items${params.toString() ? `?${params}` : ''}`, undefined, controller.signal);
      const data: LibraryList = await response.json();
      if (listRequest !== controller || owner !== client.session) return;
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
      uploads.setLimits(data);
      sharing.setDefault(data.default_access);
      if (data.retention_seconds !== undefined) {
        retention.textContent = retentionDescription(data.retention_seconds);
        retention.hidden = false;
      }
      fileLimit.textContent = `单个文件上限 ${formatSize(data.max_file_bytes)}`;
      fileLimit.hidden = false;
      textLimit.textContent = `单条文本上限 ${formatSize(data.max_text_bytes)}`;
      textLimit.hidden = false;
    } catch (error) {
      if (listRequest !== controller || owner !== client.session) return;
      reportError(owner, error, listMessage);
      if (owner === client.session) {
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

  function showDelete(item: LibraryItem) {
    if (!client.session || page.hidden || deleteDialog.open || deleteRequest) return;
    deleting = item;
    $('#library-delete-name').textContent = item.name;
    $('#library-delete-status').textContent = '';
    deleteDialog.showModal();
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
    sharing.close();
    uploads.close();
    deleteDialog.close();
    deleting = undefined;
    $('#library-delete-name').textContent = '';
    $('#library-delete-status').textContent = '';
    previewDialog.close();
    clearPreview();
  }

  function setSession(id?: string) {
    client.setSession(id);
    uploads.reset();
    sharing.setDefault();
    search.value = '';
    status.textContent = '';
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

  search.addEventListener('input', () => {
    clearList();
    searchTimer = window.setTimeout(() => void loadItems(), 180);
  });
  retryList.addEventListener('click', () => void loadItems());
  more.addEventListener('click', () => void loadItems(true));
  for (const dialog of document.querySelectorAll<HTMLDialogElement>('dialog[id^="library-"]')) {
    dialog.querySelector('[data-library-close]')?.addEventListener('click', () => dialog.close());
  }
  previewDialog.addEventListener('close', () => { if (!previewDialog.open) clearPreview(); });

  deleteForm.addEventListener('submit', async (event) => {
    event.preventDefault();
    const owner = client.session;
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
      if (owner === client.session && !page.hidden) search.focus({ preventScroll: true });
    } catch (error) {
      if (owner !== client.session) return;
      reportError(owner, error, deleteDialog.open ? feedback : status);
    } finally {
      if (deleteRequest === action) {
        deleteRequest = undefined;
        button.disabled = false;
      }
    }
  });

  return {
    open() {
      if (!client.session || !page.hidden) return;
      page.hidden = false;
      navigation.setAttribute('aria-current', 'page');
      title.focus({ preventScroll: true });
      $('#library-scroll').scrollTop = 0;
      void loadItems();
    },
    close,
    setSession,
    isOpen: () => !page.hidden,
    hasActivity: () => !page.hidden || uploads.hasTransfers(),
  };
}
