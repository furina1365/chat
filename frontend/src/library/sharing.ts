import { clipboardText } from '../browser';
import { $ } from '../dom';
import type { LibraryClient, LibrarySession } from './client';
import { accessLabel, countdown, dateFormat, formatRemaining, remainingTime } from './display';
import { sharedPrefix } from './receiver';
import { loadLibraryTools } from './tools';
import type { LibraryItem, LibraryShare, ShareAccess } from './types';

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

export function bindSharing(client: LibraryClient, reloadIfPending: () => void) {
  const { apiBase, ownerRequest, reportError } = client;
  const page = $('#library-page');

  const status = $('#library-status');

  const permissions = $<HTMLButtonElement>('#library-permissions');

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

  let shareRequest: { owner: LibrarySession; item: LibraryItem } | undefined;
  let permissionTarget: { owner: LibrarySession; item?: LibraryItem } | undefined;
  let defaultAccess: ShareAccess | undefined;

  let shareVersion = 0;
  let shareTime: (() => number) | undefined;
  let stopShareCountdown: (() => void) | undefined;
  let copyingShare = false;

  async function shareItem(item: LibraryItem) {
    const owner = client.session;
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
      const tools = await loadLibraryTools();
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
    const owner = client.session;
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
      reloadIfPending();
    } catch (error) {
      if (permissionTarget === target && permissionDialog.open) reportError(owner, error, permissionStatus);
    } finally {
      if (permissionTarget === target && permissionDialog.open) permissionAccess.disabled = permissionSave.disabled = false;
    }
  }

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

  function close() {
    shareDialog.close();
    clearShare();
    permissionDialog.close();
    permissionTarget = undefined;
    $('#library-permission-item').textContent = '';
    permissionStatus.textContent = '';
  }

  function setDefault(access?: ShareAccess) {
    defaultAccess = access;
    permissions.disabled = !defaultAccess;
  }

  return { shareItem, showPermissions, setDefault, close };
}
