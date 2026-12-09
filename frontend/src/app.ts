import { $, formInput } from './dom';
import { AttachmentDrafts, selectionsKey } from './chat-attachments';
import { bindLibrary, isLibraryShareLocation, openLibraryReceiver } from './library';
import { bindThemeToggle } from './theme';
import { loadTurnstile } from './turnstile';
import type { TurnstileApi } from './turnstile';
import type { AccountView, Attachment, AuthConfig, AuthenticatedSession, AuthMode, ChatCredentialStatus, ChatRequest, Conversation, DeviceSession, GetResponses, HistoryCursor, Message, MessageView, Model, PendingContinue, PendingRegenerate, PendingReply, PendingSend, PostContracts, ReasoningEffort, ReasoningView, Registration, StreamView, TokenUsage, User } from './types';
import type * as MarkdownRenderer from './markdown';

declare global {
  interface Window { ChatMarkdown?: typeof MarkdownRenderer }
}

const host = window.location.hostname || 'localhost';
const localAssetPreview = location.protocol === 'http:' && location.port === '8000' &&
  ['localhost', '127.0.0.1', '[::1]'].includes(host);
const apiBase = location.protocol !== 'file:' && !localAssetPreview
  ? location.origin : `http://${host.includes(':') ? `[${host.replace(/^\[|\]$/g, '')}]` : host}:53411`;
const library = bindLibrary(apiBase, handleSessionFailure);
const librarySessionUpdates = typeof BroadcastChannel === 'function' ? new BroadcastChannel('chat:library-session') : undefined;
const shell = $('.app-shell');
const workspace = $('#workspace');
const list = $('#conversation-list');
const messagesElement = $('#messages');
const prompt = $('#prompt');
const maxPromptLength = 20_000;
const touchInput = window.matchMedia('(pointer: coarse)');
const deleteDialog = $<HTMLDialogElement>('#delete-conversation-dialog');
const authDialog = $<HTMLDialogElement>('#auth-dialog');
const sendButton = $('#send');
const filePicker = $<HTMLInputElement>('#chat-file-picker');
const addFilesButton = $<HTMLButtonElement>('#chat-add-files');
const attachmentDrafts = new AttachmentDrafts($('#chat-attachments'), $('#chat-attachment-notice'), {
  async upload(file, requestId, signal) {
    const query = new URLSearchParams({ name: file.name, request_id: requestId });
    const result = await requestJson(`/api/chat/attachments?${query}`, {
      method: 'POST', body: file, signal,
      headers: { ...apiHeaders(true), 'Content-Type': 'application/octet-stream' },
    }) as { attachment: Attachment };
    return result.attachment;
  },
  async extract(id, signal) {
    return (await api('/api/chat/attachments/extract', { id }, signal)).attachment;
  },
  async discard(id) { await api('/api/chat/attachments/discard', { id }); },
  url: id => `${apiBase}/api/chat/attachments/content?${new URLSearchParams({ id })}`,
}, makeId, () => updateComposer());
const status = $('#status');
const retryButton = $('#retry');
const modelSelect = $('#model-select');
const modelMenu = $('#model-menu');
const modelOptions = $('#model-options');
const modelOptionsToggle = $<HTMLButtonElement>('#model-options-toggle');
const effortOptions = $('#effort-options');
const effortControl = $('#effort-control');
const effortSlider = $<HTMLInputElement>('#effort-slider');
const stopButton = $('#stop');
let models: Model[] = [];
let modelError = '';
let defaultModel: Model | null = null;
let defaultReasoningEffort: ReasoningEffort | undefined;
let choosingModel = false;
let streamFrame: number | null = null;
let streamElement: HTMLElement | null = null;
const scrollArea = $('#conversation-scroll');
const jumpToLatestButton = $('#jump-to-latest');
let latestReply: Element | undefined;
const pending = new Map<string | null, PendingReply>();
const pendingSends = new Map<string, PendingSend>();
const pendingReplyActions = new Map<string, PendingRegenerate | PendingContinue>();
const selectingBranches = new Set<string>();
const failures = new Map<string | null, string>();
const notices = new Map<string | null, string>();
const drafts = new Map<string | null, string>();
const draftStoragePrefix = 'chat:draft:';
const messageViews = new WeakMap<Message, MessageView>();
const conversationMessageViews = new WeakMap<Conversation, Map<string, MessageView>>();
const streamViews = new WeakMap<PendingReply, StreamView>();
const turnViews = new WeakMap<MessageView, HTMLDivElement>();
interface ActiveTurnAnchor {
  userMessageId?: string;
  requestId?: string;
  element?: HTMLDivElement;
  scrolled?: boolean;
}
const activeTurnByConversation = new Map<string, ActiveTurnAnchor>();
const expandedReasoning = new WeakMap<Conversation, Map<string, boolean>>();
let conversations: Conversation[] = [];
let activeId: string | null = null;
let historyError = '';
let currentUser: User | null = null;
let currentSessionId: string | undefined;
let authEpoch = 0;
let tokenUsageRequest = 0;
let authMode: AuthMode = 'login';
let nextHistory: HistoryCursor | null = null;
const polling = new Map<string, number>();
const conversationErrors = new Map<string, string>();
const latestRefresh = new WeakMap<Conversation, object>();
let conversationLoad: { id: string } | null = null;
let formError = '';
let creatingConversation: { draftVersion: number } | null = null;
let newDraftVersion = 0;
let createError = '';
let accountView: AccountView = 'home';
let accountViewVersion = 0;
let logoutAllReturnView: AccountView = 'home';
let selectedDevice: DeviceSession | null = null;
let deviceSessions: DeviceSession[] = [];
let devicesCursor = '0';
let devicesLoading = false;
let emailVerifiedUntil = 0;
let emailVerificationTimer: number | undefined;

function icon(name: string) {
  const svg = document.createElementNS('http://www.w3.org/2000/svg', 'svg');
  svg.setAttribute('aria-hidden', 'true');
  const use = document.createElementNS('http://www.w3.org/2000/svg', 'use');
  use.setAttribute('href', `#icon-${name}`);
  svg.append(use);
  return svg;
}

class ApiError extends Error {
  constructor(message: string, readonly code: string, readonly status?: number) { super(message); }
}
function errorCode(error: unknown): string | undefined {
  return error instanceof ApiError ? error.code : undefined;
}
function errorMessage(error: unknown): string {
  return error instanceof Error ? error.message : '请求失败，请稍后重试。';
}
function errorPayload(data: unknown): { code?: string; error?: string; recoverAt?: number } {
  if (typeof data !== 'object' || data === null) return {};
  return {
    code: 'code' in data && typeof data.code === 'string' ? data.code : undefined,
    error: 'error' in data && typeof data.error === 'string' ? data.error : undefined,
    recoverAt: 'recover_at' in data && typeof data.recover_at === 'number' ? data.recover_at : undefined,
  };
}
const numberFormat = new Intl.NumberFormat('zh-CN');
const quotaTimeFormat = new Intl.DateTimeFormat('zh-CN', {
  month: 'numeric', day: 'numeric', hour: '2-digit', minute: '2-digit', hourCycle: 'h23', timeZone: 'Asia/Singapore',
});
function quotaRecovery(recoverAt: number) {
  return `预计 ${quotaTimeFormat.format(recoverAt)} 恢复（新加坡时间）`;
}
function isQuotaRejection(code: string | undefined) {
  return code === 'personal_token_quota_exceeded' || code === 'site_token_quota_exceeded';
}
function generationError(data: unknown, status?: number) {
  const { code, error, recoverAt } = errorPayload(data);
  let message = error || '生成失败，请重试。';
  if (isQuotaRejection(code) && recoverAt !== undefined) message += quotaRecovery(recoverAt) + '。';
  return new ApiError(message, code || 'generation_failed', status);
}
function requiresChatCredential(error: ApiError) {
  return error.status === 403 && error.code === 'chat_credential_required';
}
function renderTokenUsage(snapshot: GetResponses['/api/token-usage'] | undefined, placeholder: string) {
  for (const scope of ['personal', 'site'] as const) {
    const usage: TokenUsage | undefined = snapshot?.[scope];
    $(`#${scope}-token-usage`).textContent = usage
      ? `${numberFormat.format(usage.confirmed_tokens)} / ${numberFormat.format(usage.limit)}` : placeholder;
    const bar = document.querySelector<HTMLElement>(`#${scope}-token-bar`);
    if (bar) {
      const ratio = usage && usage.limit > 0 ? Math.min(1, Math.max(0, usage.confirmed_tokens / usage.limit)) : 0;
      bar.style.width = `${Math.round(ratio * 100)}%`;
      bar.classList.toggle('is-warn', ratio >= 0.8 && ratio < 1);
      bar.classList.toggle('is-full', ratio >= 1);
    }
    const details = $(`#${scope}-token-usage-details`);
    const messages = [];
    if (usage?.missing_usage) messages.push('部分调用用量缺报');
    if (usage?.recover_at) messages.push(quotaRecovery(usage.recover_at));
    details.textContent = messages.join('。');
    details.hidden = messages.length === 0;
  }
}
async function refreshTokenUsage() {
  if (!currentUser) return;
  const epoch = authEpoch;
  const request = ++tokenUsageRequest;
  try {
    const snapshot = await api('/api/token-usage');
    if (epoch === authEpoch && request === tokenUsageRequest) renderTokenUsage(snapshot, '');
  } catch {
    if (epoch === authEpoch && request === tokenUsageRequest) renderTokenUsage(undefined, '暂不可用');
  }
}
window.addEventListener('focus', () => void refreshTokenUsage());

function draftSessionPrefix(sessionId: string) {
  return `${draftStoragePrefix}${sessionId}:`;
}

function readDraft(id: string | null) {
  const cached = drafts.get(id);
  if (cached !== undefined || !currentSessionId) return cached ?? '';
  try {
    return sessionStorage.getItem(draftSessionPrefix(currentSessionId) + (id ?? 'new')) ?? '';
  } catch {
    return '';
  }
}

function writeDraft(id: string | null, text: string) {
  if (text && drafts.get(id) === text) return;
  drafts.set(id, text);
  try {
    if (currentSessionId) {
      const key = draftSessionPrefix(currentSessionId) + (id ?? 'new');
      // 存储空间不足时保留内存中的编辑，并避免刷新恢复旧文本。
      sessionStorage.removeItem(key);
      if (text) sessionStorage.setItem(key, text);
    }
    if (!text) drafts.delete(id);
  } catch { /* 浏览器存储不可用时仍可在当前页面编辑。 */ }
}

function clearStoredDrafts(keepSessionId?: string) {
  try {
    const storage = sessionStorage;
    const keepPrefix = keepSessionId ? draftSessionPrefix(keepSessionId) : undefined;
    for (let i = storage.length - 1; i >= 0; i -= 1) {
      const key = storage.key(i);
      if (key?.startsWith(draftStoragePrefix) && (!keepPrefix || !key.startsWith(keepPrefix))) storage.removeItem(key);
    }
  } catch { /* 浏览器存储不可用。 */ }
}

function matchingPendingSend(id: string | null, text = prompt.value.trim()): PendingSend | undefined {
  if (!id) return undefined;
  const send = pendingSends.get(id);
  return send && send.content === text && selectionsKey(send.attachments) === selectionsKey(attachmentDrafts.items(id))
    ? send : undefined;
}
function clearConfirmedSend(id: string, send: PendingSend) {
  if (pendingSends.get(id) === send) pendingSends.delete(id);
  attachmentDrafts.confirmed(id, send.attachments);
  if (readDraft(id) === send.raw) writeDraft(id, '');
  if (activeId === id && prompt.value === send.raw) {
    prompt.value = '';
    resizePrompt();
  }
}
function unsavedFailureMessage(error: unknown): string {
  if (error instanceof TypeError || errorCode(error) === 'stream_incomplete') {
    return '连接已断开，保存结果尚未确认，可用原请求重试。';
  }
  return errorMessage(error);
}
function apiHeaders(write: boolean, bindSession = true): Record<string, string> {
  const headers: Record<string, string> = write ? { 'Content-Type': 'application/json', 'X-Chat-Request': '1' } : {};
  if (bindSession && currentSessionId) headers['X-Chat-Session'] = currentSessionId;
  return headers;
}
function handleSessionFailure(code: string | undefined) {
  if (!currentUser) return;
  if (code === 'session_changed') signedOut('登录会话已变化，请刷新页面以使用当前账号。');
  if (code === 'unauthenticated') signedOut('登录已过期，请重新登录。');
}
function api<P extends keyof GetResponses>(path: P, body?: undefined, signal?: AbortSignal): Promise<GetResponses[P]>;
function api<P extends keyof PostContracts>(path: P, body: PostContracts[P]['body'], signal?: AbortSignal): Promise<PostContracts[P]['response']>;
async function api(path: string, body?: object, signal?: AbortSignal): Promise<unknown> {
  return requestJson(path, {
    method: body === undefined ? 'GET' : 'POST',
    headers: apiHeaders(body !== undefined, path !== '/api/auth/config'),
    body: body === undefined ? undefined : JSON.stringify(body),
    signal,
  });
}
async function requestJson(path: string, options: RequestInit): Promise<unknown> {
  const epoch = authEpoch;
  const response = await fetch(`${apiBase}${path}`, { ...options, credentials: 'include' });
  const data: unknown = await response.json().catch(() => ({}));
  if (path !== '/api/auth/config' && epoch !== authEpoch) throw new ApiError('账号已切换。', 'session_changed', response.status);
  if (!response.ok) {
    const failure = errorPayload(data);
    handleSessionFailure(failure.code);
    throw new ApiError(failure.error || '请求失败，请稍后重试。', failure.code || 'request_failed', response.status);
  }
  return data;
}
function feedback(target: HTMLElement, message: string, success = false) {
  target.textContent = message;
  target.classList.toggle('success', success);
}

let authConfig: AuthConfig | undefined;
let authConfigRequest: Promise<AuthConfig> | undefined;
let recoverSession = false;
type AuthChallengeAction = Extract<AuthMode, 'login' | 'register'>;

interface AuthChallenge {
  api?: TurnstileApi;
  widgetId?: string;
  configured: boolean;
  token: string;
}
let authChallenge: AuthChallenge | undefined;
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

function updateRegistrationAvailability() {
  const closed = authConfig?.registration_enabled === false;
  $('#auth-switch').hidden = authMode === 'login' && closed;
  $('#auth-registration-closed').hidden = authMode !== 'login' || !closed;
  $('#landing-cta').textContent = closed ? '登录使用' : '创建账号';
  $('#landing-cta-note').hidden = !closed;
}

function loadAuthConfig(refresh = false): Promise<AuthConfig> {
  if (authConfig && !refresh && !authConfigRequest) return Promise.resolve(authConfig);
  authConfigRequest ??= api('/api/auth/config').then((config) => {
    authConfig = config;
    if (!config.registration_enabled && authMode === 'register') setAuthMode('login');
    else updateRegistrationAvailability();
    updateAuthSubmit();
    return config;
  }).finally(() => { authConfigRequest = undefined; });
  return authConfigRequest;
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
  chatCredentialUpdates?.postMessage(currentSessionId);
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
  if (currentUser && chatCredentialEnabled && !shell.hidden && !document.hidden) {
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
  if (currentSessionId && event.data === currentSessionId) void adoptSharedChatCredential();
});
chatTurnstileRetry.addEventListener('click', () => {
  if (shell.hidden) void enterChat(authEpoch);
  else void checkChatCredential().catch(() => {});
});

function updateAuthSubmit() {
  const challengeApplies = authMode === 'login' || authMode === 'register';
  $('#auth-submit').disabled = Boolean($('#auth-form').dataset.busy) ||
    (challengeApplies && (!authChallenge?.configured || !authConfig || (authConfig.turnstile.enabled && !authChallenge.token)));
}

function authChallengeStatus(message: string, retry = false) {
  updateAuthSubmit();
  const status = document.querySelector<HTMLElement>('#auth-turnstile-status');
  if (status) status.textContent = message;
  const retryButton = document.querySelector<HTMLElement>('#auth-turnstile-retry');
  if (retryButton) retryButton.hidden = !retry;
}

function clearAuthChallenge() {
  const challenge = authChallenge;
  authChallenge = undefined;
  if (challenge?.widgetId !== undefined) challenge.api?.remove(challenge.widgetId);
  const section = document.querySelector<HTMLElement>('#auth-turnstile');
  if (section) section.hidden = true;
  authChallengeStatus('');
}

function resetAuthChallenge(message: string) {
  const challenge = authChallenge;
  if (!challenge?.api || challenge.widgetId === undefined) return;
  challenge.token = '';
  authChallengeStatus(message);
  try { challenge.api.reset(challenge.widgetId); }
  catch { authChallengeStatus('无法重试人机验证，请重新加载验证。', true); }
}

async function mountAuthChallenge(action: AuthChallengeAction) {
  clearAuthChallenge();
  const challenge: AuthChallenge = { configured: false, token: '' };
  authChallenge = challenge;
  try {
    const config = await loadAuthConfig(true);
    if (authChallenge !== challenge) return;
    challenge.configured = true;
    if (!config.turnstile.enabled) { updateAuthSubmit(); return; }
    $('#auth-turnstile').hidden = false;
    authChallengeStatus('正在加载人机验证…');
    const turnstile = await loadTurnstile();
    if (authChallenge !== challenge) return;
    challenge.api = turnstile;
    challenge.widgetId = turnstile.render($('#auth-turnstile-widget'), {
      sitekey: config.turnstile.site_key, action, size: 'flexible', retry: 'never',
      'refresh-expired': 'manual', 'refresh-timeout': 'manual', 'response-field': false,
      callback: (token) => {
        if (authChallenge !== challenge) return;
        challenge.token = token;
        authChallengeStatus('');
        const status = $('#auth-status');
        if (status.textContent === '请先完成人机验证。') feedback(status, '');
      },
      'expired-callback': () => {
        if (authChallenge !== challenge) return;
        challenge.token = '';
        if (!$('#auth-form').dataset.busy) resetAuthChallenge('验证已过期，正在重新验证…');
      },
      'timeout-callback': () => {
        if (authChallenge !== challenge) return;
        challenge.token = '';
        authChallengeStatus('人机验证超时，请重试。', true);
      },
      'error-callback': () => {
        if (authChallenge === challenge) {
          challenge.token = '';
          authChallengeStatus('人机验证失败，请重试。', true);
        }
        return true;
      },
    });
    if (!challenge.token && $('#auth-turnstile-retry').hidden) authChallengeStatus('');
  } catch (error) {
    if (authChallenge !== challenge) return;
    $('#auth-turnstile').hidden = false;
    authChallengeStatus(challenge.configured ? errorMessage(error) : '无法读取登录和注册设置，请重试。', true);
  }
}

function mountAuthForm(mode: AuthMode) {
  const previousEmail = document.querySelector<HTMLInputElement>('#auth-email')?.value ?? '';
  const template = document.querySelector<HTMLTemplateElement>(`#auth-form-${mode}`);
  const next = template?.content.firstElementChild?.cloneNode(true);
  if (!(next instanceof HTMLFormElement)) throw new Error(`页面缺少表单模板：#auth-form-${mode}`);
  $('#auth-form').replaceWith(next);
  if ((mode === 'forgot' || mode === 'reset') && previousEmail) {
    const emailInput = next.querySelector<HTMLInputElement>('#auth-email');
    if (emailInput) emailInput.value = previousEmail;
  }
}

function setAuthMode(mode: AuthMode, message = '') {
  clearAuthChallenge();
  authMode = mode;
  mountAuthForm(mode);
  $('#auth-title').textContent = { login: '欢迎回来', register: '创建你的账号', forgot: '找回密码', reset: '设置新密码' }[mode];
  const intro = {
    login: '', register: '',
    forgot: '通过已绑定的邮箱接收找回验证码。', reset: '输入邮箱验证码，为账号设置新密码。',
  }[mode];
  $('#auth-intro').textContent = intro;
  $('#auth-intro').hidden = !intro;
  $('#auth-switch').textContent = mode === 'login' ? '创建账号' : '返回登录';
  updateRegistrationAvailability();
  $('#auth-forgot').hidden = mode !== 'login';
  $('#auth-reset').hidden = mode !== 'forgot';
  feedback($('#auth-status'), message);
  if (mode === 'login' || mode === 'register') void mountAuthChallenge(mode);
  else updateAuthSubmit();
}
function signedOut(message = '', announce = false) {
  if (announce && currentSessionId) librarySessionUpdates?.postMessage({ signedOut: currentSessionId });
  library.setSession();
  if (deleteDialog.open) deleteDialog.close();
  clearStoredDrafts();
  currentUser = null;
  currentSessionId = undefined;
  ++authEpoch;
  clearChatVerification();
  renderTokenUsage(undefined, '正在读取…');
  for (const flight of pending.values()) flight.controller.abort();
  for (const timer of polling.values()) clearTimeout(timer);
  attachmentDrafts.clearAll();
  polling.clear(); pending.clear(); pendingSends.clear(); pendingReplyActions.clear(); drafts.clear(); failures.clear(); notices.clear();
  selectingBranches.clear(); conversationErrors.clear(); activeTurnByConversation.clear(); conversationLoad = null;
  renamingTarget = null; renameSaving = false;
  creatingConversation = null; createError = '';
  conversations = []; activeId = null; models = []; defaultModel = null; defaultReasoningEffort = undefined;
  prompt.value = ''; formError = ''; historyError = ''; modelError = '';
  closeAccount(false);
  $('#password-form').reset(); $('#email-form').reset(); $('#email-verify-form').reset();
  clearTimeout(emailVerificationTimer); emailVerifiedUntil = 0;
  shell.hidden = true; $('#auth-screen').hidden = false;
  openAuthModal('login', message);
  render();
}
async function startSession({ user, session_id }: AuthenticatedSession, announce = false) {
  recoverSession = false;
  closeAuthModal();
  if (isLibraryShareLocation()) {
    if (announce) librarySessionUpdates?.postMessage({ signedIn: session_id });
    location.reload();
    return;
  }
  clearChatVerification();
  if (currentSessionId !== session_id) { drafts.clear(); attachmentDrafts.clearAll(); }
  clearStoredDrafts(session_id);
  currentUser = user;
  currentSessionId = session_id;
  library.setSession(session_id);
  if (announce) librarySessionUpdates?.postMessage({ signedIn: session_id });
  const epoch = ++authEpoch;
  const initialId = conversationIdFromUrl();
  activeId = initialId;
  prompt.value = drafts.get(initialId) ?? '';
  $('#auth-form').reset();
  $('#auth-screen').hidden = true;
  shell.hidden = true;
  updateAccountUser(user);
  await enterChat(epoch);
}

librarySessionUpdates?.addEventListener('message', ({ data }) => {
  if (!currentSessionId || shell.hidden || !library.hasActivity()) return;
  if ((data?.signedIn && data.signedIn !== currentSessionId) || data?.signedOut === currentSessionId) {
    signedOut('登录会话已变化，请刷新页面以使用当前账号。');
  }
});

async function enterChat(epoch: number) {
  try { await checkChatCredential(); }
  catch { return; }
  if (epoch !== authEpoch) return;
  chatEntry.hidden = true;
  $('#chat-verification-inline').append(chatTurnstile);
  shell.hidden = false;
  const initialId = conversationIdFromUrl();
  if (activeId !== initialId || initialId === null) {
    activeId = initialId;
    prompt.value = initialId === null ? readDraft(null) : drafts.get(initialId) ?? '';
  }
  render();
  resizePrompt();
  await Promise.all([refreshTokenUsage(), loadModels(), loadHistory().then(() => {
    if (epoch === authEpoch && initialId && activeId === initialId && !currentConversation()?.loaded && !conversationLoad) {
      return switchConversation(initialId, true);
    }
  })]);
}
async function loadHistory(more = false) {
  if (!currentUser) return;
  try {
    let query: '' | `?${string}` = '';
    if (more && nextHistory) query = `?before_updated_at=${nextHistory.before_updated_at}&before_id=${nextHistory.before_id}`;
    const data = await api(`/api/conversations${query}`);
    const existing = new Set(conversations.map((item) => item.id));
    conversations.push(...data.items.filter((item) => !existing.has(item.id))
      .map((item) => ({ ...item, messages: [], loaded: false })));
    nextHistory = data.next;
    $('#more-history').hidden = !nextHistory;
    historyError = '';
    render();
  } catch (error) { if (currentUser && errorCode(error) !== 'session_changed') { historyError = error instanceof TypeError ? '无法连接服务，请稍后重试。' : errorMessage(error); render(); } }
}
async function refreshRecentOrder() {
  try {
    const { items } = await api('/api/conversations?limit=100');
    const updatedTimes = new Map(items.map((item) => [item.id, item.updated_at]));
    let changed = false;
    for (const conversation of conversations) {
      const updated = updatedTimes.get(conversation.id);
      if (updated !== undefined && updated > conversation.updated_at) {
        conversation.updated_at = updated;
        changed = true;
      }
    }
    if (changed) renderList();
  } catch { /* The next history read can restore the order. */ }
}

async function refreshConversation(conversation: Conversation) {
  const refresh = {};
  latestRefresh.set(conversation, refresh);
  try {
    const data = await api(`/api/conversation?id=${conversation.id}`);
    if (latestRefresh.get(conversation) === refresh && conversations.includes(conversation)) {
      applyConversation(conversation, data);
      return true;
    }
  } catch (error) {
    if (latestRefresh.get(conversation) === refresh && conversations.includes(conversation)) throw error;
  }
}

function updateConversationMessages(conversation: Conversation, messages: Message[]) {
  const previous = new Map(conversation.messages.map((message) => [message.id, message]));
  conversation.messages = messages.map((message) => {
    const existing = message.id && previous.get(message.id);
    const keys = Object.keys(message) as (keyof Message)[];
    if (!existing || Object.keys(existing).length !== keys.length) return message;
    // 刷新历史时保留内容相同的节点，避免清除用户选中的文字。
    const unchanged = keys.every((key) =>
      key === 'versions' ? JSON.stringify(message.versions) === JSON.stringify(existing.versions)
        : message[key] === existing[key]);
    return unchanged ? existing : message;
  });
}

function isReasoningEffort(value: unknown): value is ReasoningEffort {
  return value === 'high' || value === 'max';
}

function latestAssistantModel(messages: readonly Message[]) {
  for (let i = messages.length - 1; i >= 0; --i) {
    const message = messages[i];
    if (message?.role === 'assistant' && message.provider && message.model) {
      return {
        provider: message.provider,
        model: message.model,
        reasoningEffort: isReasoningEffort(message.reasoning_effort) ? message.reasoning_effort : undefined,
      };
    }
  }
  return undefined;
}

function applyConversation(conversation: Conversation, data: GetResponses[`/api/conversation?${string}`], forceModel = false) {
  conversationErrors.delete(conversation.id);
  if (!conversation.loaded) {
    const draft = readDraft(conversation.id);
    if (draft) {
      drafts.set(conversation.id, draft);
      if (activeId === conversation.id) {
        prompt.value = draft;
        resizePrompt();
      }
    }
  }
  const updated = conversation.updated_at !== data.conversation.updated_at;
  Object.assign(conversation, data.conversation, { loaded: true });
  if (updated) renderList();
  updateConversationMessages(conversation, data.messages);
  if (forceModel || !conversation.modelManual) {
    conversation.modelManual = false;
    const latest = latestAssistantModel(data.messages);
    conversation.provider = latest?.provider;
    conversation.model = latest?.model;
    conversation.reasoningEffort = latest?.reasoningEffort;
  }
  const action = pendingReplyActions.get(conversation.id);
  if (action && 'answerId' in action && !pending.has(conversation.id) && !isGenerating(conversation)
    && !matchingPendingReplyAction(conversation)) {
    pendingReplyActions.delete(conversation.id);
  }
  failures.delete(conversation.id);
  scheduleConversationPoll(conversation);
}

function isGenerating(conversation: Conversation | undefined) {
  return Boolean(conversation?.active_message_id) || conversation?.messages.at(-1)?.state === 'generating';
}

function recordConversationError(conversationId: string, error: unknown) {
  conversationErrors.set(conversationId, error instanceof TypeError ? '无法连接服务，请稍后重试。' : errorMessage(error));
}

function isRetryableConversationError(error: unknown) {
  return error instanceof TypeError || (error instanceof ApiError
    && (!error.status || error.status >= 500 || error.status === 429));
}

function scheduleConversationPoll(conversation: Conversation, delay = 1000) {
  const { id } = conversation;
  if (polling.has(id) || pending.has(id) || !isGenerating(conversation)) return;
  polling.set(id, window.setTimeout(async () => {
    polling.delete(id);
    if (!currentUser || !conversations.includes(conversation) || pending.has(id) || !isGenerating(conversation)) return;
    if (conversationLoad?.id === id) return;
    try {
      await refreshConversation(conversation);
      if (!isGenerating(conversation)) void refreshTokenUsage();
    } catch (error) {
      if (!currentUser || !conversations.includes(conversation) || errorCode(error) === 'session_changed') return;
      recordConversationError(id, error);
      if (isRetryableConversationError(error)) scheduleConversationPoll(conversation, 2000);
    }
    if (activeId === id && conversations.includes(conversation)) renderReplyProgress();
  }, delay));
}
async function withForm(form: HTMLFormElement, target: HTMLElement, action: () => Promise<void>) {
  const owner = form.closest<HTMLElement>('#account-page') || form;
  const controls = [...owner.querySelectorAll<HTMLInputElement | HTMLButtonElement>('input, button')];
  if (form.id === 'auth-form') controls.push(...document.querySelectorAll<HTMLButtonElement>('.auth-links button'));
  if (owner.dataset.busy) return;
  owner.dataset.busy = 'true';
  controls.forEach((element) => { element.disabled = true; });
  feedback(target, '正在处理…');
  let reauthenticate = false;
  try { await action(); }
  catch (error) {
    if (errorCode(error) === 'reauthentication_required' && owner.id === 'account-page') {
      showAccountView('email', false); reauthenticate = true;
    }
    if (errorCode(error) !== 'session_changed') {
      const statusTarget = target.isConnected ? target : form.id === 'auth-form' ? $('#auth-status') : target;
      feedback(statusTarget, error instanceof TypeError ? '无法连接服务，请稍后重试。' : errorMessage(error));
    }
  }
  finally {
    delete owner.dataset.busy; controls.forEach((element) => { element.disabled = false; });
    if (form.id === 'auth-form') updateAuthSubmit();
    if (reauthenticate) focusAccountView('email');
  }
}
async function reconcileAuthAttempt(error: unknown, registeredUsername?: string) {
  let session: AuthenticatedSession | undefined;
  recoverSession = false;
  try {
    session = await api('/api/auth/me');
  } catch (lookupError) {
    recoverSession = errorCode(lookupError) === 'unauthenticated';
    if (!recoverSession && !registeredUsername) throw lookupError;
  }
  if (session && (!registeredUsername || session.user.username === registeredUsername.toLowerCase())) {
    await startSession(session, true);
    return;
  }
  if (registeredUsername) {
    setAuthMode('login', '账号已创建，请登录。');
    $('#auth-identifier').value = registeredUsername;
    return;
  }
  const message = errorCode(error) === 'session_changed' ? '登录会话已变化，请重试。' : '操作结果尚未确认，请重试。';
  feedback($('#auth-status'), message);
}

function shouldReconcileAuthAttempt(error: unknown) {
  return error instanceof TypeError || ['session_changed', 'outcome_unknown', 'registration_session_outcome_unknown'].includes(errorCode(error) ?? '');
}

function authInputValue(form: HTMLFormElement, id: string): string {
  return form.querySelector<HTMLInputElement>(`#${id}`)?.value ?? '';
}

authDialog.addEventListener('submit', async (event) => {
  const form = event.target;
  if (!(form instanceof HTMLFormElement) || form.id !== 'auth-form') return;
  event.preventDefault();
  if (form.dataset.busy) return;
  const mode = authMode;
  const password = authInputValue(form, 'auth-password');
  if (['register', 'reset'].includes(mode) && password !== authInputValue(form, 'auth-confirm')) {
    feedback($('#auth-status'), '两次输入的密码不一致。');
    return;
  }
  const identifier = authInputValue(form, 'auth-identifier').trim();
  const username = authInputValue(form, 'auth-username').trim();
  const email = authInputValue(form, 'auth-email').trim();
  const code = authInputValue(form, 'auth-code').trim();
  const token = authChallenge?.token;
  const verification = { ...(token ? { turnstile_token: token } : {}), ...(recoverSession ? { recover_session: true } : {}) };
  if (mode === 'login' || mode === 'register') {
    if (!authConfig || !authChallenge?.configured) { feedback($('#auth-status'), '请先读取登录和注册设置。'); return; }
    if (authConfig.turnstile.enabled && !token) { feedback($('#auth-status'), '请先完成人机验证。'); return; }
    if (authChallenge) authChallenge.token = '';
  }
  await withForm(form, $('#auth-status'), async () => {
    if (mode === 'forgot') {
      const data = await api('/api/auth/password/forgot', { email });
      setAuthMode('reset', data.message);
      return;
    }
    if (mode === 'reset') {
      await api('/api/auth/password/reset', { email, code, new_password: password });
      setAuthMode('login', '密码已重置，请使用新密码登录。');
      return;
    }
    if (mode === 'login') {
      let session: AuthenticatedSession;
      try { session = await api('/api/auth/login', { identifier, password, ...verification }); }
      catch (error) {
        if (!shouldReconcileAuthAttempt(error)) throw error;
        await reconcileAuthAttempt(error);
        return;
      }
      await startSession(session, true);
      return;
    }
    let registration: Registration;
    try {
      registration = await api('/api/auth/register', { username, password,
        ...(email ? { email } : {}), ...verification });
    } catch (error) {
      const failure = errorCode(error);
      if (failure === 'registration_session_failed') {
        setAuthMode('login', errorMessage(error));
        $('#auth-identifier').value = username;
        return;
      }
      if (shouldReconcileAuthAttempt(error)) {
        await reconcileAuthAttempt(error, failure === 'session_changed' || failure === 'registration_session_outcome_unknown' ? username : undefined);
        return;
      }
      if (failure === 'registration_closed' && authConfig) {
        authConfig.registration_enabled = false;
        setAuthMode('login');
      }
      throw error;
    }
    await startSession(registration, true);
    if (email) {
      openAccount('email');
      formInput($('#email-form'), 'email').value = email;
      feedback($('#account-status'), registration.email_delivery === 'sent' ? '账号已创建，验证码已发送。请先验证当前密码，再填写邮箱验证码。' : '账号已创建。请先验证当前密码，再发送邮箱验证码。', registration.email_delivery === 'sent');
    }
  });
  if ((mode === 'login' || mode === 'register') && mode === authMode && !currentUser) void mountAuthChallenge(mode);
});
function openAuthModal(mode: AuthMode, message = '') {
  const closed = authConfig?.registration_enabled === false;
  const resolved: AuthMode = mode === 'register' && closed ? 'login' : mode;
  setAuthMode(resolved, message);
  if (!authDialog.open) authDialog.showModal();
  const focusId = resolved === 'register' ? '#auth-username'
    : (resolved === 'forgot' || resolved === 'reset') ? '#auth-email' : '#auth-identifier';
  document.querySelector<HTMLInputElement>(focusId)?.focus();
}

function closeAuthModal() {
  clearAuthChallenge();
  if (authDialog.open) authDialog.close();
}

$('#auth-switch').addEventListener('click', () => setAuthMode(authMode === 'login' ? 'register' : 'login'));
$('#landing-login').addEventListener('click', () => openAuthModal('login'));
$('#landing-cta').addEventListener('click', () => openAuthModal(authConfig?.registration_enabled === false ? 'login' : 'register'));
$('#auth-close').addEventListener('click', closeAuthModal);
authDialog.addEventListener('click', (event) => { if (event.target === authDialog) closeAuthModal(); });
authDialog.addEventListener('cancel', (event) => {
  event.preventDefault();
  closeAuthModal();
});
authDialog.addEventListener('click', (event) => {
  if ((event.target as Element | null)?.closest('#auth-turnstile-retry') && (authMode === 'login' || authMode === 'register')) {
    void mountAuthChallenge(authMode);
  }
});
$('#auth-forgot').addEventListener('click', () => setAuthMode('forgot'));
$('#auth-reset').addEventListener('click', () => setAuthMode('reset'));
function deviceName(agent: string) {
  const browser = /Edg\//.test(agent) ? 'Edge' : /OPR\//.test(agent) ? 'Opera' : /Firefox\/|FxiOS\//.test(agent) ? 'Firefox'
    : /Chrome\/|CriOS\//.test(agent) ? 'Chrome' : /Safari\//.test(agent) ? 'Safari' : '未知浏览器';
  const system = /iPhone|iPad|iPod/.test(agent) ? 'iOS' : /Android/.test(agent) ? 'Android'
    : /Windows/.test(agent) ? 'Windows' : /Macintosh|Mac OS X/.test(agent) ? 'macOS' : /Linux/.test(agent) ? 'Linux' : '未知系统';
  return `${browser} (${system})`;
}
function closeDeviceMenus() {
  for (const menu of document.querySelectorAll<HTMLElement>('.device-menu:popover-open')) menu.hidePopover();
}
function renderDevices() {
  closeDeviceMenus();
  const list = $('#device-list');
  list.replaceChildren();
  const items = [...deviceSessions].sort((a, b) => Number(b.current) - Number(a.current) || b.last_active_at - a.last_active_at);
  for (const device of items) {
    const row = document.createElement('tr'); row.className = `device-row${device.current ? ' is-current' : ''}`;
    const details = document.createElement('td'); details.className = 'device-details';
    const name = document.createElement('div'); name.className = 'device-name';
    const label = document.createElement('span'); label.className = 'device-label'; label.textContent = deviceName(device.user_agent); label.title = label.textContent;
    name.append(label);
    if (device.current) {
      const badge = document.createElement('span'); badge.className = 'current-device'; badge.textContent = '当前设备'; name.append(badge);
    }
    details.append(name);
    const times = ([['登录时间', device.created_at], ['最近活动', device.last_active_at]] as const).map(([title, value]) => {
      const cell = document.createElement('td'); cell.className = 'device-time'; cell.dataset.label = title;
      const time = document.createElement('time'); time.dateTime = new Date(value).toISOString();
      time.textContent = new Date(value).toLocaleString('zh-CN', { year: 'numeric', month: '2-digit', day: '2-digit', hour: '2-digit', minute: '2-digit', hour12: false });
      cell.append(time); return cell;
    });
    const actions = document.createElement('td'); actions.className = 'device-actions';
    const menu = document.createElement('div'); menu.className = 'device-menu'; menu.popover = 'auto'; menu.id = `device-menu-${device.id}`;
    const trigger = document.createElement('button'); trigger.type = 'button'; trigger.className = 'icon-button device-menu-trigger'; trigger.textContent = '⋯';
    trigger.setAttribute('aria-label', `管理${device.current ? '当前设备' : deviceName(device.user_agent)}`);
    trigger.setAttribute('aria-expanded', 'false'); trigger.setAttribute('aria-controls', menu.id); trigger.popoverTargetElement = menu;
    menu.addEventListener('toggle', () => {
      trigger.setAttribute('aria-expanded', String(menu.matches(':popover-open')));
    });
    menu.addEventListener('beforetoggle', (event) => {
      if ((event as ToggleEvent).newState !== 'open') return;
      const rect = trigger.getBoundingClientRect();
      const above = innerHeight - rect.bottom < 80;
      menu.style.right = `${Math.max(8, innerWidth - rect.right)}px`;
      menu.style.top = above ? 'auto' : `${rect.bottom + 6}px`;
      menu.style.bottom = above ? `${innerHeight - rect.top + 6}px` : 'auto';
    });
    const button = document.createElement('button'); button.type = 'button'; button.textContent = '退出登录';
    button.setAttribute('aria-label', `退出${device.current ? '当前设备' : deviceName(device.user_agent)}`);
    button.addEventListener('click', () => {
      menu.hidePopover();
      selectedDevice = device;
      $('#logout-device-description').textContent = device.current ? '退出当前设备后，需要重新登录。其他设备保持登录。' : `退出 ${deviceName(device.user_agent)} 后，该设备需要重新登录。`;
      showAccountView('logout-device');
    });
    menu.append(button); actions.append(trigger, menu);
    row.append(details, ...times, actions); list.append(row);
  }
}
async function loadDevices(more = false) {
  if (!currentUser || accountView !== 'devices' || devicesLoading) return;
  devicesLoading = true;
  const version = accountViewVersion;
  $('#devices-more').disabled = true;
  feedback($('#devices-status'), '正在加载已登录设备…');
  try {
    const page = await api(`/api/auth/sessions?cursor=${more ? devicesCursor : '0'}`);
    if (version !== accountViewVersion) return;
    const existing = new Map((more ? deviceSessions : []).map(item => [item.id, item]));
    for (const device of page.items) existing.set(device.id, device);
    deviceSessions = [...existing.values()];
    devicesCursor = page.next_cursor;
    renderDevices();
    feedback($('#devices-status'), deviceSessions.length ? '' : '暂无已登录设备。');
    $('#devices-more').hidden = devicesCursor === '0';
    $('#devices-more').textContent = '加载更多';
  } catch (error) {
    if (version !== accountViewVersion) return;
    feedback($('#devices-status'), error instanceof TypeError ? '无法加载设备，请重试。' : errorMessage(error));
    $('#devices-more').hidden = false;
    $('#devices-more').textContent = '重试';
  } finally {
    if (version === accountViewVersion) { devicesLoading = false; $('#devices-more').disabled = false; }
  }
}
function isAccountView(view: string | undefined): view is AccountView {
  return view !== undefined && ['home', 'username', 'password', 'email', 'email-edit', 'devices', 'logout-all', 'logout-device'].includes(view);
}
function focusAccountView(view: AccountView) {
  const target = view === 'username' ? $('#username-form input') : view === 'password' ? $('#password-form input') : view === 'email' ? $('#email-verify-form input') : view === 'email-edit' ? $('#email-form input')
    : view === 'logout-all' ? $('#cancel-logout-all') : view === 'logout-device' ? $('#cancel-logout-device') : $('#account-title');
  target.focus({ preventScroll: true });
}
function showAccountView(view: AccountView, focus = true) {
  closeDeviceMenus();
  const titles = { home: '账号设置', username: '修改用户名', password: '修改密码', email: '验证当前密码', 'email-edit': '邮箱', devices: '已登录设备', 'logout-all': '退出全部设备', 'logout-device': '退出设备' };
  if (!titles[view]) return;
  if (view === 'email-edit' && Date.now() >= emailVerifiedUntil) view = 'email';
  const continuingEmail = ['email', 'email-edit'].includes(accountView) && ['email', 'email-edit'].includes(view);
  clearTimeout(emailVerificationTimer);
  if (view !== 'email-edit') emailVerifiedUntil = 0;
  $('#email-verify-form').reset();
  if (view === 'logout-all') logoutAllReturnView = accountView === 'devices' ? 'devices' : 'home';
  accountView = view;
  $('#account-page').dataset.view = view;
  $('#devices-logout-all').hidden = view !== 'devices';
  ++accountViewVersion; devicesLoading = false;
  $('#password-form').reset();
  $('#username-form').reset();
  if (currentUser) formInput($('#username-form'), 'username').value = currentUser.username;
  if (!continuingEmail) $('#email-form').reset();
  for (const panel of document.querySelectorAll<HTMLElement>('[data-account-panel]')) panel.hidden = panel.dataset.accountPanel !== view;
  $('#account-title').textContent = titles[view];
  $('#account-back').hidden = view === 'home';
  feedback($('#account-status'), '');
  $('#account-page').scrollTop = 0;
  if (view === 'devices') {
    deviceSessions = []; devicesCursor = '0'; $('#device-list').replaceChildren(); $('#devices-more').hidden = true;
    loadDevices();
  }
  if (view === 'email-edit') emailVerificationTimer = window.setTimeout(() => {
    showAccountView('email');
    feedback($('#account-status'), '身份验证已过期，请重新验证密码。');
  }, Math.max(0, emailVerifiedUntil - Date.now()));
  if (focus) focusAccountView(view);
}
function updateAccountUser(user: User) {
  currentUser = user;
  $('#account-name').textContent = user.username;
  $('#account-avatar').textContent = user.username.charAt(0).toUpperCase();
  $('#open-account').setAttribute('aria-label', `${user.username}，账号菜单`);
  $('#username-overview').textContent = user.username;
  $('#email-overview').textContent = user.email || '尚未绑定';
  $('#email-overview').title = user.email || '';
  $('#email-summary').textContent = user.email ? `已绑定 ${user.email}` : '绑定后可用邮箱登录和找回密码。';
  $('#email-address-label').textContent = user.email ? '新邮箱' : '邮箱地址';
  $('#email-unbind').hidden = !user.email;
}
function closeAccountMenu() {
  if ($('#account-menu').matches(':popover-open')) $('#account-menu').hidePopover();
}
function openAccount(view: AccountView = 'home') {
  if (!currentUser || $('#account-page').dataset.busy) return;
  closeLibrary(false);
  renamingTarget = null;
  closeAccountMenu();
  updateAccountUser(currentUser);
  closeSidebar();
  workspace.hidden = true;
  $('#account-page').hidden = false;
  showAccountView(view);
}
function closeAccount(focus = true) {
  closeAccountMenu();
  $('#account-page').hidden = true;
  workspace.hidden = false;
  showAccountView('home', false);
  deviceSessions = []; selectedDevice = null; $('#device-list').replaceChildren();
  if (focus) (prompt.disabled ? $('#open-sidebar') : prompt).focus({ preventScroll: true });
}
$('#account-menu').addEventListener('beforetoggle', (event) => {
  if ((event as ToggleEvent).newState !== 'open') return;
  const trigger = $('#open-account');
  const rect = trigger.getBoundingClientRect();
  const footer = trigger.closest('.sidebar-account')?.getBoundingClientRect();
  const topEdge = footer ? Math.min(rect.top, footer.top) : rect.top;
  const menu = $('#account-menu');
  const width = Math.min(rect.width, innerWidth - 16);
  const left = Math.min(Math.max(8, rect.left), innerWidth - width - 8);
  menu.style.left = `${left}px`;
  menu.style.bottom = `${innerHeight - topEdge + 6}px`;
  menu.style.width = `${width}px`;
  menu.style.maxHeight = `${Math.max(100, topEdge - 16)}px`;
  void refreshTokenUsage();
});
$('#account-menu').addEventListener('toggle', () => {
  $('#open-account').setAttribute('aria-expanded', String($('#account-menu').matches(':popover-open')));
});
$('#account-menu').addEventListener('keydown', (event) => {
  if (!['ArrowDown', 'ArrowUp', 'Home', 'End'].includes(event.key)) return;
  event.preventDefault();
  const buttons = [...$('#account-menu').querySelectorAll('button')];
  const index = buttons.findIndex(button => button === document.activeElement);
  const next = event.key === 'Home' ? 0 : event.key === 'End' ? buttons.length - 1
    : (index + (event.key === 'ArrowDown' ? 1 : -1) + buttons.length) % buttons.length;
  buttons[next]?.focus();
});
for (const button of document.querySelectorAll<HTMLButtonElement>('[data-account-view]')) {
  button.addEventListener('click', () => {
    if (!isAccountView(button.dataset.accountView)) return;
    if (button.closest('#account-menu')) openAccount(button.dataset.accountView);
    else showAccountView(button.dataset.accountView);
  });
}
$('#devices-more').addEventListener('click', () => loadDevices(true));
$('#account-page').addEventListener('scroll', closeDeviceMenus);
window.addEventListener('resize', () => { closeDeviceMenus(); closeAccountMenu(); });
$('#account-back').addEventListener('click', () => showAccountView(accountView === 'logout-device' ? 'devices' : accountView === 'email-edit' ? 'email' : accountView === 'logout-all' ? logoutAllReturnView : 'home'));
$('#cancel-logout-all').addEventListener('click', () => showAccountView(logoutAllReturnView));
$('#cancel-logout-device').addEventListener('click', () => showAccountView('devices'));
$('#close-account').addEventListener('click', () => closeAccount());
document.addEventListener('keydown', (event) => {
  if (event.key === 'Escape' && !$('#account-page').hidden && !$('#account-page').dataset.busy && !document.querySelector(':popover-open')) closeAccount();
});
async function logout() {
  openAccount();
  await withForm($('#logout-all-form'), $('#account-status'), async () => { await api('/api/auth/logout', {}); signedOut('已退出当前设备。', true); });
}
$('#logout').addEventListener('click', logout);
$('#menu-logout').addEventListener('click', logout);
$('#username-form').addEventListener('submit', async (event) => {
  event.preventDefault();
  const form = $('#username-form');
  const username = formInput(form, 'username').value.trim();
  await withForm(form, $('#account-status'), async () => {
    const data = await api('/api/auth/username', { username });
    updateAccountUser(data.user);
    formInput(form, 'username').value = data.user.username;
    feedback($('#account-status'), '用户名已更新，下次登录请使用新用户名。', true);
  });
});
$('#logout-all-form').addEventListener('submit', async (event) => {
  event.preventDefault();
  await withForm($('#logout-all-form'), $('#account-status'), async () => {
    await api('/api/auth/logout/all', {});
    signedOut('已退出全部设备，请重新登录。', true);
  });
});
$('#logout-device-form').addEventListener('submit', async (event) => {
  event.preventDefault();
  const device = selectedDevice;
  if (!device) return;
  await withForm($('#logout-device-form'), $('#account-status'), async () => {
    await api('/api/auth/sessions/revoke', { session_id: device.id });
    if (device.current) signedOut('已退出当前设备。', true);
    else { showAccountView('devices'); feedback($('#account-status'), '已退出该设备。', true); }
  });
});
$('#password-form').addEventListener('submit', async (event) => {
  event.preventDefault();
  const form = $('#password-form');
  const values = { old_password: formInput(form, 'old_password').value, new_password: formInput(form, 'new_password').value, confirm: formInput(form, 'confirm').value };
  if (values.new_password !== values.confirm) { feedback($('#account-status'), '两次输入的密码不一致。'); return; }
  await withForm(form, $('#account-status'), async () => {
    await api('/api/auth/password', { old_password: values.old_password, new_password: values.new_password });
    signedOut('密码已更新，请重新登录。', true);
  });
});
$('#email-verify-form').addEventListener('submit', async (event) => {
  event.preventDefault();
  const form = $('#email-verify-form');
  const password = formInput(form, 'password').value;
  let verified = false;
  await withForm(form, $('#account-status'), async () => {
    const result = await api('/api/auth/password/verify', { password });
    emailVerifiedUntil = Date.now() + result.expires_in * 1000;
    showAccountView('email-edit', false);
    verified = true;
  });
  if (verified && accountView === 'email-edit') focusAccountView('email-edit');
});
function requireEmailVerification() {
  if (Date.now() < emailVerifiedUntil) return true;
  showAccountView('email');
  feedback($('#account-status'), '身份验证已过期，请重新验证密码。');
  return false;
}
$('#email-send').addEventListener('click', async () => {
  const form = $('#email-form');
  if (!requireEmailVerification() || !formInput(form, 'email').reportValidity()) return;
  await withForm(form, $('#account-status'), async () => {
    await api('/api/auth/email/code', { email: formInput(form, 'email').value });
    feedback($('#account-status'), '验证码已发送，请查收邮件。', true);
  });
});
$('#email-form').addEventListener('submit', async (event) => {
  event.preventDefault();
  if (!requireEmailVerification()) return;
  const form = $('#email-form');
  const body = { email: formInput(form, 'email').value, code: formInput(form, 'code').value };
  await withForm(form, $('#account-status'), async () => {
    const data = await api('/api/auth/email/bind', body);
    updateAccountUser(data.user); showAccountView('home', false); feedback($('#account-status'), '邮箱已验证并绑定。', true);
  });
});
$('#email-unbind').addEventListener('click', async () => {
  if (!requireEmailVerification()) return;
  await withForm($('#email-form'), $('#account-status'), async () => {
    const data = await api('/api/auth/email/unbind', {});
    updateAccountUser(data.user); showAccountView('home', false); feedback($('#account-status'), '邮箱已解绑。', true);
  });
});
$('#more-history').addEventListener('click', () => loadHistory(true));
const renameForm = $<HTMLFormElement>('#rename-form');
const renameInput = $<HTMLInputElement>('#rename-input');
const conversationTitleEl = $('#conversation-title');
const titleEncoder = new TextEncoder();

const sidebarRenameForm = document.createElement('form');
sidebarRenameForm.className = 'sidebar-rename-form';
const sidebarRenameInput = document.createElement('input');
sidebarRenameInput.className = 'sidebar-rename-input';
sidebarRenameInput.name = 'title';
sidebarRenameInput.type = 'text';
sidebarRenameInput.maxLength = 256;
sidebarRenameInput.autocomplete = 'off';
sidebarRenameInput.setAttribute('aria-label', '对话标题');
sidebarRenameForm.append(sidebarRenameInput);

type RenameSource = 'topbar' | 'sidebar';
interface RenameState {
  id: string;
  source: RenameSource;
}
let renamingTarget: RenameState | null = null;
let renameSaving = false;

const sidebarRowViews = new WeakMap<Conversation, {
  row: HTMLDivElement;
  link: HTMLButtonElement;
  actions: HTMLDivElement;
  renameButton: HTMLButtonElement;
  removeButton: HTMLButtonElement;
}>();

function renameEditorControls(source: RenameSource) {
  return source === 'topbar'
    ? { form: renameForm, input: renameInput }
    : { form: sidebarRenameForm, input: sidebarRenameInput };
}

function syncRenameUi(conversation = currentConversation()) {
  const renamable = Boolean(conversation?.loaded);
  const topbarEditing = Boolean(renamable && renamingTarget?.source === 'topbar' && renamingTarget.id === conversation!.id);
  conversationTitleEl.hidden = topbarEditing;
  conversationTitleEl.dataset.renamable = String(renamable);
  conversationTitleEl.title = renamable ? '双击重命名对话' : '';
  renameForm.hidden = !topbarEditing;
  for (const controls of [renameEditorControls('topbar'), renameEditorControls('sidebar')]) {
    controls.input.disabled = renameSaving;
  }
}

function startRename(target: Conversation | undefined, source: RenameSource) {
  if (!target || renameSaving) return;
  if (source === 'topbar' && !target.loaded) return;
  renamingTarget = { id: target.id, source };
  const { input } = renameEditorControls(source);
  input.value = target.title;
  formError = '';
  render();
  input.focus({ preventScroll: true });
  input.select();
}

function cancelRename(restoreFocus = false) {
  if (!renamingTarget || renameSaving) return;
  const previous = renamingTarget;
  renamingTarget = null;
  formError = '';
  render();
  if (restoreFocus && previous.source === 'sidebar') {
    const conversation = conversations.find((item) => item.id === previous.id);
    const view = conversation ? sidebarRowViews.get(conversation) : undefined;
    view?.renameButton.focus({ preventScroll: true });
  }
}

async function submitRename(source: RenameSource, trigger: 'submit' | 'blur' = 'submit') {
  if (renameSaving || renamingTarget?.source !== source) return;
  const target = conversations.find((item) => item.id === renamingTarget!.id);
  if (!target) {
    cancelRename(false);
    return;
  }
  const { form, input } = renameEditorControls(source);
  const title = input.value.trim();
  if (!title) {
    if (trigger === 'blur') {
      cancelRename(false);
      return;
    }
    formError = '请输入对话标题。';
    updateComposer();
    input.focus({ preventScroll: true });
    return;
  }
  if (titleEncoder.encode(title).byteLength > 256) {
    formError = '对话标题须为 1–256 字节。';
    updateComposer();
    input.focus({ preventScroll: true });
    return;
  }
  if (title === target.title) {
    cancelRename(trigger === 'submit' && source === 'sidebar');
    return;
  }
  const epoch = authEpoch;
  renameSaving = true;
  formError = '';
  syncRenameUi();
  updateComposer();
  try {
    await api('/api/conversation/rename', { conversation_id: target.id, title });
    if (epoch !== authEpoch || !conversations.includes(target)) return;
    target.title = title;
    if (renamingTarget?.id === target.id && renamingTarget.source === source) {
      renamingTarget = null;
    }
    render();
    void refreshRecentOrder();
    if (trigger === 'submit' && source === 'sidebar') {
      sidebarRowViews.get(target)?.renameButton.focus({ preventScroll: true });
    }
  } catch (error) {
    if (epoch !== authEpoch || !conversations.includes(target)) return;
    formError = errorMessage(error);
    updateComposer();
  } finally {
    renameSaving = false;
    if (epoch === authEpoch) {
      syncRenameUi(currentConversation());
      if (renamingTarget?.source === source && !form.hidden && form.isConnected) {
        input.focus({ preventScroll: true });
        input.select();
      }
    }
  }
}

conversationTitleEl.addEventListener('dblclick', () => startRename(currentConversation(), 'topbar'));
renameForm.addEventListener('submit', (event) => { event.preventDefault(); void submitRename('topbar', 'submit'); });
sidebarRenameForm.addEventListener('submit', (event) => { event.preventDefault(); void submitRename('sidebar', 'submit'); });
renameInput.addEventListener('blur', () => { void submitRename('topbar', 'blur'); });
sidebarRenameInput.addEventListener('blur', () => { void submitRename('sidebar', 'blur'); });

function currentConversation() {
  return conversations.find((item) => item.id === activeId);
}

function makeId() {
  const bytes = new Uint32Array(2);
  crypto.getRandomValues(bytes);
  return `${Date.now().toString(36)}-${Array.from(bytes, value => value.toString(36)).join('')}`;
}

function closeSidebar() {
  closeAccountMenu();
  shell.classList.remove('sidebar-open');
  $('#sidebar-overlay').hidden = true;
  $('#sidebar').inert = window.innerWidth <= 720;
  setSidebarExpanded(!shell.classList.contains('sidebar-collapsed') && window.innerWidth > 720);
}

function setSidebarExpanded(expanded: boolean) {
  for (const selector of ['#open-sidebar', '#library-sidebar']) $(selector).setAttribute('aria-expanded', String(expanded));
}

function closeLibrary(focus = true) {
  if (!library.isOpen()) return;
  library.close();
  workspace.hidden = false;
  resizePrompt();
  render();
  if (focus) {
    const focusTarget = window.innerWidth <= 720 || shell.classList.contains('sidebar-collapsed') ? $('#open-sidebar') : $('#open-library');
    focusTarget.focus({ preventScroll: true });
  }
}

function conversationIdFromUrl() {
  return /^\/c\/(\d+)$/.exec(location.pathname)?.[1]
    || /^#conversation-(\d+)$/.exec(location.hash)?.[1] || null;
}

function updateConversationUrl(id: string | null, replace = false) {
  const path = id ? `/c/${id}` : '/';
  if (`${location.pathname}${location.search}${location.hash}` === path) return;
  if (replace) history.replaceState(null, '', path);
  else history.pushState(null, '', path);
}

function forgetConversation(id: string, message = '') {
  attachmentDrafts.clear(id);
  pending.get(id)?.controller.abort();
  pending.delete(id);
  pendingSends.delete(id);
  pendingReplyActions.delete(id);
  failures.delete(id);
  notices.delete(id);
  writeDraft(id, '');
  conversationErrors.delete(id);
  activeTurnByConversation.delete(id);
  clearTimeout(polling.get(id));
  polling.delete(id);
  conversations = conversations.filter((conversation) => conversation.id !== id);

  if (renamingTarget?.id === id) renamingTarget = null;
  if (activeId === id) {
    activeId = null;
    conversationLoad = null;
    updateConversationUrl(null, true);
    prompt.value = readDraft(null);
    formError = message;
  }
  render();
  resizePrompt();
}

async function switchConversation(id: string | null, replace = false) {
  closeLibrary(false);
  if (!$('#account-page').hidden) closeAccount(false);
  if (!activeId || currentConversation()?.loaded) writeDraft(activeId, prompt.value);
  if (activeId && activeId !== id && !pending.has(activeId)) {
    activeTurnByConversation.delete(activeId);
  }
  if (activeId !== id) renamingTarget = null;
  activeId = id;
  const load = id && !pending.has(id) ? { id } : null;
  conversationLoad = load;
  formError = '';
  prompt.value = id === null ? readDraft(null) : drafts.get(id) ?? '';
  updateConversationUrl(id, replace);
  closeSidebar();
  const hadLoadedMessages = Boolean(currentConversation()?.messages.length);
  render();
  resizePrompt();
  alignConversationView(id);
  if (load) {
    const conversation = currentConversation();
    try {
      if (conversation) await refreshConversation(conversation);
      else {
        const data = await api(`/api/conversation?id=${load.id}`);
        if (conversationLoad !== load) return;
        const existing = currentConversation();
        const target: Conversation = existing ?? { ...data.conversation, messages: [], loaded: false };
        if (!existing) conversations.push(target);
        applyConversation(target, data);
      }
    } catch (error) {
      if (conversationLoad !== load) return;
      if (error instanceof ApiError && error.status === 404) {
        forgetConversation(load.id, '对话不存在或已删除。');
        return;
      }
      if (currentUser && errorCode(error) !== 'session_changed') {
        recordConversationError(load.id, error);
        if (conversation && isRetryableConversationError(error)) scheduleConversationPoll(conversation, 2000);
      }
    }
    if (conversationLoad !== load) return;
    conversationLoad = null;
    const follow = !hadLoadedMessages || isNearEnd();
    render();
    if (follow) alignConversationView(id);
  }
  if (!prompt.disabled && (document.activeElement === document.body || document.activeElement === prompt)) {
    prompt.focus({ preventScroll: true });
  }
}

function newConversation() {
  ++newDraftVersion;
  attachmentDrafts.clear(null);
  writeDraft(null, '');
  createError = '';
  defaultModel = models[0] ?? null;
  defaultReasoningEffort = undefined;
  if (activeId === null) prompt.value = '';
  switchConversation(null);
}

function confirmTouchDeletion(title: string): Promise<boolean> {
  if (deleteDialog.open) return Promise.resolve(false);
  $('#delete-conversation-name').textContent = `「${title}」将被删除。`;
  deleteDialog.returnValue = '';
  deleteDialog.showModal();
  return new Promise((resolve) => {
    deleteDialog.addEventListener('close', () => resolve(deleteDialog.returnValue === 'delete'), { once: true });
  });
}

function renderList() {
  conversations.sort((left, right) =>
    right.updated_at - left.updated_at || right.id.length - left.id.length || right.id.localeCompare(left.id));
  const rows: HTMLElement[] = [];
  for (const conversation of conversations) {
    let view = sidebarRowViews.get(conversation);
    if (!view) {
      const row = document.createElement('div');
      const link = document.createElement('button');
      link.className = 'conversation-link';
      link.addEventListener('click', () => switchConversation(conversation.id));
      const actions = document.createElement('div');
      actions.className = 'conversation-actions';
      const renameButton = document.createElement('button');
      renameButton.type = 'button';
      renameButton.className = 'icon-button rename-conversation-item';
      renameButton.title = '重命名';
      renameButton.append(icon('edit'));
      renameButton.addEventListener('click', () => startRename(conversation, 'sidebar'));
      const removeButton = document.createElement('button');
      removeButton.type = 'button';
      removeButton.className = 'icon-button delete-conversation';
      removeButton.title = '删除对话';
      removeButton.append(icon('trash'));
      removeButton.addEventListener('click', async (event) => {
        const epoch = authEpoch;
        const touchClick = event instanceof PointerEvent && event.pointerType === 'touch';
        if ((touchClick || touchInput.matches) && !(await confirmTouchDeletion(conversation.title))) return;
        if (epoch !== authEpoch || !conversations.includes(conversation)) return;
        removeButton.disabled = true;
        try {
          await api('/api/conversation/delete', { conversation_id: conversation.id });
          forgetConversation(conversation.id);
        } catch (error) {
          if (epoch === authEpoch) {
            formError = errorMessage(error);
            updateComposer();
          }
        } finally {
          removeButton.disabled = false;
        }
      });
      actions.append(renameButton, removeButton);
      view = { row, link, actions, renameButton, removeButton };
      sidebarRowViews.set(conversation, view);
    }
    view.row.className = `conversation-item${conversation.id === activeId ? ' active' : ''}`;
    view.link.textContent = conversation.title;
    view.link.title = conversation.title;
    if (conversation.id === activeId) view.link.setAttribute('aria-current', 'page');
    else view.link.removeAttribute('aria-current');
    view.renameButton.setAttribute('aria-label', `重命名对话：${conversation.title}`);
    view.removeButton.setAttribute('aria-label', `删除对话：${conversation.title}`);
    const editingRow = renamingTarget?.source === 'sidebar' && renamingTarget.id === conversation.id;
    syncChildren(view.row, editingRow ? [sidebarRenameForm] : [view.link, view.actions]);
    rows.push(view.row);
  }
  syncChildren(list, rows);
  $('#history-empty').hidden = conversations.length > 0;
}

function renderContent(parent: HTMLElement, text: string) {
  if (window.ChatMarkdown) window.ChatMarkdown.renderInto(parent, text);
  else parent.textContent = text;
}

function setReasoningExpanded(conversation: Conversation | undefined, messageId: string | undefined, open: boolean) {
  if (!conversation || !messageId) return;
  let expanded = expandedReasoning.get(conversation);
  if (!expanded) {
    expanded = new Map();
    expandedReasoning.set(conversation, expanded);
  }
  expanded.set(messageId, open);
}

function isReasoningExpanded(conversation: Conversation | undefined, messageId: string | undefined, fallback: boolean) {
  const saved = conversation && messageId ? expandedReasoning.get(conversation)?.get(messageId) : undefined;
  return saved ?? fallback;
}

function syncChildren(parent: HTMLElement, desired: readonly HTMLElement[]) {
  const keep = new Set<Element>(desired);
  for (const child of Array.from(parent.children)) {
    if (!keep.has(child)) child.remove();
  }
  let next = parent.firstElementChild;
  for (const child of desired) {
    if (child !== next) parent.insertBefore(child, next);
    next = child.nextElementSibling;
  }
}

function createReasoningView(
  conversation: Conversation | undefined, messageId: string | undefined, openByDefault: boolean,
): ReasoningView {
  const details = document.createElement('details');
  details.className = 'thinking';
  details.open = isReasoningExpanded(conversation, messageId, openByDefault);
  if (details.open) setReasoningExpanded(conversation, messageId, true);
  const summary = document.createElement('summary');
  const title = document.createElement('span');
  title.className = 'thinking-title';
  summary.append(title, icon('chevron-down'));
  const content = document.createElement('div');
  content.className = 'message-content thinking-content';
  details.append(summary, content);
  const view: ReasoningView = { details, title, content, text: '', messageId };
  details.addEventListener('toggle', () => {
    if (!details.isConnected) return;
    setReasoningExpanded(conversation, view.messageId, details.open);
    if (details.open && details.dataset.state === 'thinking') scrollToEnd(content);
  });
  return view;
}

function syncReasoningView(
  view: ReasoningView, text: string, state: 'thinking' | 'interrupted' | 'done',
  conversation: Conversation | undefined, messageId?: string,
) {
  if (messageId && view.messageId !== messageId) {
    view.messageId = messageId;
    view.details.open = isReasoningExpanded(conversation, messageId, view.details.open);
    setReasoningExpanded(conversation, messageId, view.details.open);
  }
  if (view.details.dataset.state !== state) view.details.dataset.state = state;
  const heading = state === 'thinking' ? '正在思考…' : state === 'interrupted' ? '思考已中断' : '思考过程';
  if (view.title.textContent !== heading) view.title.textContent = heading;
  if (view.text !== text) {
    const follow = state === 'thinking' && view.details.open && isNearEnd(view.content, 40);
    renderContent(view.content, text);
    view.text = text;
    if (follow) {
      if (view.content.isConnected) scrollToEnd(view.content);
      else requestAnimationFrame(() => {
        if (view.details.open && view.details.dataset.state === 'thinking') scrollToEnd(view.content);
      });
    }
  }
  return view.details;
}

function latestQuestionId(conversation: Conversation): string | undefined {
  const last = conversation.messages.at(-1);
  const question = last?.role === 'assistant' ? conversation.messages.at(-2) : last;
  return question?.role === 'user' ? question.id : undefined;
}

function matchingPendingReplyAction(conversation: Conversation) {
  const request = pendingReplyActions.get(conversation.id);
  if (!request) return;
  if ('questionId' in request) return request.questionId === latestQuestionId(conversation) ? request : undefined;
  const last = conversation.messages.at(-1);
  return request.answerId === last?.id && request.revision === last.continue_from ? request : undefined;
}

function conversationBusy(conversation: Conversation) {
  return !conversation.loaded || conversationLoad?.id === conversation.id
    || pending.has(conversation.id) || selectingBranches.has(conversation.id) || isGenerating(conversation);
}

async function selectReply(conversation: Conversation, messageId: string, previousMessageId?: string) {
  if (conversationBusy(conversation)) return;
  const article = [...messagesElement.querySelectorAll<HTMLElement>('[data-message-id]')]
    .find(element => element.dataset.messageId === previousMessageId);
  const top = article?.getBoundingClientRect().top;
  selectingBranches.add(conversation.id);
  formError = '';
  renderMessages(); updateComposer();
  try {
    const data = await api('/api/conversation/select', { conversation_id: conversation.id, message_id: messageId });
    if (!conversations.includes(conversation)) return;
    applyConversation(conversation, data, true);
    notices.delete(conversation.id);
  } catch (error) {
    if (currentUser && conversations.includes(conversation) && errorCode(error) !== 'session_changed') {
      formError = error instanceof TypeError ? '无法切换回复版本，请重试。' : errorMessage(error);
      if (errorCode(error) === 'conflict') {
        try { await refreshConversation(conversation); } catch { /* 保留当前显示，等待下次刷新。 */ }
      }
    }
  } finally {
    selectingBranches.delete(conversation.id);
    if (currentUser && conversations.includes(conversation) && activeId === conversation.id) {
      render();
      const selected = [...messagesElement.querySelectorAll<HTMLElement>('[data-message-id]')]
        .find(element => element.dataset.messageId === messageId);
      if (selected && top !== undefined) scrollArea.scrollTop += selected.getBoundingClientRect().top - top;
      selected?.querySelector<HTMLElement>('.reply-version-count')?.focus({ preventScroll: true });
    }
  }
}

function replyVersionPicker(conversation: Conversation, message: Message) {
  const versions = message.versions;
  if (!versions || versions.total < 2) return null;
  const picker = document.createElement('div');
  picker.className = 'reply-versions';
  picker.setAttribute('role', 'group');
  picker.setAttribute('aria-label', '回复版本');
  const count = document.createElement('span');
  count.className = 'reply-version-count'; count.tabIndex = -1;
  count.textContent = `${versions.index}/${versions.total}`;
  count.setAttribute('aria-label', `第 ${versions.index} 个回复，共 ${versions.total} 个`);
  for (const direction of ['previous', 'next'] as const) {
    const targetId = direction === 'previous' ? versions.previous_id : versions.next_id;
    const button = document.createElement('button');
    button.type = 'button'; button.className = `icon-button reply-version-${direction}`;
    button.title = direction === 'previous' ? '上一版回复' : '下一版回复';
    button.setAttribute('aria-label', button.title);
    button.disabled = !targetId || conversationBusy(conversation);
    button.append(icon('chevron-down'));
    button.addEventListener('click', () => { if (targetId) selectReply(conversation, targetId, message.id); });
    if (direction === 'previous') picker.append(button, count);
    else picker.append(button);
  }
  return picker;
}

function createCopyButton(label: string, readText: () => string) {
  const copy = document.createElement('button');
  copy.type = 'button';
  copy.className = 'icon-button';
  copy.title = label;
  copy.setAttribute('aria-label', label);
  copy.append(icon('copy'));
  let restore: number | undefined;
  copy.addEventListener('click', async () => {
    try {
      const text = readText();
      if (navigator.clipboard?.writeText) await navigator.clipboard.writeText(text);
      else {
        const field = document.createElement('textarea');
        field.value = text;
        field.style.position = 'fixed';
        field.style.opacity = '0';
        document.body.append(field);
        field.select();
        try {
          if (!document.execCommand('copy')) throw new Error('copy failed');
        } finally {
          field.remove();
          copy.focus({ preventScroll: true });
        }
      }
      copy.title = '已复制';
      copy.replaceChildren(icon('check'));
    } catch {
      copy.title = '复制失败，请选择文字复制';
      copy.replaceChildren(icon('copy'));
    }
    copy.setAttribute('aria-label', copy.title);
    window.clearTimeout(restore);
    restore = window.setTimeout(() => {
      copy.title = label;
      copy.setAttribute('aria-label', label);
      copy.replaceChildren(icon('copy'));
    }, 1600);
  });
  return copy;
}

function createMessageView(conversation: Conversation, message: Message): MessageView {
  const article = document.createElement('article');
  article.className = `message ${message.role}`;
  if (message.id) article.dataset.messageId = message.id;
  article.setAttribute('aria-label', message.role === 'user' ? '你' : 'AI 的回复');

  const content = document.createElement('div');
  const actions = document.createElement('div');
  if (message.role === 'user') {
    content.className = 'user-message-text';
    actions.className = 'message-actions user-message-actions';
    const time = document.createElement('time');
    time.hidden = true;
    const view: Extract<MessageView, { role: 'user' }> = {
      role: 'user', article, message, content, actions, time,
      copy: createCopyButton('复制提示词', () => view.message.content),
    };
    actions.append(time, view.copy);
    return view;
  }

  content.className = 'message-content';
  actions.className = 'message-actions';
  const regenerate = document.createElement('button');
  regenerate.className = 'regenerate-button';
  const view: Extract<MessageView, { role: 'assistant' }> = {
    role: 'assistant', article, message, content, actions,
    copy: createCopyButton('复制回复', () => view.message.content),
    regenerate,
  };
  regenerate.addEventListener('click', () => regenerateReply(conversation));
  return view;
}

function syncAssistantMessage(conversation: Conversation, view: Extract<MessageView, { role: 'assistant' }>, message: Message) {
  const hasBody = Boolean(message.content.trim());
  const showRefusal = !hasBody && message.state === 'completed' && message.finish_reason === 'refusal';
  const bodyText = showRefusal ? '模型拒绝回答此问题。' : hasBody ? message.content : '';
  const interrupted = message.state !== 'generating' && message.interrupted;

  view.copy.hidden = !hasBody;
  const showRegenerateLabel = !hasBody && !message.continue_from
    && (message.state === 'failed' || message.state === 'interrupted');
  if (view.showRegenerateLabel !== showRegenerateLabel) {
    view.showRegenerateLabel = showRegenerateLabel;
    const title = showRegenerateLabel ? '重新生成' : '重新生成这条回复';
    view.regenerate.title = title;
    view.regenerate.setAttribute('aria-label', title);
    view.regenerate.classList.toggle('regenerate-labeled', showRegenerateLabel);
    view.regenerate.replaceChildren(icon('retry'), ...(showRegenerateLabel ? ['重新生成'] : []));
  }

  if (message.continue_from) {
    if (!view.continueButton) {
      const continueButton = document.createElement('button');
      continueButton.type = 'button';
      continueButton.className = 'continue-button';
      continueButton.textContent = '继续生成';
      continueButton.addEventListener('click', () => continueReply(conversation, view.message));
      view.continueButton = continueButton;
    }
  } else {
    view.continueButton = undefined;
  }

  const versionsKey = JSON.stringify(message.versions ?? null);
  if (view.versionsKey !== versionsKey) {
    view.versionsKey = versionsKey;
    view.versionsElement = replyVersionPicker(conversation, message);
  }

  const actionChildren: HTMLElement[] = [view.copy];
  if (view.continueButton) actionChildren.push(view.continueButton);
  actionChildren.push(view.regenerate);
  if (view.versionsElement) actionChildren.push(view.versionsElement);
  syncChildren(view.actions, actionChildren);

  const parts: HTMLElement[] = [];
  if (message.reasoning?.trim()) {
    const state = message.state === 'generating' && !hasBody ? 'thinking'
      : interrupted && !hasBody ? 'interrupted' : 'done';
    view.reasoning ??= createReasoningView(conversation, message.id, message.state === 'generating');
    parts.push(syncReasoningView(view.reasoning, message.reasoning, state, conversation, message.id));
  }
  if (hasBody || showRefusal) {
    if (view.bodyText !== bodyText) {
      renderContent(view.content, bodyText);
      view.bodyText = bodyText;
    }
    parts.push(view.content);
  }
  const noteText = message.error || (interrupted
    ? message.state ? '生成已中断，以上是已收到的内容。' : '接收已中断，以上是已收到的内容。'
    : message.truncated ? '回复达到长度限制。' : '');
  if (noteText) {
    if (!view.note) {
      const note = document.createElement('p');
      note.className = 'truncated-note';
      view.note = note;
    }
    if (view.note.textContent !== noteText) view.note.textContent = noteText;
    parts.push(view.note);
  }
  parts.push(view.actions);
  syncChildren(view.article, parts);
}

function syncMessageView(conversation: Conversation, message: Message): MessageView {
  let cache = message.id ? conversationMessageViews.get(conversation) : undefined;
  if (message.id && !cache) {
    cache = new Map();
    conversationMessageViews.set(conversation, cache);
  }
  let view = message.id ? cache!.get(message.id) : messageViews.get(message);
  if (!view || view.role !== message.role) {
    view = createMessageView(conversation, message);
    if (message.id) cache!.set(message.id, view);
    else messageViews.set(message, view);
  }
  view.message = message;
  if (message.id && view.article.dataset.messageId !== message.id) {
    view.article.dataset.messageId = message.id;
  }
  if (view.role === 'user') {
    const attachmentsKey = JSON.stringify(message.attachments ?? []);
    if (view.attachmentsKey !== attachmentsKey) {
      view.attachmentsKey = attachmentsKey;
      view.attachments = message.attachments?.length
        ? attachmentDrafts.messageCards(message.attachments, file => {
          if (activeId !== conversation.id || !currentUser || conversationBusy(conversation)) return;
          attachmentDrafts.reference(conversation.id, file);
          if (!prompt.disabled) prompt.focus({ preventScroll: true });
        }) : undefined;
    }
    const parts: HTMLElement[] = [];
    if (view.attachments) parts.push(view.attachments);
    if (message.content) {
      if (view.bodyText !== message.content) view.content.textContent = message.content;
      view.bodyText = message.content;
      parts.push(view.content);
    }
    if (view.createdAt !== message.created_at) {
      view.createdAt = message.created_at;
      const sent = new Date(message.created_at ?? NaN);
      view.time.hidden = !Number.isFinite(sent.getTime());
      if (!view.time.hidden) {
        view.time.dateTime = sent.toISOString();
        view.time.title = sent.toLocaleString();
        view.time.textContent = sent.toLocaleTimeString(undefined, { hour: 'numeric', minute: '2-digit' });
      }
    }
    view.copy.hidden = !message.content;
    if (!view.time.hidden || !view.copy.hidden) parts.push(view.actions);
    syncChildren(view.article, parts);
    return view;
  }
  syncAssistantMessage(conversation, view, message);
  return view;
}

function buildStreamElement(): HTMLElement | null {
  const conversation = currentConversation();
  const flight = pending.get(activeId);
  const hasBody = Boolean(flight?.text.trim());
  const hasReasoning = Boolean(flight?.reasoning.trim());
  if (flight && (hasBody || hasReasoning || flight.continueId)) {
    let view = streamViews.get(flight);
    if (!view) {
      const article = document.createElement('article');
      article.className = 'message assistant streaming';
      if (flight.continueId) article.dataset.messageId = flight.continueId;
      article.setAttribute('aria-label', 'AI 正在回复');
      const content = document.createElement('div');
      content.className = 'message-content';
      view = { article, content, text: '' };
      streamViews.set(flight, view);
    }
    const parts: HTMLElement[] = [];
    const messageId = flight.assistantId ?? flight.continueId;
    if (hasReasoning) {
      view.reasoning ??= createReasoningView(conversation, messageId, true);
      parts.push(syncReasoningView(view.reasoning, flight.reasoning, hasBody ? 'done' : 'thinking', conversation, messageId));
    }
    if (hasBody) {
      if (view.text !== flight.text) {
        renderContent(view.content, flight.text);
        view.text = flight.text;
      }
      parts.push(view.content);
    }
    syncChildren(view.article, parts);
    if (streamElement !== view.article) {
      const previous = streamElement;
      streamElement = view.article;
      if (previous?.parentElement) previous.replaceWith(streamElement);
    }
    return streamElement;
  }
  if (flight) {
    if (!streamElement?.classList.contains('pending')) {
      const previous = streamElement;
      const waiting = document.createElement('div');
      waiting.className = 'pending';
      const dot = document.createElement('span');
      dot.className = 'pending-dot';
      waiting.append(dot, document.createTextNode(!flight.assistantId && !flight.regenerate ? '正在发送并等待回复…' : '正在等待回复…'));
      streamElement = waiting;
      if (previous?.parentElement) previous.replaceWith(streamElement);
    }
    return streamElement;
  }
  streamElement?.remove();
  streamElement = null;
  return null;
}

function renderMessages() {
  syncTurnMinHeight();
  const conversation = currentConversation();
  const anchor = conversation ? activeTurnByConversation.get(conversation.id) : undefined;
  const flight = conversation ? pending.get(conversation.id) : undefined;
  const currentStream = buildStreamElement();
  const turns: { owner?: MessageView; userId?: string; articles: HTMLElement[] }[] = [];
  if (conversation) {
    const busy = conversationBusy(conversation);
    const last = conversation.messages.at(-1);
    const hiddenMessageId = flight?.continueId ?? (flight?.finished ? flight.assistantId : undefined);
    for (const message of conversation.messages) {
      if (hiddenMessageId && message.id === hiddenMessageId) continue;
      const view = syncMessageView(conversation, message);
      if (view.role === 'assistant') {
        view.regenerate.hidden = message !== last;
        view.regenerate.disabled = busy;
        if (view.continueButton) {
          view.continueButton.hidden = message !== last;
          view.continueButton.disabled = busy;
        }
        if (message.versions && message.versions.total > 1) {
          view.article.querySelector<HTMLButtonElement>('.reply-version-previous')!.disabled = busy || !message.versions.previous_id;
          view.article.querySelector<HTMLButtonElement>('.reply-version-next')!.disabled = busy || !message.versions.next_id;
        }
      }
      if (message.role === 'user' || !turns.length) {
        turns.push({ owner: view, userId: message.role === 'user' ? message.id : undefined, articles: [view.article] });
      } else {
        turns[turns.length - 1]!.articles.push(view.article);
      }
    }
  }
  const hasPendingTurn = Boolean(flight && anchor && anchor.requestId === flight.requestId && !anchor.userMessageId);
  const attachStreamToLastTurn = Boolean(currentStream && !hasPendingTurn && turns.length);
  const turnElements: HTMLDivElement[] = [];
  for (let index = 0; index < turns.length; ++index) {
    const turn = turns[index]!;
    let turnEl = turn.owner ? turnViews.get(turn.owner) : undefined;
    if (!turnEl) {
      if (anchor?.element && anchor.userMessageId && anchor.userMessageId === turn.userId) {
        turnEl = anchor.element;
      } else {
        turnEl = document.createElement('div');
        turnEl.className = 'chat-turn';
      }
      if (turn.owner) turnViews.set(turn.owner, turnEl);
    }
    const active = Boolean(anchor?.userMessageId && turn.userId && anchor.userMessageId === turn.userId);
    turnEl.classList.toggle('active-turn', active);
    if (active && anchor) anchor.element = turnEl;
    const children = attachStreamToLastTurn && index === turns.length - 1 && currentStream
      ? [...turn.articles, currentStream] : turn.articles;
    syncChildren(turnEl, children);
    turnElements.push(turnEl);
  }
  if (hasPendingTurn && anchor) {
    let pendingTurnEl = anchor.element;
    if (!pendingTurnEl || turnElements.includes(pendingTurnEl)) {
      pendingTurnEl = document.createElement('div');
      pendingTurnEl.className = 'chat-turn active-turn';
      anchor.element = pendingTurnEl;
    } else {
      pendingTurnEl.classList.add('active-turn');
    }
    syncChildren(pendingTurnEl, currentStream ? [currentStream] : []);
    turnElements.push(pendingTurnEl);
  } else if (currentStream && !attachStreamToLastTurn) {
    const fallbackTurn = document.createElement('div');
    fallbackTurn.className = 'chat-turn';
    fallbackTurn.append(currentStream);
    turnElements.push(fallbackTurn);
  }
  syncChildren(messagesElement, turnElements);
  trackLatestReply();
}

function renderPendingReply() {
  const nextStream = buildStreamElement();
  if (!nextStream) return;
  const lastTurn = messagesElement.lastElementChild;
  const target = lastTurn instanceof HTMLElement && lastTurn.classList.contains('chat-turn') ? lastTurn : messagesElement;
  if (nextStream.parentElement !== target || target.lastElementChild !== nextStream) {
    target.append(nextStream);
  }
  trackLatestReply();
}

function updateComposer() {
  const conversation = currentConversation();
  const creating = activeId === null && creatingConversation !== null;
  const loading = conversationLoad !== null;
  const detailError = activeId ? conversationErrors.get(activeId) : undefined;
  const unloaded = activeId !== null && !conversation?.loaded;
  const waiting = pending.has(activeId);
  const flight = pending.get(activeId);
  const thinking = flight?.reasoning.trim() && !flight.text.trim();
  const saving = Boolean(flight && !flight.assistantId && !flight.regenerate && !flight.continueId);
  const unanswered = conversation?.messages.at(-1)?.role === 'user';
  const remote = isGenerating(conversation);
  const selecting = Boolean(conversation && selectingBranches.has(conversation.id));
  const activeUnsent = matchingPendingSend(activeId);
  const uncertainSend = activeUnsent?.rejected ? undefined : activeUnsent;
  const activeReplyAction = !activeUnsent && conversation ? matchingPendingReplyAction(conversation) : undefined;
  const verifying = Boolean(flight?.verifying);
  const promptTooLong = prompt.value.length > maxPromptLength;
  prompt.setAttribute('aria-invalid', String(promptTooLong));
  prompt.disabled = !currentUser || loading || unloaded || creating || (waiting && !verifying) || remote || selecting || Boolean(unanswered);
  prompt.placeholder = loading || unloaded ? '等待对话加载' : thinking ? '正在思考…' : creating ? '正在创建对话…' : saving ? '正在发送…' : waiting ? '正在等待回复…' : unanswered ? '重试上一条消息，或新建对话' : '有什么我可以帮你？';
  const chosen = selectedModel();
  const supportsImages = chosen?.supports_image_input === true;
  const hasFiles = attachmentDrafts.hasFiles(activeId);
  addFilesButton.disabled = prompt.disabled || waiting || Boolean(uncertainSend);
  attachmentDrafts.render(activeId, supportsImages, addFilesButton.disabled);
  sendButton.hidden = waiting;
  stopButton.hidden = !waiting;
  stopButton.disabled = Boolean(flight?.stopped || flight?.finished);
  const replyAction = Boolean(flight?.regenerate || flight?.continueId);
  const stopLabel = verifying ? (replyAction ? '取消生成' : '取消发送') : '停止生成';
  stopButton.title = stopLabel;
  stopButton.setAttribute('aria-label', stopLabel);
  sendButton.disabled = waiting || prompt.disabled || promptTooLong || (!prompt.value.trim() && !hasFiles) ||
    !chosen || !attachmentDrafts.ready(activeId, supportsImages) || Boolean(uncertainSend);
  modelSelect.disabled = loading || unloaded || creating || selecting || !models.length;
  if (modelSelect.disabled) closeModelMenu();
  messagesElement.setAttribute('aria-busy', String(waiting || remote || loading || (unloaded && !detailError)));
  const canRetryCreate = activeId === null && Boolean(createError && (prompt.value.trim() || hasFiles));
  const canRetryLoad = Boolean(detailError);
  const canRetrySaved = !activeUnsent && (unanswered || (failures.has(activeId) && Boolean(conversation?.messages.at(-1))));
  const canResendDraft = activeUnsent?.rejected && chosen && !remote;
  const canRetrySend = !remote && (uncertainSend || canResendDraft || activeReplyAction || canRetryCreate || canRetrySaved);
  retryButton.hidden = loading || creating || waiting || selecting || !(canRetryLoad || canRetrySend);
  const originalRequest = canRetrySend ? uncertainSend ?? activeReplyAction : undefined;
  const retryModel = originalRequest && 'model' in originalRequest ? originalRequest.model : undefined;
  retryButton.textContent = originalRequest ? '重试原请求' : canRetryLoad && !canResendDraft ? '刷新对话' : '重试';
  retryButton.title = retryModel ? `使用原请求重试（${retryModel.provider} / ${retryModel.model}）` : '';
  const lengthError = promptTooLong ? `消息最多可输入 ${maxPromptLength.toLocaleString('en-US')} 个字符，请缩短内容后发送。` : '';
  const error = lengthError || formError || activeUnsent?.error || activeReplyAction?.error || failures.get(activeId)
    || (activeId === null ? createError : detailError) || modelError || historyError;
  const notice = notices.get(activeId) || '';
  status.classList.toggle('error', Boolean(error));
  status.textContent = error || notice || (loading || unloaded ? '正在加载对话…' : '')
    || (remote && !waiting ? '回复仍在生成，历史会自动更新。' : '')
    || (flight?.stopped || flight?.finished ? '正在更新对话…' : '')
    || (verifying ? (replyAction ? '人机验证通过后生成。' : '人机验证通过后发送。') : '')
    || (creating ? '正在创建对话…' : thinking ? '正在思考，可以随时停止。' : saving ? '正在发送消息…' : waiting ? '正在生成，可以随时停止。' : '')
    || (unanswered && !waiting ? '上一条消息还未收到回复，可以重试。' : '');
}

function render() {
  const conversation = currentConversation();
  const title = conversation?.title || (activeId === null ? '新对话' : '对话');
  if (renamingTarget && !conversations.some((item) => item.id === renamingTarget!.id)) {
    renamingTarget = null;
  }
  if (renamingTarget?.source === 'topbar' && renamingTarget.id !== conversation?.id) {
    renamingTarget = null;
  }
  workspace.classList.toggle('empty', activeId === null);
  conversationTitleEl.textContent = title;
  syncRenameUi(conversation);
  document.title = library.isOpen() ? 'Chat · Library' : `Chat · ${title}`;
  syncModelSelect();
  renderList();
  renderMessages();
  updateComposer();
}

function resizePrompt() {
  prompt.style.height = 'auto';
  prompt.style.height = `${Math.min(prompt.scrollHeight, 220)}px`;
}

function syncTurnMinHeight() {
  const style = getComputedStyle(messagesElement);
  const padY = (parseFloat(style.paddingTop) || 0) + (parseFloat(style.paddingBottom) || 0);
  const minHeight = Math.max(0, Math.floor(scrollArea.clientHeight - padY));
  messagesElement.style.setProperty('--chat-turn-min-height', `${minHeight}px`);
}

function scrollTurnToTop(turnEl: HTMLElement | undefined, behavior: ScrollBehavior = 'smooth') {
  if (!turnEl || !turnEl.isConnected) return;
  const paddingTop = parseFloat(getComputedStyle(messagesElement).paddingTop) || 0;
  const offset = turnEl.getBoundingClientRect().top - scrollArea.getBoundingClientRect().top - paddingTop;
  if (Math.abs(offset) < 1) return;
  scrollArea.scrollTo({ top: scrollArea.scrollTop + offset, behavior });
}

function alignConversationView(id: string | null) {
  if (!id) return;
  const conversation = currentConversation();
  const anchor = activeTurnByConversation.get(id);
  if (anchor?.element) {
    scrollTurnToTop(anchor.element, 'instant');
    return;
  }
  if (conversation && isGenerating(conversation)) {
    const lastUser = [...conversation.messages].reverse().find((message) => message.role === 'user' && message.id);
    if (lastUser?.id) {
      activeTurnByConversation.set(id, { userMessageId: lastUser.id, scrolled: true });
      renderMessages();
      const updated = activeTurnByConversation.get(id);
      if (updated?.element) {
        scrollTurnToTop(updated.element, 'instant');
        return;
      }
    }
  }
  scrollToEnd();
}

if (typeof ResizeObserver !== 'undefined') {
  new ResizeObserver(() => syncTurnMinHeight()).observe(scrollArea);
}

const latestReplyResize = typeof ResizeObserver !== 'undefined' ? new ResizeObserver(updateJumpToLatest) : undefined;
latestReplyResize?.observe(scrollArea);
latestReplyResize?.observe(messagesElement);
scrollArea.addEventListener('scroll', updateJumpToLatest, { passive: true });
jumpToLatestButton.addEventListener('click', () => {
  const distance = latestReplyDistance();
  if (distance <= 0) return;
  const padding = parseFloat(getComputedStyle(messagesElement).paddingBottom) || 0;
  scrollArea.focus({ preventScroll: true });
  scrollArea.scrollBy({ top: distance + padding, behavior: 'auto' });
});

function trackLatestReply() {
  const last = messagesElement.lastElementChild?.lastElementChild;
  const reply = last?.classList.contains('assistant') ? last : undefined;
  if (latestReply === reply) return;
  if (latestReply) latestReplyResize?.unobserve(latestReply);
  latestReply = reply;
  if (reply) latestReplyResize?.observe(reply);
  updateJumpToLatest();
}

function latestReplyDistance() {
  if (!latestReply || !scrollArea.clientHeight) return 0;
  const viewportBottom = scrollArea.getBoundingClientRect().top + scrollArea.clientHeight;
  return latestReply.getBoundingClientRect().bottom - viewportBottom;
}

function updateJumpToLatest() {
  jumpToLatestButton.hidden = latestReplyDistance() <= 2;
}

function scrollToEnd(target: HTMLElement = scrollArea) {
  target.scrollTo({ top: target.scrollHeight, behavior: 'instant' });
}

function isNearEnd(target: HTMLElement = scrollArea, threshold = 120) {
  return target.scrollHeight - target.scrollTop - target.clientHeight < threshold;
}

function renderReplyProgress() {
  syncModelSelect();
  renderMessages();
  updateComposer();
}

function modelKey(model: Model) { return JSON.stringify([model.provider, model.model]); }
function findModel(choice?: { provider?: string; model?: string } | null) {
  return choice?.provider && choice.model
    ? models.find((model) => model.provider === choice.provider && model.model === choice.model) || null
    : null;
}
function matchedConversationModel(conversation: Conversation | undefined) {
  return findModel(conversation);
}
function selectedModel(conversation = currentConversation()) {
  return (conversation ? matchedConversationModel(conversation) : findModel(defaultModel)) || models[0] || null;
}
function selectedReasoningEffort(model: Model, conversation = currentConversation()): ReasoningEffort | undefined {
  let effort: ReasoningEffort | undefined;
  if (conversation) {
    const matched = matchedConversationModel(conversation);
    effort = matched && matched.provider === model.provider && matched.model === model.model
      ? conversation.reasoningEffort : undefined;
  } else {
    effort = defaultReasoningEffort;
  }
  return effort && model.reasoning_efforts?.includes(effort) ? effort : model.reasoning_efforts?.[0];
}
function syncModelSelect() {
  const chosen = selectedModel();
  const effort = chosen ? selectedReasoningEffort(chosen) : undefined;
  const modelLabel = chosen ? `${chosen.provider} / ${chosen.model}` :
    models.length ? '模型不可用' : modelError ? '模型加载失败' : '正在加载模型…';
  const effortLabel = effort === 'max' ? 'Max' : 'High';
  const label = effort ? `${modelLabel} · ${effortLabel}` : modelLabel;
  $('#model-label').textContent = modelLabel;
  const modelEffort = $('#model-effort-label');
  modelEffort.hidden = !effort;
  modelEffort.textContent = effortLabel;
  modelSelect.title = label;
  modelSelect.setAttribute('aria-label', `选择模型和思考强度：${label}`);
  const key = chosen ? modelKey(chosen) : null;
  for (const option of modelOptions.querySelectorAll('button')) {
    option.setAttribute('aria-pressed', String(option.value === key));
  }
  modelOptions.hidden = Boolean(effort) && !choosingModel;
  effortOptions.hidden = !effort;
  modelOptionsToggle.setAttribute('aria-expanded', String(!modelOptions.hidden));
  modelOptionsToggle.setAttribute('aria-label', `切换模型：${modelLabel}`);
  modelOptionsToggle.title = modelLabel;
  $('#effort-model-label').textContent = chosen?.model ?? '';
  $('#effort-label').textContent = effortLabel;
  const efforts = chosen?.reasoning_efforts;
  effortControl.hidden = choosingModel || !efforts?.includes('high') || !efforts.includes('max');
  effortSlider.value = effort === 'max' ? '1' : '0';
  effortSlider.setAttribute('aria-valuetext', effortLabel);
  effortSlider.classList.toggle('max', effort === 'max');
  positionModelMenu();
}

function focusModelOption() {
  (modelOptions.querySelector<HTMLButtonElement>('[aria-pressed="true"]') ||
    modelOptions.querySelector<HTMLButtonElement>('button'))?.focus();
}

function closeModelMenu() {
  modelMenu.hidePopover();
  modelSelect.setAttribute('aria-expanded', 'false');
}

function openModelMenu() {
  if (modelSelect.disabled || modelMenu.matches(':popover-open')) return;
  choosingModel = false;
  syncModelSelect();
  modelMenu.showPopover({ source: modelSelect });
  modelSelect.setAttribute('aria-expanded', 'true');
  positionModelMenu();
  if (effortOptions.hidden) focusModelOption();
  else if (effortControl.hidden) modelOptionsToggle.focus();
  else effortSlider.focus();
}

function positionModelMenu() {
  if (!modelMenu.matches(':popover-open')) return;
  const trigger = modelSelect.getBoundingClientRect();
  const gap = 8;
  const above = trigger.top - gap - 12;
  const below = window.innerHeight - trigger.bottom - gap - 12;
  const openAbove = above >= Math.min(modelMenu.scrollHeight, 360) || above > below;
  modelMenu.style.maxHeight = `${Math.max(0, Math.min(360, openAbove ? above : below))}px`;
  const menu = modelMenu.getBoundingClientRect();
  modelMenu.style.left = `${Math.max(12, Math.min(trigger.right - menu.width, window.innerWidth - menu.width - 12))}px`;
  modelMenu.style.top = `${openAbove ? trigger.top - gap - menu.height : trigger.bottom + gap}px`;
}

function renderModelOptions() {
  modelOptions.querySelectorAll('button').forEach((button) => button.remove());
  for (const model of models) {
    const option = document.createElement('button');
    option.type = 'button';
    option.value = modelKey(model);
    option.className = 'model-option';
    option.title = `${model.provider} / ${model.model}`;
    const name = document.createElement('span');
    name.className = 'model-option-name';
    name.textContent = option.title;
    option.append(name, icon('check'));
    option.addEventListener('click', () => {
      const conversation = currentConversation();
      if (option.getAttribute('aria-pressed') !== 'true') {
        if (conversation) {
          conversation.provider = model.provider;
          conversation.model = model.model;
          conversation.reasoningEffort = undefined;
          conversation.modelManual = true;
          conversation.modelManualVersion = (conversation.modelManualVersion ?? 0) + 1;
        } else {
          defaultModel = model;
          defaultReasoningEffort = undefined;
        }
      }
      choosingModel = false;
      syncModelSelect();
      updateComposer();
      if (effortOptions.hidden) {
        closeModelMenu();
        modelSelect.focus();
      } else modelOptionsToggle.focus();
    });
    modelOptions.append(option);
  }
}
async function loadModels() {
  modelError = '';
  try {
    const data = await api('/api/models');
    if (!Array.isArray(data.models) || !data.models.length || !data.models.every((item) =>
      typeof item.provider === 'string' && typeof item.model === 'string' &&
      (item.reasoning_efforts === undefined || (Array.isArray(item.reasoning_efforts) &&
        item.reasoning_efforts.every(isReasoningEffort))))) {
      throw new Error('没有可用模型，请检查后端配置。');
    }
    models = data.models;
    if (!findModel(defaultModel)) {
      defaultModel = models[0] ?? null;
      defaultReasoningEffort = undefined;
    }
    renderModelOptions();
  } catch (error) {
    if (!currentUser || errorCode(error) === 'session_changed') return;
    modelError = error instanceof TypeError ? '无法连接后端，请确认服务已启动。' : errorMessage(error);
  }
  $('#reload-models').hidden = !modelError;
  render();
}
modelSelect.addEventListener('click', (event) => {
  event.preventDefault();
  if (modelMenu.matches(':popover-open')) closeModelMenu();
  else openModelMenu();
});
modelSelect.addEventListener('keydown', (event) => {
  if (event.key === 'ArrowDown' || event.key === 'ArrowUp') {
    event.preventDefault();
    openModelMenu();
  }
});
modelMenu.addEventListener('toggle', (event) => {
  modelSelect.setAttribute('aria-expanded', String(event.newState === 'open'));
});
modelOptionsToggle.addEventListener('click', () => {
  choosingModel = !choosingModel;
  syncModelSelect();
  if (choosingModel) focusModelOption();
});
effortSlider.addEventListener('input', () => {
  const effort = effortSlider.valueAsNumber === 1 ? 'max' : 'high';
  const conversation = currentConversation();
  const model = selectedModel(conversation);
  if (!model?.reasoning_efforts?.includes(effort)) return;
  if (conversation) {
    conversation.provider = model.provider;
    conversation.model = model.model;
    conversation.reasoningEffort = effort;
    conversation.modelManual = true;
    conversation.modelManualVersion = (conversation.modelManualVersion ?? 0) + 1;
  } else defaultReasoningEffort = effort;
  syncModelSelect();
});
modelMenu.addEventListener('keydown', (event) => {
  if (event.key === 'Escape') {
    event.preventDefault();
    closeModelMenu();
    modelSelect.focus();
  } else if (event.key === 'Enter' && event.target === effortSlider) {
    event.preventDefault();
  }
});
modelOptions.addEventListener('keydown', (event) => {
  const options = [...modelOptions.querySelectorAll('button')];
  const index = options.findIndex((option) => option === event.target);
  if (index === -1) return;
  let next = index;
  if (event.key === 'ArrowUp') next = (index + options.length - 1) % options.length;
  else if (event.key === 'ArrowDown') next = (index + 1) % options.length;
  else if (event.key === 'Home') next = 0;
  else if (event.key === 'End') next = options.length - 1;
  else return;
  event.preventDefault();
  options[next]?.focus();
});
modelMenu.addEventListener('focusout', (event) => {
  if (event.relatedTarget instanceof Node && event.relatedTarget !== modelSelect && !modelMenu.contains(event.relatedTarget)) {
    closeModelMenu();
  }
});
window.addEventListener('resize', positionModelMenu);
$('#reload-models').addEventListener('click', loadModels);
stopButton.addEventListener('click', async () => {
  const conversationId = activeId;
  if (!conversationId) return;
  const flight = pending.get(conversationId);
  if (!flight || flight.stopped || flight.finished) return;
  flight.stopped = true;
  updateComposer();
  if (flight.verifying) {
    flight.controller.abort();
    return;
  }
  try {
    await api('/api/chat/stop', { conversation_id: conversationId, request_id: flight.requestId }, AbortSignal.timeout(400));
  } catch {
    // The stream abort also cancels a request that never registered or reached another instance.
  } finally {
    flight.controller.abort();
  }
});

function isRecord(value: unknown): value is Record<string, unknown> {
  return typeof value === 'object' && value !== null && !Array.isArray(value);
}

// POST fetch 的响应体按 SSE 行解析；网络读取块不等于完整事件。
async function readEvents(response: Response, onEvent: (event: string, data: Record<string, unknown>) => boolean) {
  if (!response.headers.get('content-type')?.includes('text/event-stream') || !response.body)
    throw new Error('后端没有返回流式回复。');
  const reader = response.body.getReader();
  const decoder = new TextDecoder('utf-8', { fatal: true });
  let buffer = '', event = '', eventSize = 0;
  let data: string[] = [];
  function line(text: string): boolean {
    if (!text) {
      if (data.length) {
        const payload: unknown = JSON.parse(data.join('\n'));
        if (!isRecord(payload)) throw new Error('回复事件格式异常。');
        const stop = onEvent(event || 'message', payload);
        event = ''; data = []; eventSize = 0;
        return stop;
      }
      event = ''; return false;
    }
    if (text.startsWith(':')) return false;
    const colon = text.indexOf(':');
    const field = colon < 0 ? text : text.slice(0, colon);
    let value = colon < 0 ? '' : text.slice(colon + 1);
    if (value.startsWith(' ')) value = value.slice(1);
    if (field === 'event') event = value;
    if (field === 'data') { data.push(value); eventSize += value.length + 1; }
    if (eventSize > 1024 * 1024) throw new Error('回复事件过大，已停止接收。');
    return false;
  }
  try {
    for (; ;) {
      const { value, done } = await reader.read();
      buffer += decoder.decode(value, { stream: !done });
      let match;
      while ((match = /\r\n|\r|\n/.exec(buffer))) {
        if (!done && match[0] === '\r' && match.index === buffer.length - 1) break;
        const text = buffer.slice(0, match.index);
        buffer = buffer.slice(match.index + match[0].length);
        if (line(text)) return;
      }
      if (buffer.length + eventSize > 1024 * 1024) throw new Error('回复事件过大，已停止接收。');
      if (done) throw new ApiError('连接意外中断，回复未完整接收。', 'stream_incomplete');
    }
  } finally { await reader.cancel().catch(() => { }); reader.releaseLock(); }
}
function paintStream(id: string) {
  if (activeId !== id || streamFrame !== null) return;
  streamFrame = requestAnimationFrame(() => {
    streamFrame = null;
    renderPendingReply();
    updateComposer();
  });
}

function validateChatContext(messages: readonly Pick<Message, 'role' | 'content'>[]) {
  const encoder = new TextEncoder();
  let userBytes = 0;
  let assistantBytes = 0;
  for (const message of messages) {
    const bytes = encoder.encode(message.content).byteLength;
    if (message.role === 'user') userBytes += bytes;
    else assistantBytes += bytes;
  }
  if (messages.length <= 200 && userBytes <= 240 * 1024 && assistantBytes <= 4 * 1024 * 1024) return true;
  formError = '对话内容过长，请新建对话继续。';
  updateComposer();
  return false;
}

function regenerateReply(conversation: Conversation) {
  const questionId = latestQuestionId(conversation);
  if (!questionId) return;
  const messages = conversation.messages;
  const last = messages.at(-1);
  const previousAnswer = last?.role === 'assistant' ? last : undefined;
  const previous = matchingPendingReplyAction(conversation);
  if (chatCredentialEnabled && previous && 'questionId' in previous
    && previous.previousAssistantId === previousAnswer?.id) return requestReply(conversation, previous, true);
  const context = previousAnswer ? messages.slice(0, -1) : messages;
  if (!validateChatContext(context)) return;
  const model = selectedModel(conversation);
  if (!model) {
    formError = '当前模型不可用，请切换模型后重试。';
    updateComposer();
    return;
  }
  return requestReply(conversation, {
    questionId, previousAssistantId: previousAnswer?.id, model,
    reasoningEffort: selectedReasoningEffort(model, conversation), requestId: makeId(), error: '',
  });
}

function continueReply(conversation: Conversation, message: Message) {
  if (!message.id || !message.continue_from || conversation.messages.at(-1) !== message) return;
  const previous = matchingPendingReplyAction(conversation);
  if (previous && 'answerId' in previous) return requestReply(conversation, previous, true);
  return requestReply(conversation, {
    answerId: message.id, revision: message.continue_from, requestId: makeId(), error: '',
  });
}

function reconcileUnconfirmedReply(
  conversation: Conversation, request: PendingSend | PendingRegenerate | PendingContinue, error: ApiError,
  refreshed: boolean, retry: boolean,
) {
  if (error.code === 'chat_request_in_progress') return;
  const { id } = conversation;
  // 开启校验时，队列拒绝会撤回历史占位。
  const queueRejected = !chatCredentialEnabled && error.status === 503 && error.code === 'unavailable'
    && error.message === '模型任务队列已满，请稍后重试。';
  const existingRequest = retry && error.status === 409 && error.code === 'conflict'
    && error.message === '该请求已处理或正在生成，请刷新历史后重试。';
  const recorded = queueRejected || existingRequest;
  const rejected = !retry && error.status !== undefined && error.status >= 400 && error.status < 500;
  if ('answerId' in request && ((refreshed && !isGenerating(conversation) && matchingPendingReplyAction(conversation) !== request)
    || (error.status === 409 && error.message === '当前回复已变化，请刷新历史后继续生成。')
    || (error.status === 400 && error.message === '此回复无法继续生成。'))) {
    pendingReplyActions.delete(id); return;
  }
  if (!recorded && !rejected) return;
  if (recorded && (!refreshed || isGenerating(conversation))) return;

  const answer = conversation.messages.at(-1);
  if ('content' in request) {
    const question = conversation.messages.at(-2);
    const completedDuringRetry = existingRequest && answer?.state === 'completed';
    const saved = refreshed && question?.role === 'user' && question.id && question.content === request.content
      && selectionsKey(question.attachments) === selectionsKey(request.attachments)
      && question.parent_id === request.parentId && answer?.role === 'assistant' && answer.parent_id === question.id
      && (completedDuringRetry || answer.state === 'failed' || answer.state === 'interrupted');
    if (saved) {
      clearConfirmedSend(id, request);
      if (!completedDuringRetry) {
        failures.set(id, existingRequest ? answer.error || '生成已结束，请重新生成。' : request.error);
      }
    } else if (recorded) {
      pendingSends.delete(id);
      notices.set(id, '原请求已结束，请在历史中查看。');
    } else {
      request.rejected = true;
    }
  } else {
    if ('answerId' in request) {
      if (matchingPendingReplyAction(conversation) === request) return;
      pendingReplyActions.delete(id);
      if (!refreshed) failures.set(id, request.error);
      return;
    }
    pendingReplyActions.delete(id);
    const completedDuringRetry = existingRequest && answer?.role === 'assistant' && answer.state === 'completed'
      && answer.id !== request.previousAssistantId;
    if (!completedDuringRetry && latestQuestionId(conversation) === request.questionId) {
      failures.set(id, existingRequest ? '生成已结束，请重新生成。' : request.error);
    }
  }
}

async function postChatRequest(body: ChatRequest, epoch: number, signal: AbortSignal) {
  if (epoch !== authEpoch) throw new ApiError('账号已切换。', 'session_changed');
  signal.throwIfAborted();
  const response = await fetch(`${apiBase}/api/chat`, {
    method: 'POST', credentials: 'include',
    headers: apiHeaders(true),
    body: JSON.stringify(body),
    signal,
  });
  if (epoch !== authEpoch) throw new ApiError('账号已切换。', 'session_changed', response.status);
  if (response.ok) return response;
  const data: unknown = await response.json().catch(() => null);
  if (epoch !== authEpoch) throw new ApiError('账号已切换。', 'session_changed', response.status);
  const error = generationError(data, response.status);
  handleSessionFailure(error.code);
  return error;
}

async function requestReply(conversation: Conversation, request: PendingSend | PendingRegenerate | PendingContinue, retry = false) {
  const id = conversation.id;
  if (conversationBusy(conversation)) return;
  request.error = '';
  if ('content' in request) pendingSends.set(id, request);
  else pendingReplyActions.set(id, request);
  const base = { stream: true, conversation_id: id, request_id: request.requestId };
  const continuing = 'answerId' in request;
  const prefix = continuing ? conversation.messages.at(-1) : undefined;
  const requestBody: ChatRequest = continuing
    ? { ...base, continue_message_id: request.answerId, continue_from: request.revision }
    : {
      ...base, provider: request.model.provider, model: request.model.model, reasoning_effort: request.reasoningEffort,
      ...('content' in request ? {
        content: request.content,
        attachments: request.attachments?.map(({ id, mode }) => ({ id, mode })),
      } : { regenerate_message_id: request.questionId }),
    };

  const epoch = authEpoch;
  const flight: PendingReply = {
    controller: new AbortController(), requestId: request.requestId,
    text: prefix?.content || '', reasoning: prefix?.reasoning || '',
    regenerate: 'questionId' in request, continueId: continuing ? request.answerId : undefined,
    stopped: false, finished: false,
  };
  pending.set(id, flight);
  failures.delete(id); notices.delete(id); conversationErrors.delete(id);
  if (activeId === id) formError = '';
  const manualVersion = conversation.modelManualVersion ?? 0;
  if (!retry && !continuing) {
    conversation.provider = request.model.provider;
    conversation.model = request.model.model;
    conversation.reasoningEffort = request.reasoningEffort;
  }

  if ('content' in request) {
    const lastMessage = conversation.messages.at(-1);
    if (retry && lastMessage?.role === 'user' && lastMessage.id) {
      activeTurnByConversation.set(id, { userMessageId: lastMessage.id, requestId: request.requestId });
    } else if (!retry || !activeTurnByConversation.has(id)) {
      activeTurnByConversation.set(id, { requestId: request.requestId });
    }
  } else if ('questionId' in request) {
    activeTurnByConversation.set(id, { userMessageId: request.questionId });
  }

  if (activeId === id) {
    render();
    if ('content' in request || 'questionId' in request) {
      const anchor = activeTurnByConversation.get(id);
      if (anchor?.element && !anchor.scrolled) {
        anchor.scrolled = true;
        scrollTurnToTop(anchor.element, 'smooth');
      }
    }
  } else renderList();
  let savedFlightError = '';
  let quotaError = '';
  let responseError: ApiError | undefined;
  try {
    const { signal } = flight.controller;
    let response = await postChatRequest(requestBody, epoch, signal);
    // A shared grant can be spent by another tab between the status read and the retry.
    for (let retries = 0; retries < 2 && response instanceof ApiError && requiresChatCredential(response) && !flight.stopped; retries++) {
      flight.verifying = true;
      if (activeId === id) updateComposer();
      await verifyChatForRequest(signal);
      flight.verifying = false;
      if (activeId === id) updateComposer();
      response = await postChatRequest(requestBody, epoch, signal);
    }
    if (response instanceof ApiError) { responseError = response; throw response; }
    const verification = chatVerification;
    if (verification) {
      void verification.promise.then(() => {
        if (epoch === authEpoch) refreshChatCredential();
      }, () => {});
    } else refreshChatCredential();
    await readEvents(response, (event, data) => {
      if (epoch !== authEpoch || !conversations.includes(conversation)) return true;
      if (event === 'meta') {
        if (typeof data.user_message_id !== 'string' || typeof data.assistant_message_id !== 'string') throw new Error('回复消息 ID 异常。');
        const firstMeta = flight.assistantId === undefined;
        flight.assistantId = data.assistant_message_id;
        if (continuing && flight.assistantId !== request.answerId) throw new Error('回复消息 ID 异常。');
        if (firstMeta && conversations[0] !== conversation) void refreshRecentOrder();
        if (!continuing && !flight.regenerate && !retry && (conversation.modelManualVersion ?? 0) === manualVersion) {
          conversation.modelManual = false;
        }
        if ('content' in request) {
          clearConfirmedSend(id, request);
          const anchor = activeTurnByConversation.get(id);
          if (anchor && anchor.requestId === flight.requestId && !anchor.userMessageId) {
            anchor.userMessageId = data.user_message_id;
          }
          if (!retry && !conversation.messages.some((message) => message.id === data.user_message_id)) {
            conversation.messages.push({ id: data.user_message_id, role: 'user', state: 'completed', content: request.content,
              created_at: typeof data.user_created_at === 'number' ? data.user_created_at : undefined,
              attachments: request.attachments });
          }
        } else if (!continuing && pendingReplyActions.get(id) === request) {
          pendingReplyActions.delete(id);
        }
        if (continuing && data.snapshot === true) {
          flight.finished = true;
          return true;
        }
        if (activeId === id) renderReplyProgress();
      }
      if (event === 'error') {
        throw generationError(data);
      }
      if (event === 'delta') {
        if (typeof data.text !== 'string') throw new Error('回复格式异常。');
        flight.text += data.text; paintStream(id);
      }
      if (event === 'reasoning_delta') {
        if (typeof data.text !== 'string') throw new Error('思考内容格式异常。');
        flight.reasoning += data.text; paintStream(id);
      }
      if (event === 'done') {
        if (typeof data.finish_reason !== 'string' || !['stop', 'length', 'refusal', 'other'].includes(data.finish_reason)) throw new Error('回复结束状态异常。');
        if (!flight.assistantId || data.assistant_message_id !== flight.assistantId) throw new Error('回复消息 ID 异常。');
        if (!flight.text.trim() && data.finish_reason !== 'refusal') throw new Error('没有收到有效回复，请重试。');
        flight.finished = true;
        if (flight.regenerate && !retry && (conversation.modelManualVersion ?? 0) === manualVersion) {
          conversation.modelManual = false;
        }
        // 同一请求的回放可能来自其他分支，当前分支由历史接口更新。
        if (!retry || continuing) {
          const reply: Message = {
            ...prefix, id: flight.assistantId, state: 'completed', role: 'assistant',
            content: flight.text, reasoning: flight.reasoning,
            finish_reason: data.finish_reason, truncated: data.truncated === true,
            error: '', interrupted: false, continue_from: undefined,
          };
          const last = conversation.messages.at(-1);
          if (continuing) {
            if (last?.id === flight.continueId) conversation.messages[conversation.messages.length - 1] = reply;
          } else if (flight.regenerate && last?.role === 'assistant') conversation.messages[conversation.messages.length - 1] = reply;
          else conversation.messages.push(reply);
        }
        if (activeId === id) updateComposer();
        return true;
      }
      return false;
    });
  } catch (error) {
    if (epoch !== authEpoch || !currentUser || !conversations.includes(conversation)) return;
    if (!flight.stopped) {
      const code = errorCode(error);
      if (isQuotaRejection(code) || code === 'token_usage_unavailable') quotaError = errorMessage(error);
      if (flight.assistantId) savedFlightError = error instanceof TypeError ? '连接已断开，请刷新对话确认回复状态。' : errorMessage(error);
      else request.error = unsavedFailureMessage(error);
    }
  } finally {
    if (epoch !== authEpoch || !currentUser || !conversations.includes(conversation)) return;
    if (flight.assistantId && flight.reasoning.trim()) {
      const shown = streamViews.get(flight)?.reasoning;
      const open = shown?.details.open ?? isReasoningExpanded(conversation, flight.assistantId, true);
      setReasoningExpanded(conversation, flight.assistantId, open);
    }
    let refreshed = false;
    try { refreshed = (await refreshConversation(conversation)) === true; }
    catch (error) {
      if (epoch !== authEpoch || !currentUser || !conversations.includes(conversation)) return;
      recordConversationError(id, error);
      const last = conversation.messages.at(-1);
      if (continuing && !quotaError && !flight.finished && flight.assistantId && last?.id === flight.continueId) {
        conversation.messages[conversation.messages.length - 1] = {
          ...last, role: 'assistant', content: flight.text, reasoning: flight.reasoning, state: 'interrupted',
          interrupted: true, error: savedFlightError, continue_from: undefined,
        };
      } else if (!continuing && !retry && !flight.regenerate && !flight.finished && flight.assistantId
        && (flight.text.trim() || flight.reasoning.trim())) {
        conversation.messages.push({ role: 'assistant', content: flight.text, reasoning: flight.reasoning, interrupted: true });
      }
    }
    if (epoch !== authEpoch || !currentUser || !conversations.includes(conversation)) return;
    if (pending.get(id) === flight) pending.delete(id);
    const activeAnchor = activeTurnByConversation.get(id);
    if (activeAnchor?.requestId === request.requestId && !flight.assistantId && !activeAnchor.userMessageId) {
      activeTurnByConversation.delete(id);
    }
    if (continuing && pendingReplyActions.get(id) === request) {
      if (flight.finished || (refreshed && !isGenerating(conversation) && !matchingPendingReplyAction(conversation))) {
        pendingReplyActions.delete(id);
      } else if (savedFlightError) {
        request.error = savedFlightError;
      }
    }
    if (quotaError) {
      if ('content' in request && !flight.assistantId) request.rejected = true;
      if (continuing) {
        const last = conversation.messages.at(-1);
        if (last?.id === request.answerId && last.continue_from === request.revision) pendingReplyActions.set(id, request);
        else pendingReplyActions.delete(id);
      } else if (!('content' in request) && pendingReplyActions.get(id) === request) pendingReplyActions.delete(id);
      failures.set(id, quotaError);
    } else if (responseError && !flight.stopped && !requiresChatCredential(responseError)) {
      reconcileUnconfirmedReply(conversation, request, responseError, refreshed, retry);
    }
    if (!isGenerating(conversation)) void refreshTokenUsage();
    scheduleConversationPoll(conversation);
    const reply = flight.assistantId ? conversation.messages.find((message) => message.id === flight.assistantId) : undefined;
    if (flight.stopped && reply?.state !== 'completed') {
      if (flight.verifying) notices.set(id, 'content' in request ? '已取消发送。' : '已取消生成。');
      else notices.set(id, flight.assistantId ? '已停止接收回复。' : '已停止接收，保存状态待确认，可使用原请求重试。');
    }
    if (savedFlightError && reply?.state !== 'completed' && !isGenerating(conversation) && !conversation.messages.at(-1)?.error) {
      failures.set(id, savedFlightError);
    }
    if (activeId === id) {
      const follow = isNearEnd();
      renderReplyProgress();
      if (follow && !prompt.disabled && document.activeElement === document.body
        && window.getSelection()?.isCollapsed && $('#account-page').hidden) {
        prompt.focus({ preventScroll: true });
      }
    }
  }
}

addFilesButton.addEventListener('click', () => filePicker.click());
filePicker.addEventListener('change', () => {
  if (!addFilesButton.disabled && filePicker.files?.length) attachmentDrafts.add(activeId, filePicker.files);
  filePicker.value = '';
});
$('#chat-form').addEventListener('paste', (event) => {
  const clipboard = event.clipboardData;
  if (addFilesButton.disabled || !clipboard) return;
  const files = clipboard.files.length ? Array.from(clipboard.files) :
    Array.from(clipboard.items, item => item.getAsFile()).filter((file): file is File => file !== null);
  const images = files.filter(file => file.type.startsWith('image/') || (!file.type && /\.(png|jpe?g)$/i.test(file.name)))
    .map(file => file.name ? file : new File([file], '剪贴板图片', { type: file.type }));
  if (!images.length) return;
  if (!clipboard.getData('text/plain')) event.preventDefault();
  attachmentDrafts.add(activeId, images);
});

$('#chat-form').addEventListener('submit', async (event) => {
  event.preventDefault();
  const raw = prompt.value;
  const text = raw.trim();
  let conversation = currentConversation();
  const existing = matchingPendingSend(conversation?.id ?? null, text);
  const model = selectedModel(conversation);
  const attachments = attachmentDrafts.items(activeId);
  if ((!text && !attachments.length) || !attachmentDrafts.ready(activeId, model?.supports_image_input === true) ||
    raw.length > maxPromptLength || prompt.disabled || !model || (existing && !existing.rejected) || (conversation && conversationBusy(conversation))
    || (!conversation && (activeId !== null || creatingConversation))) return;
  if (!validateChatContext([...(conversation?.messages || []), { role: 'user', content: text }])) return;
  const reasoningEffort = selectedReasoningEffort(model, conversation);
  const epoch = authEpoch;
  if (!conversation) {
    const creation = { draftVersion: newDraftVersion };
    creatingConversation = creation;
    formError = '';
    createError = '';
    updateComposer();
    try {
      const title = Array.from((text || attachments[0]?.name || '附件').replace(/\s+/g, ' ')).slice(0, 28).join('');
      const data = await api('/api/conversations', { title });
      if (epoch !== authEpoch || !currentUser) return;
      conversation = {
        ...data.conversation, messages: [], loaded: true,
        provider: model.provider, model: model.model, reasoningEffort, modelManual: true,
      };
    } catch (error) {
      if (epoch === authEpoch && creation.draftVersion === newDraftVersion && errorCode(error) !== 'session_changed') {
        createError = error instanceof TypeError ? '连接失败，请确认后端服务可用。' : errorMessage(error);
      }
      return;
    } finally {
      if (creatingConversation === creation) {
        creatingConversation = null;
        updateComposer();
      }
    }
    conversations.unshift(conversation);
    attachmentDrafts.moveToConversation(conversation.id, attachments);
    if (creation.draftVersion === newDraftVersion) {
      defaultModel = models[0] ?? null;
      defaultReasoningEffort = undefined;
      writeDraft(null, '');
      if (activeId === null) {
        activeId = conversation.id;
        updateConversationUrl(activeId);
      }
    }
  }
  const send: PendingSend = {
    content: text, raw, model, reasoningEffort, requestId: makeId(), error: '',
    attachments: attachments.length ? attachments : undefined,
    parentId: conversation.messages.at(-1)?.id ?? conversation.current_message_id,
  };
  writeDraft(conversation.id, raw);
  requestReply(conversation, send);
});

prompt.addEventListener('input', () => {
  formError = '';
  if (activeId === null) createError = '';
  writeDraft(activeId, prompt.value);
  resizePrompt();
  updateComposer();
});
prompt.addEventListener('keydown', (event) => {
  if (event.key === 'Enter' && !event.shiftKey && !event.isComposing && !touchInput.matches) {
    event.preventDefault();
    if (!sendButton.disabled) $('#chat-form').requestSubmit();
  }
});
retryButton.addEventListener('click', () => {
  const conversation = currentConversation();
  if (activeId !== null && !conversation?.loaded && conversationErrors.has(activeId)) {
    void switchConversation(activeId, true);
    return;
  }
  if (activeId === null || !conversation) {
    if (activeId === null && createError && (prompt.value.trim() || attachmentDrafts.hasFiles(null))) $('#chat-form').requestSubmit();
    return;
  }
  if (!conversationBusy(conversation)) {
    const unsent = matchingPendingSend(conversation.id);
    if (unsent) {
      if (unsent.rejected) {
        $('#chat-form').requestSubmit();
        return;
      }
      unsent.raw = prompt.value;
      writeDraft(conversation.id, prompt.value);
      void requestReply(conversation, unsent, true);
      return;
    }
    const action = matchingPendingReplyAction(conversation);
    if (action) {
      void requestReply(conversation, action, true);
      return;
    }
  }
  if (conversationErrors.has(conversation.id)) {
    void switchConversation(conversation.id, true);
    return;
  }
  void regenerateReply(conversation);
});
$('#new-chat').addEventListener('click', newConversation);
window.addEventListener('popstate', () => {
  if (!isLibraryShareLocation() && currentUser && !shell.hidden) switchConversation(conversationIdFromUrl(), true);
});
$('#brand').addEventListener('click', (event) => { event.preventDefault(); newConversation(); });
$('#open-library').addEventListener('click', () => {
  if (!currentSessionId || shell.hidden) return;
  if (library.isOpen()) {
    closeSidebar();
    $('#library-title').focus({ preventScroll: true });
    return;
  }
  closeAccount(false);
  closeSidebar();
  closeModelMenu();
  workspace.hidden = true;
  library.open();
  document.title = 'Chat · Library';
});
$('#close-library').addEventListener('click', () => closeLibrary());
function openSidebar() {
  if (window.innerWidth <= 720) {
    $('#sidebar').inert = false;
    shell.classList.add('sidebar-open');
    $('#sidebar-overlay').hidden = false;
    setSidebarExpanded(true);
    $('#close-sidebar').focus();
  } else {
    shell.classList.remove('sidebar-collapsed');
    setSidebarExpanded(true);
  }
}
$('#open-sidebar').addEventListener('click', openSidebar);
$('#library-sidebar').addEventListener('click', openSidebar);
$('#close-sidebar').addEventListener('click', () => {
  closeSidebar();
  if (window.innerWidth > 720) shell.classList.add('sidebar-collapsed');
  setSidebarExpanded(false);
  $(library.isOpen() ? '#library-sidebar' : '#open-sidebar').focus();
});
$('#sidebar-overlay').addEventListener('click', closeSidebar);
document.addEventListener('keydown', (event) => {
  if (event.key !== 'Escape' || event.isComposing) return;
  if (library.isOpen() && !document.querySelector('dialog[open], :popover-open') && !shell.classList.contains('sidebar-open')) {
    closeLibrary();
    return;
  }
  if (renamingTarget) {
    event.preventDefault();
    cancelRename(true);
  } else if ($('#account-menu').matches(':popover-open')) {
    event.preventDefault();
    closeAccountMenu();
    $('#open-account').focus();
  } else closeSidebar();
});
window.addEventListener('resize', () => { closeModelMenu(); closeSidebar(); resizePrompt(); });
type DemoSceneId = 'reasoning' | 'versions';

interface DemoReplyVersion {
  reasoning?: string;
  reasoningOpen?: boolean;
  body: string;
  continued?: boolean;
}

interface DemoScene {
  model: string;
  question: string;
  versions: readonly DemoReplyVersion[];
}

const DEMO_SCENES: Record<DemoSceneId, DemoScene> = {
  reasoning: {
    model: 'deepseek / deepseek-flash · High',
    question: '推导等比数列前 n 项和并给出 TypeScript 实现',
    versions: [
      {
        reasoningOpen: false,
        reasoning: '设公比为 $q$，记 $S_n = \\sum_{k=0}^{n-1} a_1 q^k$。将 $S_n$ 与 $q S_n$ 错位相减得 $(1 - q) S_n = a_1 (1 - q^n)$，另单独处理 $q = 1$ 的情况。',
        body: '当 $q \\neq 1$ 时：\n\n$$S_n = a_1 \\frac{1 - q^n}{1 - q}$$\n\n```ts\nfunction geo(a: number, q: number, n: number) {\n  if (q === 1) return a * n;\n  return (a * (1 - q ** n)) / (1 - q);\n}\n```',
      },
    ],
  },
  versions: {
    model: 'openai / gpt-5 · 续写 & 多版本',
    question: '如何保证长回复在网络抖动时不丢失？',
    versions: [
      {
        reasoning: '从前端幂等与服务端持久化两个层次归纳核心机制，突出恢复入口。',
        body: '**精简概览**\n\n1. 客户端携带固定 `request_id` 重试，避免重复生成。\n2. 服务端定期落库进度快照并续期生成租约。\n3. 断流后可通过历史恢复已输出内容，或从原回复继续生成。',
      },
      {
        reasoningOpen: false,
        reasoning: '对比常规无状态 SSE 代理：仅靠浏览器缓存会在刷新或切换设备时失效，需要结合数据库状态机与 `continue_from` 修订号防冲突。',
        continued: true,
        body: '**三层可靠性保障**\n\n- **请求幂等**：以 `request_id` 去重，连接断开后可用原请求安全重连回放。\n- **定时进度落库**：生成期间持续保存进度快照，刷新或换设备仍可同步。\n- **原回复续写与分支**：保留思考过程与已收到的正文，支持断流续写或多版本切换对比。',
      },
    ],
  },
};

function initLandingDemo() {
  const thread = $('#landing-demo-thread');
  const modelPill = $('#landing-demo-model');
  const tabs = [...document.querySelectorAll<HTMLButtonElement>('.demo-tab')];
  const sidebarItems = [...document.querySelectorAll<HTMLButtonElement>('.demo-sidebar-item[data-demo-scene]')];
  let sceneId: DemoSceneId = 'reasoning';
  let versionIndex = 0;

  function renderDemo() {
    const scene = DEMO_SCENES[sceneId];
    const version = scene.versions[versionIndex] ?? scene.versions[0]!;
    for (const tab of tabs) {
      tab.setAttribute('aria-selected', String(tab.dataset.demoScene === sceneId));
    }
    for (const item of sidebarItems) {
      item.setAttribute('aria-current', String(item.dataset.demoScene === sceneId));
    }
    modelPill.textContent = scene.model;

    const user = document.createElement('div');
    user.className = 'demo-user';
    user.textContent = scene.question;

    const assistant = document.createElement('div');
    assistant.className = 'demo-assistant';

    if (version.reasoning) {
      const details = document.createElement('details');
      details.className = 'thinking';
      details.dataset.state = 'done';
      if (version.reasoningOpen) details.open = true;
      const summary = document.createElement('summary');
      const title = document.createElement('span');
      title.className = 'thinking-title';
      title.textContent = '思考过程';
      summary.append(title, icon('chevron-down'));
      const reasoningBody = document.createElement('div');
      reasoningBody.className = 'message-content thinking-content';
      renderContent(reasoningBody, version.reasoning);
      details.append(summary, reasoningBody);
      assistant.append(details);
    }

    const body = document.createElement('div');
    body.className = 'message-content';
    renderContent(body, version.body);
    assistant.append(body);

    if (scene.versions.length > 1 || version.continued) {
      const actions = document.createElement('div');
      actions.className = 'demo-actions';
      if (version.continued) {
        const badge = document.createElement('span');
        badge.className = 'demo-continue-badge';
        badge.textContent = '已从中断处续写完成';
        actions.append(badge);
      }
      if (scene.versions.length > 1) {
        const picker = document.createElement('div');
        picker.className = 'reply-versions';
        picker.setAttribute('role', 'group');
        picker.setAttribute('aria-label', '演示回复版本');
        const prev = document.createElement('button');
        prev.type = 'button';
        prev.className = 'icon-button demo-version-previous';
        prev.title = '上一版示例';
        prev.setAttribute('aria-label', '上一版示例');
        prev.disabled = versionIndex <= 0;
        prev.append(icon('chevron-down'));
        prev.addEventListener('click', () => {
          if (versionIndex > 0) { --versionIndex; renderDemo(); }
        });
        const count = document.createElement('span');
        count.className = 'demo-version-count reply-version-count';
        count.textContent = `${versionIndex + 1}/${scene.versions.length}`;
        const next = document.createElement('button');
        next.type = 'button';
        next.className = 'icon-button demo-version-next';
        next.title = '下一版示例';
        next.setAttribute('aria-label', '下一版示例');
        next.disabled = versionIndex >= scene.versions.length - 1;
        next.append(icon('chevron-down'));
        next.addEventListener('click', () => {
          if (versionIndex < scene.versions.length - 1) { ++versionIndex; renderDemo(); }
        });
        picker.append(prev, count, next);
        actions.append(picker);
      }
      assistant.append(actions);
    }

    thread.replaceChildren(user, assistant);
  }

  for (const control of [...tabs, ...sidebarItems]) {
    control.addEventListener('click', () => {
      const nextScene = control.dataset.demoScene;
      if (nextScene !== 'reasoning' && nextScene !== 'versions') return;
      sceneId = nextScene;
      versionIndex = DEMO_SCENES[sceneId].versions.length - 1;
      renderDemo();
    });
  }
  renderDemo();
}

bindThemeToggle($('#theme-toggle'), $('#auth-theme-toggle'), $('#library-theme-toggle'), $('#library-receiver-theme-toggle'));
const receiver = isLibraryShareLocation();
const initialHash = location.hash;
window.addEventListener('hashchange', () => {
  if ((receiver || isLibraryShareLocation()) && location.hash !== initialHash) location.reload();
});
if (receiver) {
  document.body.append(authDialog);
  openLibraryReceiver(apiBase, () => openAuthModal('login'));
}
else {
  initLandingDemo();
  closeSidebar();
  render();
  resizePrompt();
  void loadAuthConfig().catch(() => {});
  api('/api/auth/me').then(startSession).catch((error) => {
    if (currentUser) return;
    if (errorCode(error) === 'unauthenticated') clearStoredDrafts();
    $('#auth-screen').hidden = false;
    updateRegistrationAvailability();
    if (errorCode(error) !== 'unauthenticated') {
      openAuthModal('login', errorMessage(error) || '无法连接服务。');
    }
  });
}
