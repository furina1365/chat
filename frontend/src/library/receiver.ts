import { clipboardText, downloadBlob } from '../browser';
import { $ } from '../dom';
import { failure, LibraryError, readText, requireSuccess } from './client';
import { countdown, dateFormat, formatRemaining, itemDetails, remainingTime } from './display';
import type { LibraryItem } from './types';

interface ReceiverItem {
  item: Pick<LibraryItem, 'kind' | 'name' | 'size'>;
  expires_at: number;
  server_now?: number;
}

export const sharedPrefix = '#library-share=';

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
