import type { Client } from '../client';
import { $ } from '../dom';
import { errorMessage } from '../errors';
import { loadTurnstile, type TurnstileApi } from '../turnstile';
import type { ChatCredentialStatus } from '../types';

export type ChatCredentialGate = ReturnType<typeof bindChatCredential>;

export function bindChatCredential(client: Client, enterChat: () => void) {
  const { api } = client;
  const shell = $('.app-shell');
  const chatEntry = $('#chat-entry');
  const chatTurnstile = $('#chat-turnstile');
  const chatTurnstileStatus = $('#chat-turnstile-status');
  const chatTurnstileRetry = $('#chat-turnstile-retry');
  const chatCredentialUpdates = typeof BroadcastChannel === 'function' ? new BroadcastChannel('chat:credential') : undefined;
  const sharedChatCredential = Symbol('shared chat credential');
  let chatVerification: { controller: AbortController; promise: Promise<void>; renewing: boolean } | undefined;
  let chatCredentialEnabled = false;
  let chatCredentialTimer: number | undefined;

  function showChatVerification(message: string, retry = false) {
    chatTurnstile.hidden = false;
    chatTurnstile.classList.remove('checking');
    chatTurnstile.removeAttribute('aria-hidden');
    chatTurnstileStatus.textContent = message;
    chatTurnstileRetry.hidden = !retry;
  }

  function clearChatVerification() {
    chatVerification?.controller.abort();
    chatVerification = undefined;
    chatCredentialEnabled = false;
    clearTimeout(chatCredentialTimer);
    chatEntry.hidden = true;
    chatTurnstile.hidden = true;
  }

  async function renewChatCredential(siteKey: string, signal: AbortSignal, entry: boolean) {
    signal.throwIfAborted();
    let turnstile: TurnstileApi | undefined;
    let widgetId: string | undefined;
    let timeout: number | undefined;
    let cancel: (() => void) | undefined;
    try {
      const token = await new Promise<string>((resolve, reject) => {
        cancel = () => reject(signal.reason);
        signal.addEventListener('abort', cancel, { once: true });
        const timedOut = () => reject(new Error('人机验证超时，请重试。'));
        timeout = window.setTimeout(timedOut, 120000);
        void loadTurnstile().then((widget) => {
          signal.throwIfAborted();
          turnstile = widget;
          widgetId = widget.render($('#chat-turnstile-widget'), {
            sitekey: siteKey, action: 'chat_credential', size: window.innerWidth < 360 ? 'compact' : 'flexible',
            appearance: entry ? 'always' : 'interaction-only', retry: 'never',
            'before-interactive-callback': () => {
              if (!entry && !signal.aborted) showChatVerification('请完成人机验证。');
            },
            'refresh-expired': 'manual', 'refresh-timeout': 'manual', 'response-field': false,
            callback: resolve,
            'error-callback': () => { reject(new Error('人机验证失败，请重试。')); return true; },
            'expired-callback': () => reject(new Error('人机验证已过期，请重试。')),
            'timeout-callback': timedOut,
          });
          if (entry) chatTurnstileStatus.textContent = '';
        }).catch(reject);
      });
      signal.throwIfAborted();
      if (!entry && !chatTurnstile.classList.contains('checking')) chatTurnstileStatus.textContent = '正在校验…';
      return await api('/api/auth/chat-credential', { turnstile_token: token }, signal);
    } finally {
      clearTimeout(timeout);
      if (cancel) signal.removeEventListener('abort', cancel);
      if (widgetId !== undefined) turnstile?.remove(widgetId);
    }
  }

  function scheduleChatCredentialCheck(expiresInMs: number) {
    clearTimeout(chatCredentialTimer);
    chatCredentialTimer = window.setTimeout(refreshChatCredential, Math.min(expiresInMs, 2_147_483_647));
  }

  function useChatCredentialStatus(status: ChatCredentialStatus) {
    chatCredentialEnabled = status.enabled;
    clearTimeout(chatCredentialTimer);
    if (!status.enabled) return true;
    if (!status.remaining_generations) return false;
    scheduleChatCredentialCheck(status.expires_in_ms);
    return true;
  }

  async function adoptSharedChatCredential() {
    const verification = chatVerification;
    if (!verification?.renewing) return;
    const { signal } = verification.controller;
    try {
      const status = await api('/api/auth/chat-credential', undefined, signal);
      if (chatVerification === verification && !signal.aborted && useChatCredentialStatus(status)) {
        verification.controller.abort(sharedChatCredential);
      }
    } catch {
      // The current verification can continue if the shared status cannot be read.
    }
  }

  async function requestChatCredential(controller: AbortController, entry: boolean) {
    const { signal } = controller;
    const status = await api('/api/auth/chat-credential', undefined, signal);
    signal.throwIfAborted();
    if (useChatCredentialStatus(status)) return;
    if (chatVerification?.controller === controller) chatVerification.renewing = true;

    if (entry) {
      chatEntry.hidden = false;
      showChatVerification('正在加载人机验证…');
    } else {
      chatTurnstile.classList.add('checking');
      chatTurnstile.setAttribute('aria-hidden', 'true');
      chatTurnstile.hidden = false;
      chatTurnstileRetry.hidden = true;
    }
    const issued = await renewChatCredential(status.site_key, signal, entry);
    signal.throwIfAborted();
    scheduleChatCredentialCheck(issued.expires_in * 1000);
    chatCredentialUpdates?.postMessage(client.session?.session_id);
  }

  function checkChatCredential(): Promise<void> {
    if (chatVerification) return chatVerification.promise;
    const controller = new AbortController();
    const { signal } = controller;
    const entry = Boolean(shell.hidden);
    if (entry) $('#chat-entry-content').append(chatTurnstile);

    const promise = requestChatCredential(controller, entry).catch((error) => {
      if (signal.reason === sharedChatCredential) return;
      if (!signal.aborted) {
        if (entry) chatEntry.hidden = false;
        showChatVerification(error instanceof TypeError ? '无法连接服务，请重试。' : errorMessage(error), true);
      }
      throw error;
    }).then(() => {
      if (chatVerification?.controller === controller) chatTurnstile.hidden = true;
    }).finally(() => {
      if (chatVerification?.controller === controller) chatVerification = undefined;
    });
    chatVerification = { controller, promise, renewing: false };
    return promise;
  }

  function refreshChatCredential() {
    if (client.session && chatCredentialEnabled && !shell.hidden && !document.hidden) {
      void checkChatCredential().catch(() => {});
    }
  }

  async function verifyChatForRequest(signal: AbortSignal) {
    signal.throwIfAborted();
    let cancel: (() => void) | undefined;
    try {
      await new Promise<void>((resolve, reject) => {
        cancel = () => reject(signal.reason);
        signal.addEventListener('abort', cancel, { once: true });
        void checkChatCredential().then(resolve, reject);
      });
    } finally {
      if (cancel) signal.removeEventListener('abort', cancel);
    }
  }

  document.addEventListener('visibilitychange', () => {
    if (document.hidden) return;
    if (chatVerification?.renewing) void adoptSharedChatCredential();
    else refreshChatCredential();
  });
  chatCredentialUpdates?.addEventListener('message', (event) => {
    if (client.session?.session_id && event.data === client.session?.session_id) void adoptSharedChatCredential();
  });
  chatTurnstileRetry.addEventListener('click', () => {
    if (shell.hidden) void enterChat();
    else void checkChatCredential().catch(() => {});
  });

  function afterRequest() {
    const epoch = client.epoch;
    const verification = chatVerification;
    if (verification) {
      void verification.promise.then(() => {
        if (epoch === client.epoch) refreshChatCredential();
      }, () => {});
    } else refreshChatCredential();
  }

  async function enter() {
    const epoch = client.epoch;
    await checkChatCredential();
    if (client.epoch !== epoch) return;
    chatEntry.hidden = true;
    $('#chat-verification-inline').append(chatTurnstile);
  }

  return {
    enter, afterRequest, verify: verifyChatForRequest, clear: clearChatVerification,
    get enabled() { return chatCredentialEnabled; },
  };
}
