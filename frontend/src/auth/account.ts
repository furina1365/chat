import type { Client } from '../client';
import { $, feedback, formInput } from '../dom';
import { errorMessage } from '../errors';
import { bindMenu, hasOpenMenu } from '../menu';
import type { AccountView, DeviceSession, User } from '../types';
import { submitForm } from './forms';

export function bindAccount(
  client: Client, signedOut: (message: string, announce: boolean) => void,
  beforeOpen: () => void, refreshTokenUsage: () => Promise<void>,
) {
  const { api } = client;

  function withForm(form: HTMLFormElement, target: HTMLElement, action: () => Promise<void>) {
    return submitForm(form, target, action, {
      reauthenticate: () => showAccountView('email'),
    });
  }

  const accountMenu = bindMenu($('#open-account'), $('#account-menu'), { beforeOpen: positionAccountMenu });
  let activeDeviceMenu: ReturnType<typeof bindMenu> | undefined;
  const workspace = $('#workspace');
  const prompt = $('#prompt');

  let accountView: AccountView = 'home';
  let accountViewVersion = 0;
  let logoutAllReturnView: AccountView = 'home';
  let selectedDevice: DeviceSession | null = null;
  let deviceSessions: DeviceSession[] = [];
  let devicesCursor = '0';
  let devicesLoading = false;
  let emailVerifiedUntil = 0;
  let emailVerificationTimer: number | undefined;

  function deviceName(agent: string) {
    const browser = /Edg\//.test(agent) ? 'Edge' : /OPR\//.test(agent) ? 'Opera' : /Firefox\/|FxiOS\//.test(agent) ? 'Firefox'
      : /Chrome\/|CriOS\//.test(agent) ? 'Chrome' : /Safari\//.test(agent) ? 'Safari' : '未知浏览器';
    const system = /iPhone|iPad|iPod/.test(agent) ? 'iOS' : /Android/.test(agent) ? 'Android'
      : /Windows/.test(agent) ? 'Windows' : /Macintosh|Mac OS X/.test(agent) ? 'macOS' : /Linux/.test(agent) ? 'Linux' : '未知系统';
    return `${browser} (${system})`;
  }

  function closeDeviceMenus() {
    activeDeviceMenu?.close();
    activeDeviceMenu = undefined;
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
      const menu = document.createElement('div'); menu.className = 'device-menu'; menu.id = `device-menu-${device.id}`;
      const trigger = document.createElement('button'); trigger.type = 'button'; trigger.className = 'icon-button device-menu-trigger'; trigger.textContent = '⋯';
      trigger.setAttribute('aria-label', `管理${device.current ? '当前设备' : deviceName(device.user_agent)}`);
      trigger.setAttribute('aria-controls', menu.id);
      const deviceMenu = bindMenu(trigger, menu, {
        beforeOpen() {
          activeDeviceMenu = deviceMenu;
          const rect = trigger.getBoundingClientRect();
          const above = innerHeight - rect.bottom < 80;
          menu.style.right = `${Math.max(8, innerWidth - rect.right)}px`;
          menu.style.top = above ? 'auto' : `${rect.bottom + 6}px`;
          menu.style.bottom = above ? `${innerHeight - rect.top + 6}px` : 'auto';
        },
      });
      const button = document.createElement('button'); button.type = 'button'; button.textContent = '退出登录';
      button.setAttribute('aria-label', `退出${device.current ? '当前设备' : deviceName(device.user_agent)}`);
      button.addEventListener('click', () => {
        deviceMenu.close();
        selectedDevice = device;
        $('#logout-device-description').textContent = device.current ? '退出当前设备后，需要重新登录。其他设备保持登录。' : `退出 ${deviceName(device.user_agent)} 后，该设备需要重新登录。`;
        showAccountView('logout-device');
      });
      menu.append(button); actions.append(trigger, menu);
      row.append(details, ...times, actions); list.append(row);
    }
  }

  async function loadDevices(more = false) {
    if (!client.session || accountView !== 'devices' || devicesLoading) return;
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
    if (client.session) formInput($('#username-form'), 'username').value = client.session.user.username;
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
    if (client.session) client.session.user = user;
    $('#account-name').textContent = user.username;
    $('#welcome-name').textContent = user.username;
    $('#account-avatar').textContent = user.username.charAt(0).toUpperCase();
    $('#open-account').setAttribute('aria-label', `${user.username}，账号菜单`);
    $('#username-overview').textContent = user.username;
    $('#email-overview').textContent = user.email || '尚未绑定';
    $('#email-overview').title = user.email || '';
    $('#email-summary').textContent = user.email ? `已绑定 ${user.email}` : '绑定后可用邮箱登录和找回密码。';
    $('#email-address-label').textContent = user.email ? '新邮箱' : '邮箱地址';
    $('#email-unbind').hidden = !user.email;
  }

  function openAccount(view: AccountView = 'home') {
    if (!client.session || $('#account-page').dataset.busy) return;
    beforeOpen();
    accountMenu.close();
    updateAccountUser(client.session.user);
    workspace.hidden = true;
    $('#account-page').hidden = false;
    showAccountView(view);
  }

  function closeAccount(focus = true) {
    accountMenu.close();
    $('#account-page').hidden = true;
    workspace.hidden = false;
    showAccountView('home', false);
    deviceSessions = []; selectedDevice = null; $('#device-list').replaceChildren();
    if (focus) (prompt.disabled ? $('#open-sidebar') : prompt).focus({ preventScroll: true });
  }

  function positionAccountMenu() {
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
  }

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
  window.addEventListener('resize', () => { closeDeviceMenus(); accountMenu.close(); });
  $('#account-back').addEventListener('click', () => showAccountView(accountView === 'logout-device' ? 'devices' : accountView === 'email-edit' ? 'email' : accountView === 'logout-all' ? logoutAllReturnView : 'home'));
  $('#cancel-logout-all').addEventListener('click', () => showAccountView(logoutAllReturnView));
  $('#cancel-logout-device').addEventListener('click', () => showAccountView('devices'));
  $('#close-account').addEventListener('click', () => closeAccount());
  document.addEventListener('keydown', (event) => {
    if (event.key === 'Escape' && !$('#account-page').hidden && !$('#account-page').dataset.busy && !hasOpenMenu()) closeAccount();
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

  function verifyEmail(email: string, sent: boolean) {
    openAccount('email');
    formInput($('#email-form'), 'email').value = email;
    feedback($('#account-status'), sent
      ? '账号已创建，验证码已发送。请先验证当前密码，再填写邮箱验证码。'
      : '账号已创建。请先验证当前密码，再发送邮箱验证码。', sent);
  }

  return { close: closeAccount, menu: accountMenu, updateUser: updateAccountUser, verifyEmail };
}
