const assert = require('node:assert/strict');
const { chromium } = require('playwright-core');

const [url, executablePath] = process.argv.slice(2);
const first = process.env.CHAT_FIRST_ACCOUNT;
const second = process.env.CHAT_SECOND_ACCOUNT;
const password = process.env.CHAT_PASSWORD;

function account(page, username) {
  return page.locator('#account-name').getByText(username, { exact: true }).waitFor();
}

async function loginForm(context) {
  const page = await context.newPage();
  await page.goto(url);
  await page.locator('#auth-identifier:visible').waitFor();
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

async function main() {
  const browser = await chromium.launch({ executablePath, headless: true });
  try {
    await staleDraftAndRetry(browser);
    await oldResponseAfterSwitch(browser);
    await oldResponseAfterSwitch(browser, true);
  } finally {
    await browser.close();
  }
}

main().catch((error) => {
  console.error(error);
  process.exitCode = 1;
});
