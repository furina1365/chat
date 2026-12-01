import { $, formInput } from './dom';
import { initTheme } from './theme';
import { loadTurnstile } from './turnstile';
import type { TurnstileApi } from './turnstile';
import type { AuthConfig } from './types';

interface AdminUser {
  id: string;
  username: string;
  email: string | null;
  disabled: boolean;
  created_at: number;
  updated_at: number;
}
interface UserPage { items: AdminUser[]; next_before_id: string | null }
type Action = 'rename' | 'disable' | 'enable' | 'logout';
interface LoginChallenge { ready: boolean; token?: string; api?: TurnstileApi; widgetId?: string }
const loginForm = $<HTMLFormElement>('#admin-login-form');
const loginSubmit = $<HTMLButtonElement>('#admin-login-submit');
const challengeSection = $('#admin-turnstile');
const challengeRetry = $<HTMLButtonElement>('#admin-turnstile-retry');
const searchForm = $<HTMLFormElement>('#admin-search');
const actionForm = $<HTMLFormElement>('#admin-action-form');
const dialog = $<HTMLDialogElement>('#admin-dialog');
const searchInput = $<HTMLInputElement>('#user-search');
let users: AdminUser[] = [];
let nextId: string | null = null;
let search = '';
let loading = false;
let selected: { user: AdminUser; action: Action } | null = null;
let actionBusy = false;
let loginBusy = false;
let loginChallenge: LoginChallenge | undefined;
let epoch = 0;

class RequestError extends Error {
  constructor(message: string, readonly status: number) { super(message); }
}
function message(error: unknown) { return error instanceof Error ? error.message : '请求失败，请稍后重试。'; }
function status(text = '', success = false) {
  $('#admin-status').textContent = text;
  $('#admin-status').classList.toggle('success', success);
}
async function request<T>(path: string, body?: object): Promise<T> {
  const response = await fetch(path, {
    method: body === undefined ? 'GET' : 'POST', credentials: 'same-origin',
    headers: body === undefined ? {} : { 'Content-Type': 'application/json', 'X-Chat-Request': '1' },
    body: body === undefined ? undefined : JSON.stringify(body),
  });
  const data = await response.json();
  if (!response.ok) {
    if (response.status === 401 && path.startsWith('/api/admin/') && path !== '/api/admin/login') showLogin();
    throw new RequestError(typeof data.error === 'string' ? data.error : '请求失败，请稍后重试。', response.status);
  }
  return data as T;
}
function busy(form: HTMLFormElement, value: boolean) {
  form.querySelectorAll<HTMLInputElement | HTMLButtonElement>('input, button').forEach(control => { control.disabled = value; });
}
function updateLoginSubmit() {
  loginSubmit.disabled = loginBusy || !loginChallenge?.ready;
}
function challengeStatus(text = '', retry = false) {
  $('#admin-turnstile-status').textContent = text;
  challengeRetry.hidden = !retry;
}
function clearLoginChallenge() {
  const challenge = loginChallenge;
  loginChallenge = undefined;
  if (challenge?.widgetId !== undefined) challenge.api?.remove(challenge.widgetId);
  challengeSection.hidden = true;
  challengeStatus();
  updateLoginSubmit();
}
async function mountLoginChallenge() {
  clearLoginChallenge();
  const challenge: LoginChallenge = { ready: false };
  loginChallenge = challenge;
  const fail = (text: string) => {
    if (loginChallenge !== challenge) return;
    challenge.token = undefined;
    challenge.ready = false;
    challengeSection.hidden = false;
    challengeStatus(text, true);
    updateLoginSubmit();
  };
  try {
    const { turnstile } = await request<AuthConfig>('/api/auth/config');
    if (loginChallenge !== challenge) return;
    if (!turnstile.enabled) {
      challenge.ready = true;
      updateLoginSubmit();
      return;
    }
    challengeSection.hidden = false;
    challengeStatus('正在加载人机验证…');
    challenge.api = await loadTurnstile();
    if (loginChallenge !== challenge) return;
    challengeStatus('请完成人机验证。');
    challenge.widgetId = challenge.api.render($('#admin-turnstile-widget'), {
      sitekey: turnstile.site_key, action: 'admin_login', size: 'flexible', retry: 'never',
      'refresh-expired': 'manual', 'refresh-timeout': 'manual', 'response-field': false,
      callback: (token) => {
        if (loginChallenge !== challenge) return;
        challenge.token = token;
        challenge.ready = true;
        challengeStatus();
        updateLoginSubmit();
      },
      'expired-callback': () => fail('人机验证已过期，请重试。'),
      'timeout-callback': () => fail('人机验证超时，请重试。'),
      'error-callback': () => { fail('人机验证失败，请重试。'); return true; },
    });
  } catch (error) {
    fail(challengeSection.hidden ? '无法读取登录设置，请重试。' : message(error));
  }
}
function showLogin() {
  if (!$('#admin-login').hidden) return;
  ++epoch;
  users = []; nextId = null; selected = null;
  $('#admin-users').replaceChildren();
  $('#admin-panel').hidden = true;
  $('#admin-initial').hidden = true;
  $('#admin-login').hidden = false;
  dialog.close();
  formInput(loginForm, 'password').focus();
  void mountLoginChallenge();
}
async function showPanel() {
  ++epoch;
  $('#admin-initial').hidden = true;
  $('#admin-login').hidden = true;
  clearLoginChallenge();
  $('#admin-panel').hidden = false;
  loginForm.reset();
  search = ''; searchInput.value = '';
  await loadUsers();
}
function renderUsers() {
  const fragment = document.createDocumentFragment();
  for (const user of users) {
    const row = document.createElement('tr');
    const identity = row.insertCell();
    const name = document.createElement('span'); name.className = 'admin-user-name'; name.textContent = user.username;
    const id = document.createElement('span'); id.className = 'admin-user-id'; id.textContent = `ID ${user.id}`;
    identity.append(name, id);
    const email = row.insertCell(); email.className = 'admin-email'; email.textContent = user.email || '未绑定邮箱';
    const state = row.insertCell(); state.className = 'admin-state';
    const badge = document.createElement('span'); badge.className = `admin-badge${user.disabled ? ' disabled' : ''}`; badge.textContent = user.disabled ? '已停用' : '正常'; state.append(badge);
    const date = row.insertCell(); date.className = 'admin-date';
    date.textContent = new Date(user.created_at).toLocaleDateString('zh-CN'); date.title = new Date(user.created_at).toLocaleString('zh-CN');
    const actions = document.createElement('div'); actions.className = 'admin-row-actions';
    for (const [action, label] of [['rename', '改名'], ['logout', '强制退出'], [user.disabled ? 'enable' : 'disable', user.disabled ? '启用' : '停用']] as [Action, string][]) {
      const button = document.createElement('button'); button.type = 'button'; button.className = `text-button${action === 'disable' ? ' danger' : ''}`;
      button.textContent = label; button.setAttribute('aria-label', `${label} ${user.username}`);
      button.addEventListener('click', () => openAction(user, action)); actions.append(button);
    }
    row.insertCell().append(actions); fragment.append(row);
  }
  $('#admin-users').replaceChildren(fragment);
  $('#admin-empty').hidden = users.length > 0 || loading;
  $('#admin-count').textContent = `已显示 ${users.length} 位用户`;
  $('#admin-more').hidden = !nextId;
}
async function loadUsers(more = false) {
  if (loading) return;
  const version = epoch;
  loading = true; busy(searchForm, true); $<HTMLButtonElement>('#admin-more').disabled = true;
  status('正在加载…');
  if (!more) { users = []; nextId = null; renderUsers(); }
  try {
    const params = new URLSearchParams({ search });
    if (more && nextId) params.set('before_id', nextId);
    const data = await request<UserPage>(`/api/admin/users?${params}`);
    if (version !== epoch) return;
    users = more ? [...users, ...data.items] : data.items;
    nextId = data.next_before_id;
    status();
  } catch (error) {
    if (version === epoch) status(message(error));
    else if (error instanceof RequestError && error.status === 401) $('#login-status').textContent = error.message;
  } finally {
    loading = false; busy(searchForm, false); $<HTMLButtonElement>('#admin-more').disabled = false;
    if (version === epoch) renderUsers();
  }
}
function openAction(user: AdminUser, action: Action) {
  selected = { user, action };
  const labels = { rename: '修改用户名', disable: '停用账号', enable: '启用账号', logout: '强制退出' };
  $('#dialog-title').textContent = labels[action];
  $('#dialog-description').textContent = {
    rename: `修改 ${user.username} 的用户名。`,
    disable: `停用 ${user.username} 后，该用户将退出全部设备，无法登录。对话记录会保留。`,
    enable: `启用 ${user.username} 后，该用户可重新登录。`,
    logout: `将 ${user.username} 退出全部设备，该用户可重新登录。`,
  }[action];
  $('#dialog-username-label').hidden = action !== 'rename';
  const input = formInput(actionForm, 'username'); input.disabled = action !== 'rename'; input.required = action === 'rename'; input.value = user.username;
  $('#dialog-status').textContent = '';
  $('#dialog-submit').textContent = action === 'rename' ? '保存' : labels[action];
  dialog.showModal();
  if (action === 'rename') input.select(); else $('#dialog-cancel').focus();
}
loginForm.addEventListener('submit', async event => {
  event.preventDefault();
  if (loginBusy || !loginChallenge?.ready) return;
  const token = loginChallenge.token;
  const password = formInput(loginForm, 'password');
  loginBusy = true;
  password.disabled = true;
  challengeRetry.disabled = true;
  updateLoginSubmit();
  $('#login-status').textContent = '正在登录…';
  try {
    await request('/api/admin/login', { password: password.value, ...(token ? { turnstile_token: token } : {}) });
    $('#login-status').textContent = ''; await showPanel();
  } catch (error) {
    $('#login-status').textContent = message(error);
    void mountLoginChallenge();
  } finally {
    loginBusy = false;
    password.disabled = false;
    challengeRetry.disabled = false;
    updateLoginSubmit();
  }
});
challengeRetry.addEventListener('click', () => void mountLoginChallenge());
searchForm.addEventListener('submit', event => { event.preventDefault(); search = searchInput.value.trim(); void loadUsers(); });
$('#admin-refresh').addEventListener('click', () => { void loadUsers(); });
$('#admin-more').addEventListener('click', () => { void loadUsers(true); });
$('#dialog-cancel').addEventListener('click', () => dialog.close());
dialog.addEventListener('cancel', event => { if (actionBusy) event.preventDefault(); });
actionForm.addEventListener('submit', async event => {
  event.preventDefault();
  if (!selected || actionBusy) return;
  const { user, action } = selected;
  const username = formInput(actionForm, 'username').value;
  const version = epoch;
  actionBusy = true; busy(actionForm, true); $('#dialog-status').textContent = '正在处理…';
  try {
    if (action === 'logout') await request('/api/admin/users/logout', { user_id: user.id });
    else {
      const data = await request<{ user: AdminUser }>('/api/admin/users/update', {
        user_id: user.id, ...(action === 'rename' ? { username } : { disabled: action === 'disable' }),
      });
      if (version !== epoch) return;
      users = users.map(item => item.id === user.id ? data.user : item);
      renderUsers();
    }
    if (version !== epoch) return;
    dialog.close(); status({ rename: '用户名已修改。', disable: '账号已停用。', enable: '账号已启用。', logout: '已退出该用户的全部设备。' }[action], true);
  } catch (error) {
    if (version === epoch) $('#dialog-status').textContent = message(error);
    else $('#login-status').textContent = message(error);
  } finally {
    actionBusy = false; busy(actionForm, false);
    formInput(actionForm, 'username').disabled = action !== 'rename';
  }
});
$('#admin-logout').addEventListener('click', async () => {
  const button = $<HTMLButtonElement>('#admin-logout'); button.disabled = true;
  try { await request('/api/admin/logout', {}); showLogin(); }
  catch (error) { status(message(error)); }
  finally { button.disabled = false; }
});
initTheme();
request('/api/admin/me').then(showPanel).catch(error => {
  showLogin();
  if (!(error instanceof RequestError && error.status === 401)) $('#login-status').textContent = message(error);
});
