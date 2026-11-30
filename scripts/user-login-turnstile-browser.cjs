const assert = require('node:assert/strict');
const { chromium } = require('playwright-core');

const [url, executablePath, mode, screenshot] = process.argv.slice(2);
const SDK = 'https://challenges.cloudflare.com/turnstile/v0/api.js?render=explicit';

function installTurnstileFixture() {
  window.turnstile = {
    render(container, options) {
      const widget = document.createElement('div');
      widget.id = crypto.randomUUID();
      for (const [label, callback] of [
        ['通过测试验证', () => options.callback(`${options.action}-${crypto.randomUUID()}`)],
        ['模拟验证服务不可用', () => options.callback(`${options.action}-unavailable`)],
        ['模拟验证超时', options['timeout-callback']],
      ]) {
        const button = document.createElement('button');
        button.type = 'button';
        button.textContent = label;
        button.addEventListener('click', callback);
        widget.append(button);
      }
      container.append(widget);
      return widget.id;
    },
    reset: () => {},
    remove: (id) => document.getElementById(id)?.remove(),
  };
}

async function main() {
  const browser = await chromium.launch({ executablePath, headless: true });
  try {
    const context = await browser.newContext();
    const page = await context.newPage();
    page.setDefaultTimeout(5000);
    const active = mode === 'on';
    const login = page.getByRole('heading', { name: '欢迎回来' });
    const password = page.locator('#auth-password');
    const submit = page.getByRole('button', { name: '登录', exact: true });
    const pass = page.getByRole('button', { name: '通过测试验证' });
    const retry = page.getByRole('button', { name: '重新验证' });
    const attempts = [];
    let sdkRequests = 0;
    let renewals = 0;
    let blockSdk = active;
    async function trace(tab) {
      tab.on('request', (request) => {
        const pathname = new URL(request.url()).pathname;
        if (pathname === '/api/auth/login') attempts.push(request.postDataJSON());
        if (pathname === '/api/auth/chat-credential') renewals += 1;
      });
      await tab.route(SDK, (route) => {
        sdkRequests += 1;
        return blockSdk ? route.abort() : route.fulfill({
          contentType: 'text/javascript', body: `(${installTurnstileFixture})();`,
        });
      });
    }
    await trace(page);
    await page.goto(url);
    await login.waitFor();

    if (active) {
      await page.getByText('无法加载人机验证，请重试。').waitFor();
      assert.equal(await submit.isEnabled(), false);
      blockSdk = false;
      await retry.click();
      await pass.waitFor();
      assert.equal(await submit.isEnabled(), false);
      if (screenshot) await page.screenshot({ path: screenshot });
      await page.getByRole('button', { name: '模拟验证超时' }).click();
      await page.getByText('人机验证超时，请重试。').waitFor();
      await retry.click();
      await page.locator('#auth-forgot').click();
      await page.getByRole('heading', { name: '找回密码' }).waitFor();
      assert.equal(await pass.isVisible(), false);
      await page.locator('#auth-switch').click();
      await login.waitFor();
    }

    await page.locator('#auth-identifier').fill(process.env.CHAT_USER_TEST_USERNAME);
    await password.fill(process.env.CHAT_USER_TEST_PASSWORD);
    if (active) {
      await page.getByRole('button', { name: '模拟验证服务不可用' }).click();
      await submit.click();
      await page.getByText(/人机验证服务暂不可用/).waitFor();
      assert.equal(await password.inputValue(), process.env.CHAT_USER_TEST_PASSWORD);
      assert.equal(await submit.isEnabled(), false);
      await password.fill('wrong password');
      await pass.click();
      await submit.click();
      await page.getByText('账号或密码不正确。').waitFor();
      assert.equal(await submit.isEnabled(), false);
      await password.fill(process.env.CHAT_USER_TEST_PASSWORD);
      await pass.click();
    }
    await submit.click();
    const prompt = page.locator('#prompt:enabled');
    await prompt.waitFor();
    await prompt.fill('first message after ordinary login');
    await page.locator('#send').click();
    await page.locator('#messages .assistant .message-content').getByText('answer', { exact: true }).waitFor();
    assert.equal(renewals, 0);

    const beforeRestore = sdkRequests;
    await page.reload();
    await prompt.waitFor();
    const tab = await context.newPage();
    await trace(tab);
    await tab.goto(url);
    await tab.locator('#prompt:enabled').waitFor();
    assert.equal(sdkRequests, beforeRestore);
    await tab.close();

    await page.locator('#open-account').click();
    await page.locator('#menu-logout').click();
    await login.waitFor();
    await page.locator('#auth-identifier').fill(process.env.CHAT_USER_TEST_USERNAME);
    await password.fill(process.env.CHAT_USER_TEST_PASSWORD);
    if (active) {
      await pass.waitFor();
      assert.equal(await submit.isEnabled(), false);
      await pass.click();
    }
    await submit.click();
    await prompt.waitFor();
    if (active) {
      const tokens = attempts.map(({ turnstile_token }) => turnstile_token);
      assert.equal(tokens.length, 4);
      assert.ok(tokens.every((token) => token.startsWith('login-')));
      assert.equal(new Set(tokens).size, 4);
    } else {
      assert.equal(sdkRequests, 0);
      assert.equal(attempts.length, 2);
      assert.ok(attempts.every((body) => !Object.hasOwn(body, 'turnstile_token')));
    }
  } finally {
    await browser.close();
  }
}

main().catch((error) => {
  console.error(error);
  process.exitCode = 1;
});
