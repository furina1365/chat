import { $, formInput } from '../dom';
import { errorMessage } from '../errors';
import { loadTurnstile, type TurnstileApi } from '../turnstile';
import type { AuthConfig } from '../types';

interface LoginChallenge { ready: boolean; token?: string; api?: TurnstileApi; widgetId?: string }

export function bindAdminLogin(
  request: <T>(path: string, body?: object) => Promise<T>,
  showPanel: () => Promise<void>,
) {
  const loginForm = $<HTMLFormElement>('#admin-login-form');
  const loginSubmit = $<HTMLButtonElement>('#admin-login-submit');
  const challengeSection = $('#admin-turnstile');
  const challengeRetry = $<HTMLButtonElement>('#admin-turnstile-retry');

  let loginBusy = false;
  let loginChallenge: LoginChallenge | undefined;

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
      fail(challengeSection.hidden ? '无法读取登录设置，请重试。' : errorMessage(error));
    }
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
      $('#login-status').textContent = errorMessage(error);
      void mountLoginChallenge();
    } finally {
      loginBusy = false;
      password.disabled = false;
      challengeRetry.disabled = false;
      updateLoginSubmit();
    }
  });
  challengeRetry.addEventListener('click', () => void mountLoginChallenge());

  function show() {
    $('#admin-login').hidden = false;
    formInput(loginForm, 'password').focus();
    void mountLoginChallenge();
  }

  function hide() {
    $('#admin-login').hidden = true;
    clearLoginChallenge();
    loginForm.reset();
  }

  return { show, hide };
}
