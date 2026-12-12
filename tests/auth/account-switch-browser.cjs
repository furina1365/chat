const assert = require('node:assert/strict');
const { chromium } = require('playwright-core');

const [url, executablePath, scenario] = process.argv.slice(2);
const first = process.env.CHAT_FIRST_ACCOUNT;
const second = process.env.CHAT_SECOND_ACCOUNT;
const password = process.env.CHAT_PASSWORD;

function account(page, username) {
  return page.locator('#account-name').getByText(username, { exact: true }).waitFor();
}

async function openLogin(page) {
  await page.locator('#landing-login').click();
  await page.locator('#auth-identifier:visible').waitFor();
}

async function loginForm(context) {
  const page = await context.newPage();
  await page.goto(url);
  await openLogin(page);
  await page.waitForLoadState('networkidle');
  return page;
}

async function login(page, username) {
  await page.locator('#auth-identifier').fill(username);
  await page.locator('#auth-password').fill(password);
  await page.locator('#auth-submit').click();
  await account(page, username);
}

async function chatPage(context, username) {
  const page = await context.newPage();
  await page.goto(url);
  await account(page, username);
  await page.locator('#prompt:enabled').waitFor();
  return page;
}

async function send(page, content) {
  await page.locator('#prompt').fill(content);
  await page.locator('#send').click();
}

async function currentAccount(context) {
  const response = await context.request.get(`${url}api/auth/me`);
  assert.equal(response.status(), 200);
  return (await response.json()).user.username;
}

async function history(context) {
  const response = await context.request.get(`${url}api/conversations`);
  assert.equal(response.status(), 200);
  return (await response.json()).items;
}

async function draftsThroughReload(browser) {
  const context = await browser.newContext();
  try {
    const switchPage = await loginForm(context);
    const page = await loginForm(context);
    await login(page, first);
    const prompt = page.locator('#prompt');
    const saved = (text) => page.evaluate((value) => Object.values(sessionStorage).includes(value), text);
    const ready = () => page.locator('#prompt:enabled').waitFor();
    const open = (title) => page.getByRole('button', { name: title, exact: true }).click();
    const reload = async () => {
      await page.reload();
      await ready();
    };
    const firstTitle = 'draft conversation one';
    const secondTitle = 'draft conversation two';
    for (const title of [firstTitle, secondTitle]) {
      await page.locator('#new-chat').click();
      await send(page, title);
      await page.locator('.assistant .message-content').getByText('answer', { exact: true }).waitFor();
      await ready();
    }

    const secondDraft = 'second draft\nwith another line';
    const firstDraft = 'first draft';
    await prompt.fill(secondDraft);
    await open(firstTitle);
    await prompt.fill(firstDraft);
    await open(secondTitle);
    await ready();
    assert.equal(await prompt.inputValue(), secondDraft);
    await reload();
    assert.equal(await prompt.inputValue(), secondDraft);

    await page.route('**/api/chat', (route) => route.abort(), { times: 1 });
    await page.locator('#send').click();
    await page.locator('#status').getByText(/连接已断开/).waitFor();
    await reload();
    assert.equal(await prompt.inputValue(), secondDraft);
    await page.locator('#send').click();
    await page.locator('.assistant .message-content').nth(1).getByText('answer', { exact: true }).waitFor();
    await ready();
    assert.equal(await page.locator('.user-message-text').last().textContent(), secondDraft);
    await reload();
    assert.equal(await prompt.inputValue(), '');

    const deletedDraft = 'draft on deleted conversation';
    await prompt.fill(deletedDraft);
    assert.equal(await saved(deletedDraft), true);
    await page.getByRole('button', { name: `删除对话：${secondTitle}`, exact: true }).click();
    await page.getByRole('button', { name: secondTitle, exact: true }).waitFor({ state: 'detached' });
    assert.equal(await prompt.inputValue(), '');
    assert.equal(await saved(deletedDraft), false);
    assert.equal(await saved(firstDraft), true);
    await open(firstTitle);
    await ready();
    assert.equal(await prompt.inputValue(), firstDraft);
    await prompt.fill('');
    await reload();
    assert.equal(await prompt.inputValue(), '');

    const previousConversation = page.url();
    await prompt.fill('previous login draft');
    const receivedSession = Promise.withResolvers();
    const releaseSession = Promise.withResolvers();
    const validating = Promise.withResolvers();
    const releaseValidation = Promise.withResolvers();
    await page.route('**/api/auth/me', async (route) => {
      const response = await route.fetch();
      receivedSession.resolve(response.status());
      await releaseSession.promise;
      await route.fulfill({ response });
    }, { times: 1 });
    const initialRequests = /\/api\/auth\/chat-credential$/;
    await page.route(initialRequests, async (route) => {
      validating.resolve();
      await releaseValidation.promise;
      await route.continue();
    });
    const loading = page.reload();
    try {
      assert.equal(await receivedSession.promise, 200);
      await login(switchPage, second);
      releaseSession.resolve();
      await validating.promise;
      assert.equal(await prompt.isVisible(), false);
      assert.equal(await prompt.inputValue(), '');
    } finally {
      releaseSession.resolve();
      releaseValidation.resolve();
    }
    await loading;
    await page.locator('#auth-status').getByText(/会话已变化/).waitFor();
    await page.unroute(initialRequests);
    await reload();
    await account(page, second);
    assert.equal(await prompt.inputValue(), '');
    await page.locator('#open-account').click();
    await page.locator('#menu-logout').click();
    await login(page, first);
    await page.goto(previousConversation);
    await ready();
    assert.equal(await prompt.inputValue(), '');

    const logoutDraft = 'draft before logout';
    await prompt.fill(logoutDraft);
    assert.equal(await saved(logoutDraft), true);
    await page.locator('#open-account').click();
    await page.locator('#menu-logout').click();
    await page.locator('#auth-identifier:visible').waitFor();
    assert.equal(await saved(logoutDraft), false);
    await login(page, first);
    await ready();
    assert.equal(await prompt.inputValue(), '');
  } finally {
    await context.close();
  }
}

async function staleDraftAndRetry(browser) {
  const context = await browser.newContext();
  try {
    const switchPage = await loginForm(context);
    await login(await loginForm(context), first);
    const draft = await chatPage(context, first);
    const pending = await chatPage(context, first);
    const draftText = 'old account draft';
    const retryText = 'old account retry';
    await draft.locator('#prompt').fill(draftText);
    await pending.route('**/api/chat', (route) => route.abort(), { times: 1 });
    await send(pending, retryText);
    await pending.locator('#status').getByText(/连接已断开/).waitFor();
    assert.equal(await pending.locator('#prompt').inputValue(), retryText);

    await login(switchPage, second);
    for (const [page, button] of [[draft, '#send'], [pending, '#retry']]) {
      // A resumed tab may detect the switch before the action. If still enabled,
      // dispatch the existing action without bringing the tab to the foreground.
      await page.locator(button).evaluate((element) => element.click());
      await page.locator('#auth-status').getByText(/会话已变化/).waitFor({ timeout: 5000 });
    }
    assert.equal(await currentAccount(context), second);
    assert.deepEqual(await history(context), []);
  } finally {
    await context.close();
  }
}

async function oldResponseAfterSwitch(browser, logout = false) {
  const context = await browser.newContext();
  try {
    const switchPage = await loginForm(context);
    const oldPage = await loginForm(context);
    await login(oldPage, first);
    const path = logout ? '/api/auth/logout' : '/api/auth/me';
    const ready = Promise.withResolvers();
    const release = Promise.withResolvers();
    await oldPage.route(`**${path}`, async (route) => {
      const response = await route.fetch();
      ready.resolve(response);
      await release.promise;
      await route.fulfill({ response });
    }, { times: 1 });
    const delayed = oldPage.evaluate(async ({ path, logout }) => {
      const response = await fetch(path, logout ? {
        method: 'POST', headers: { 'Content-Type': 'application/json', 'X-Chat-Request': '1' }, body: '{}',
      } : undefined);
      return response.json();
    }, { path, logout });
    try {
      const response = await ready.promise;
      assert.equal(response.status(), 200, await response.text());
      await login(switchPage, second);
      assert.equal(await currentAccount(context), second);
    } finally {
      release.resolve();
    }
    const data = await delayed;
    assert.equal(logout ? data.ok : data.user.username, logout ? true : first);
    assert.equal(await currentAccount(context), second);
    await switchPage.reload();
    await account(switchPage, second);
  } finally {
    await context.close();
  }
}

async function legacyCookieRenews(browser) {
  const context = await browser.newContext();
  try {
    const response = await context.request.post(`${url}api/auth/login`, {
      headers: { 'X-Chat-Request': '1' }, data: { identifier: first, password },
    });
    assert.equal(response.status(), 200);
    const [primary] = await context.cookies(url);
    assert.ok(primary.httpOnly);
    const originalDeadline = Math.floor(Date.now() / 1000) + 2;
    await context.addCookies([{ ...primary, expires: originalDeadline }]);

    assert.equal(await currentAccount(context), first);
    await new Promise((resolve) => setTimeout(resolve, originalDeadline * 1000 - Date.now() + 200));
    const remaining = await context.cookies(url);
    assert.ok(remaining.every((cookie) => cookie.name !== primary.name));
    assert.equal(await currentAccount(context), first);
    assert.ok(remaining.some((cookie) => cookie.name === `${primary.name}_renewal` && cookie.httpOnly));
  } finally {
    await context.close();
  }
}

async function reconcileOverlappingAuth(browser, scenario) {
  const lostResponse = scenario === 'lost';
  const registration = scenario === 'register';
  const path = registration ? '/api/auth/register' : '/api/auth/login';
  const created = `created_${crypto.randomUUID().slice(0, 8)}`;
  const context = await browser.newContext();
  const winner = lostResponse ? await browser.newContext() : context;
  try {
    const latePage = await loginForm(context);
    await login(await loginForm(context), first);
    const cookies = await context.cookies(url);
    if (lostResponse) await winner.addCookies(cookies);
    const replacement = await winner.request.post(`${url}api/auth/login`, {
      headers: { 'X-Chat-Request': '1' }, data: { identifier: second, password },
    });
    assert.equal(replacement.status(), 200);

    const attempts = [];
    latePage.on('request', (request) => {
      if (request.url().endsWith(path)) attempts.push(request.postDataJSON());
    });
    await latePage.route(`**${path}`, async (route) => {
      const headers = await route.request().allHeaders();
      headers.cookie = cookies.map(({ name, value }) => `${name}=${value}`).join('; ');
      const response = await route.fetch({ headers });
      await route.fulfill({ response });
    }, { times: 1 });
    if (registration) {
      await latePage.locator('#auth-switch').click();
      await latePage.locator('#auth-username').fill(created);
      await latePage.locator('#auth-confirm').fill(password);
    } else {
      await latePage.locator('#auth-identifier').fill(first);
    }
    await latePage.locator('#auth-password').fill(password);
    const observedMe = latePage.waitForResponse((response) => response.url().endsWith('/api/auth/me'));
    await latePage.locator('#auth-submit').click();
    assert.equal((await observedMe).status(), lostResponse ? 401 : 200);
    if (registration) {
      await latePage.getByText('账号已创建，请登录。').waitFor();
      assert.equal(await latePage.locator('#auth-identifier').inputValue(), created);
      assert.equal(await currentAccount(context), second);
      await login(latePage, created);
      assert.equal(await currentAccount(context), created);
    } else if (lostResponse) {
      await latePage.getByText('登录会话已变化，请重试。').waitFor();
      await login(latePage, first);
      assert.equal(await currentAccount(context), first);
      assert.equal(await currentAccount(winner), second);
      assert.deepEqual(attempts.map((body) => body.recover_session), [undefined, true]);
    } else {
      await account(latePage, second);
      assert.equal(await currentAccount(context), second);
      assert.deepEqual(attempts.map((body) => body.recover_session), [undefined]);
    }
  } finally {
    await context.close();
    if (lostResponse) await winner.close();
  }
}

async function accountSettings(browser) {
  const current = await browser.newContext();
  const other = await browser.newContext({
    userAgent: 'Mozilla/5.0 (X11; Linux x86_64; rv:128.0) Gecko/20100101 Firefox/128.0',
  });
  try {
    const page = await loginForm(current);
    await login(page, first);
    const device = await loginForm(other);
    await login(device, first);
    const tab = await chatPage(current, first);
    async function openSettings(view) {
      await page.locator('#open-account').click();
      await page.locator(`#account-menu [data-account-view="${view}"]`).click();
    }
    const emailForm = page.locator('#email-verify-form');
    const passwordInput = emailForm.locator('[name="password"]');
    const edit = page.locator('#email-form');

    await openSettings('email');
    await passwordInput.fill(password);
    await emailForm.getByRole('button', { name: '下一步' }).click();
    await edit.waitFor();
    await edit.locator('[name="email"]').fill('draft@example.test');
    await page.locator('#close-account').click();
    await openSettings('email');
    await passwordInput.waitFor();
    assert.equal(await passwordInput.inputValue(), '');
    await passwordInput.fill(password);
    await emailForm.getByRole('button', { name: '下一步' }).click();
    await edit.waitFor();
    assert.equal(await edit.locator('[name="email"]').inputValue(), '');
    await page.locator('#account-status').getByText('身份验证已过期，请重新验证密码。').waitFor();
    await passwordInput.waitFor();
    assert.equal(await currentAccount(current), first);
    await page.locator('#close-account').click();

    await openSettings('devices');
    const otherDevice = page.locator('#device-list .device-row:not(.is-current)').filter({ hasText: 'Firefox' });
    await otherDevice.waitFor();
    async function openRevocation() {
      await otherDevice.locator('.device-menu-trigger').click();
      await otherDevice.locator('.device-menu').getByRole('button').click();
    }
    await openRevocation();
    await page.locator('#cancel-logout-device').click();
    assert.equal(await currentAccount(other), first);
    await openRevocation();
    await page.locator('#logout-device-form').getByRole('button', { name: '退出该设备' }).click();
    await otherDevice.waitFor({ state: 'detached' });
    assert.equal((await other.request.get(url + 'api/auth/me')).status(), 401);
    assert.equal(await currentAccount(current), first);

    await device.reload();
    await openLogin(device);
    await login(device, first);
    await page.locator('#devices-logout-all').click();
    await page.locator('#cancel-logout-all').click();
    assert.equal(await currentAccount(other), first);
    await page.locator('#devices-logout-all').click();
    await page.locator('#logout-all').click();
    await page.locator('#auth-identifier:visible').waitFor();
    await tab.reload();
    await openLogin(tab);
    assert.equal((await other.request.get(url + 'api/auth/me')).status(), 401);
  } finally {
    await other.close();
    await current.close();
  }
}

async function main() {
  const browser = await chromium.launch({ executablePath, headless: true });
  try {
    if (scenario === 'drafts') await draftsThroughReload(browser);
    else if (scenario === 'legacy') await legacyCookieRenews(browser);
    else if (scenario === 'settings') await accountSettings(browser);
    else {
      await staleDraftAndRetry(browser);
      await oldResponseAfterSwitch(browser);
      await oldResponseAfterSwitch(browser, true);
      for (const scenario of ['restored', 'lost', 'register']) await reconcileOverlappingAuth(browser, scenario);
    }
  } finally {
    await browser.close();
  }
}

main().catch((error) => {
  console.error(error);
  process.exitCode = 1;
});
