import type { Client } from '../client';
import { $, feedback } from '../dom';
import { errorCode, errorMessage } from '../errors';
import { loadTurnstile, type TurnstileApi } from '../turnstile';
import type { AuthConfig, AuthenticatedSession, AuthMode, Registration } from '../types';
import { submitForm } from './forms';

export function bindLogin(
  client: Client, onLogin: (session: AuthenticatedSession) => Promise<void>,
  onEmailRegistration?: (email: string, sent: boolean) => void,
) {
  const { api } = client;
  const authDialog = $<HTMLDialogElement>('#auth-dialog');

  let authMode: AuthMode = 'login';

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

  function updateRegistrationAvailability() {
    const closed = authConfig?.registration_enabled === false;
    $('#auth-switch').hidden = authMode === 'login' && closed;
    $('#auth-registration-closed').hidden = authMode !== 'login' || !closed;
    $('#landing-cta').hidden = closed;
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
      await onLogin(session);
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
    await submitForm(form, $('#auth-status'), async () => {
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
        await onLogin(session);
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
      await onLogin(registration);
      if (email) {
        onEmailRegistration?.(email, registration.email_delivery === 'sent');
      }
    }, { onSettled: updateAuthSubmit });
    if ((mode === 'login' || mode === 'register') && mode === authMode && !client.session) void mountAuthChallenge(mode);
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

  function close() {
    recoverSession = false;
    closeAuthModal();
    $('#auth-form').reset();
  }

  function showLanding(message?: string) {
    $('#auth-screen').hidden = false;
    updateRegistrationAvailability();
    if (message !== undefined) openAuthModal('login', message);
  }

  return {
    close, showLanding,
    open: () => openAuthModal('login'),
    configure: () => void loadAuthConfig().catch(() => {}),
  };
}
