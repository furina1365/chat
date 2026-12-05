const assert = require('node:assert/strict');
const { chromium } = require('playwright-core');

const [executablePath, httpPort, httpsPort] = process.argv.slice(2);

async function signedInThroughProxy(browser, base, secure, username, allowedOrigin) {
  const context = await browser.newContext({ ignoreHTTPSErrors: true });
  try {
    const page = await context.newPage();
    await page.goto(base);
    const result = await page.evaluate(async ({ username }) => {
      const headers = { 'Content-Type': 'application/json', 'X-Chat-Request': '1' };
      const credentials = { username, password: 'isolated proxy fixture password' };
      const register = await fetch('/api/auth/register', {
        headers, method: 'POST', body: JSON.stringify(credentials),
      });
      const logout = await fetch('/api/auth/logout', { headers, method: 'POST', body: '{}' });
      const login = await fetch('/api/auth/login', {
        headers, method: 'POST', body: JSON.stringify({
          identifier: credentials.username, password: credentials.password,
        }),
      });
      const me = await fetch('/api/auth/me');
      const models = await fetch('/api/models');
      return {
        statuses: [register.status, logout.status, login.status, me.status, models.status],
        username: (await me.json()).user.username,
        models: (await models.json()).models,
      };
    }, { username });
    assert.deepEqual(result.statuses, [201, 200, 200, 200, 200]);
    assert.equal(result.username, username);
    assert.deepEqual(result.models, [{ provider: 'local-test', model: 'origin-fixture' }]);
    const cookie = (await context.cookies(base)).find(({ name }) => name === 'example_chat_session');
    assert.ok(cookie);
    assert.equal(cookie.secure, secure);
    assert.equal(cookie.httpOnly, true);
    assert.equal(cookie.sameSite, 'Lax');
    assert.equal(cookie.path, '/');
    if (allowedOrigin) {
      await page.goto(allowedOrigin);
      const crossOrigin = await page.evaluate(async (target) => {
        const me = await fetch(target + '/api/auth/me', { credentials: 'include' });
        const conversation = await fetch(target + '/api/conversations', {
          method: 'POST', credentials: 'include',
          headers: { 'Content-Type': 'application/json', 'X-Chat-Request': '1' },
          body: JSON.stringify({ title: 'allowlisted origin' }),
        });
        return {
          statuses: [me.status, conversation.status],
          username: (await me.json()).user?.username,
          title: (await conversation.json()).conversation?.title,
        };
      }, base);
      assert.deepEqual(crossOrigin, {
        statuses: [200, 201], username, title: 'allowlisted origin',
      });
    }
  } finally {
    await context.close();
  }
}

async function rejectedPreflight(browser, source, target) {
  const context = await browser.newContext({ ignoreHTTPSErrors: true });
  try {
    const page = await context.newPage();
    await page.goto(source);
    const allowed = await page.evaluate(async (target) => {
      try {
        await fetch(target, {
          method: 'POST', credentials: 'include',
          headers: { 'Content-Type': 'application/json', 'X-Chat-Request': '1' },
          body: '{}',
        });
        return true;
      } catch {
        return false;
      }
    }, target);
    assert.equal(allowed, false);
  } finally {
    await context.close();
  }
}

async function main() {
  const browser = await chromium.launch({ executablePath, headless: true, args: [
    '--no-proxy-server',
    '--host-resolver-rules=MAP *.example.test 127.0.0.1, MAP outside.test 127.0.0.1',
  ] });
  try {
    const https = `https://chat.example.test:${httpsPort}`;
    await signedInThroughProxy(browser, `http://localhost:${httpPort}`, false, 'nginx_http_fixture');
    await signedInThroughProxy(browser, https, true, 'nginx_tls_fixture', `https://allowed.example.test:${httpsPort}`);
    await rejectedPreflight(browser, `https://other.example.test:${httpsPort}`, https + '/api/auth/login');
    await rejectedPreflight(browser, `https://outside.test:${httpsPort}`, https + '/api/auth/login');
  } finally {
    await browser.close();
  }
}

main().catch((error) => {
  process.stderr.write(error.stack + '\n');
  process.exitCode = 1;
});
