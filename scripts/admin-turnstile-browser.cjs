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
    remove: (id) => document.getElementById(id)?.remove(),
  };
}

async function main() {
  const browser = await chromium.launch({ executablePath, headless: true });
  try {
    const context = await browser.newContext();
    const [name, value] = process.env.CHAT_ORDINARY_TEST_COOKIE.split('=');
    await context.addCookies([{ name, value, url, httpOnly: true }]);
    const path = (pathname) => new URL(pathname, url).href;
    const ordinarySession = async () => {
      const response = await context.request.get(path('/api/auth/me'));
      assert.equal(response.status(), 200);
      assert.equal((await context.cookies(url)).find((cookie) => cookie.name === name)?.value, value);
      return (await response.json()).user;
    };
    const user = await ordinarySession();
    const page = await context.newPage();
    page.setDefaultTimeout(5000);
    const login = page.getByRole('heading', { name: '登录管理后台' });
    const panel = page.getByRole('heading', { name: '用户管理' });
    const password = page.getByLabel('管理密码');
    const submit = page.getByRole('button', { name: '进入后台' });
    const pass = page.getByRole('button', { name: '通过测试验证' });
    const retry = page.getByRole('button', { name: '重新加载验证' });
    const attempts = [];
    let sdkRequests = 0;
    let configReads = 0;
    let blockSdk = mode === 'on';
    page.on('request', (request) => {
      const pathname = new URL(request.url()).pathname;
      if (pathname === '/api/auth/config') configReads += 1;
      if (pathname === '/api/admin/login') attempts.push(request.postDataJSON());
    });
    await page.route(SDK, (route) => {
      sdkRequests += 1;
      return blockSdk ? route.abort() : route.fulfill({
        contentType: 'text/javascript', body: `(${installTurnstileFixture})();`,
      });
    });
    await page.goto(path('/admin'));
    await login.waitFor();
    if (mode === 'on') {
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
    }
    await password.fill(process.env.CHAT_ADMIN_TEST_PASSWORD);
    if (mode === 'on') {
      await page.getByRole('button', { name: '模拟验证服务不可用' }).click();
      await submit.click();
      await page.getByText(/人机验证服务暂不可用/).waitFor();
      assert.equal(await password.inputValue(), process.env.CHAT_ADMIN_TEST_PASSWORD);
      await pass.waitFor();
      assert.equal(await submit.isEnabled(), false);
      await pass.click();
    }
    await submit.click();
    await panel.waitFor();
    assert.deepEqual(await ordinarySession(), user);
    let beforeRefresh = { configReads, sdkRequests };
    await page.reload();
    await panel.waitFor();
    assert.deepEqual({ configReads, sdkRequests }, beforeRefresh);
    await page.getByRole('button', { name: '退出管理' }).click();
    await login.waitFor();
    assert.deepEqual(await ordinarySession(), user);
    await password.fill(process.env.CHAT_ADMIN_TEST_PASSWORD);
    if (mode === 'on') {
      await pass.waitFor();
      assert.equal(await submit.isEnabled(), false);
      await pass.click();
    }
    await submit.click();
    await panel.waitFor();
    const logout = await context.request.post(path('/api/auth/logout'), { headers: { 'X-Chat-Request': '1' }, data: {} });
    assert.equal(logout.status(), 200);
    assert.equal((await context.request.get(path('/api/auth/me'))).status(), 401);
    beforeRefresh = { configReads, sdkRequests };
    await page.reload();
    await panel.waitFor();
    assert.deepEqual({ configReads, sdkRequests }, beforeRefresh);
    if (mode === 'on') {
      const tokens = attempts.map(({ turnstile_token }) => turnstile_token);
      assert.equal(tokens.length, 3);
      assert.ok(tokens.every((token) => token.startsWith('admin_login-')));
      assert.equal(new Set(tokens).size, 3);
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
