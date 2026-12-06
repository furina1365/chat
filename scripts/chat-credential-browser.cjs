const assert = require('node:assert/strict');
const { randomBytes } = require('node:crypto');
const { chromium } = require('playwright-core');

const [url, executablePath, ttl, sessionUrl] = process.argv.slice(2);
const SDK = 'https://challenges.cloudflare.com/turnstile/v0/api.js?render=explicit';

function installTurnstileFixture() {
  const script = document.currentScript;
  const loadedAsync = Boolean(script && (script.async || script.defer));
  window.turnstile = {
    ready(callback) {
      if (loadedAsync) {
        throw new Error('[Cloudflare Turnstile] Remove async/defer from the Turnstile api.js script tag before using turnstile.ready().');
      }
      queueMicrotask(callback);
    },
    render(container, options) {
      const widget = document.createElement('div');
      widget.id = crypto.randomUUID();
      for (const [label, action] of [
        ['通过测试验证', () => options.callback(`${options.action === 'chat_credential' ? '' : options.action + '-'}${crypto.randomUUID()}`)],
        ['模拟验证超时', options['timeout-callback']],
        ['模拟验证服务不可用', () => options.callback('unavailable')],
      ]) {
        const button = document.createElement('button');
        button.type = 'button';
        button.textContent = label;
        button.addEventListener('click', action);
        widget.append(button);
      }
      container.append(widget);
      return widget.id;
    },
    remove: (id) => document.getElementById(id)?.remove(),
  };
}

async function openPage(context, sdkBlocked = false, configure, waitForPrompt = true) {
  const page = await context.newPage();
  const trace = { registrations: 0, logins: 0, signed: 0, chat: [], stop: [], sdkBlocked };
  await page.route(SDK, (route) => trace.sdkBlocked
    ? route.abort('failed')
    : route.fulfill({ contentType: 'text/javascript', body: `(${installTurnstileFixture})();` }));
  page.on('request', (request) => {
    const path = new URL(request.url()).pathname;
    if (path === '/api/auth/register') trace.registrations += 1;
    if (path === '/api/auth/login') trace.logins += 1;
    if (path === '/api/auth/chat-credential') trace.signed += 1;
    if (path === '/api/chat') {
      const body = request.postDataJSON();
      assert.equal(Object.hasOwn(body, 'chat_credential'), false);
      assert.ok(request.headers()['x-chat-session']);
      trace.chat.push({ body });
    }
    if (path === '/api/chat/stop') trace.stop.push(request.postDataJSON());
  });
  await configure?.(page);
  await page.goto(url);
  if (waitForPrompt) await page.locator('#prompt:enabled').waitFor();
  return { page, trace };
}

async function send(page, content) {
  await page.locator('#prompt').fill(content);
  await page.locator('#send').click();
}

async function idle(page) {
  await page.locator('#messages[aria-busy="false"]').waitFor();
}

function challenge(page, label = '通过测试验证') {
  return page.locator('#chat-turnstile').getByRole('button', { name: label, exact: true }).click();
}

function status(page, pattern) {
  return page.locator('#status').getByText(pattern).waitFor();
}

function answer(page) {
  return page.locator('#messages .assistant .message-content').last();
}

async function reply(page, expected = 'answer') {
  await answer(page).getByText(expected, { exact: true }).waitFor();
  await idle(page);
}

function assertSameRequest(attempts) {
  assert.ok(attempts.length >= 2);
  for (const { body } of attempts) assert.deepEqual(body, attempts[0].body);
}

async function registerAndSend(context) {
  const { page, trace } = await openPage(context, false, undefined, false);
  const username = `browser_${randomBytes(8).toString('hex')}`;
  const password = process.env.CHAT_BROWSER_TEST_PASSWORD;
  await page.locator('#landing-login').click();
  await page.locator('#auth-switch').click();
  await page.locator('#auth-username').fill(username);
  await page.locator('#auth-password').fill(password);
  await page.locator('#auth-confirm').fill(password);
  if (ttl !== 'off') {
    await page.locator('#auth-turnstile').getByRole('button', { name: '通过测试验证', exact: true }).click();
  } else {
    assert.equal(await page.locator('#auth-turnstile').isVisible(), false);
  }
  await page.locator('#auth-submit').click();
  await page.locator('#prompt:enabled').waitFor({ timeout: 5000 });
  assert.equal(trace.registrations, 1);
  assert.equal(trace.logins, 0);

  const content = '123456789012345678901234567🙂你好';
  const creation = page.waitForResponse((response) => response.request().method() === 'POST'
    && new URL(response.url()).pathname === '/api/conversations');
  await send(page, content);
  const created = await creation;
  const result = await created.json();
  assert.equal(created.status(), 201, result.error);
  await reply(page);
  await page.getByRole('button', { name: '123456789012345678901234567🙂', exact: true }).waitFor();
  await page.locator('#messages .user').getByText(content, { exact: true }).waitFor();
  assert.equal(trace.chat.length, 1);
  assert.equal(trace.chat[0].body.content, content);
  assert.equal(trace.signed, 0);
}

async function windowsAndDraft(context) {
  const a = await openPage(context, true);
  await send(a.page, 'first window');
  await status(a.page, /无法加载人机验证/);
  assert.equal(await a.page.locator('#prompt').inputValue(), 'first window');
  assert.equal(a.trace.chat.length, 1);
  a.trace.sdkBlocked = false;
  await a.page.locator('#retry').click();
  await challenge(a.page);
  await reply(a.page);
  assert.equal(a.trace.signed, 1);

  const b = await openPage(context);
  await send(b.page, 'second window');
  await reply(b.page);
  assert.equal(b.trace.signed, 0);
  await b.page.reload();
  await send(b.page, 'after refreshing B');
  await challenge(b.page);
  await reply(b.page);
  assert.equal(b.trace.signed, 1);

  await a.page.reload();
  await send(a.page, 'A uses remaining credential');
  await reply(a.page);
  assert.equal(a.trace.signed, 1);

  const text = 'preserve original draft';
  await send(a.page, text);
  await a.page.locator('#chat-turnstile-status').getByText(/完成人机验证/).waitFor();
  await a.page.keyboard.press('Escape');
  await status(a.page, /已取消人机验证/);
  assert.equal(await a.page.locator('#prompt').inputValue(), text);
  await a.page.locator('#retry').click();
  await challenge(a.page, '模拟验证超时');
  await status(a.page, /人机验证超时/);
  assert.equal(await a.page.locator('#prompt').inputValue(), text);
  await a.page.locator('#retry').click();
  await challenge(a.page, '模拟验证服务不可用');
  await status(a.page, /验证服务暂不可用/);
  assert.equal(await a.page.locator('#prompt').inputValue(), text);
  await a.page.locator('#retry').click();
  await challenge(a.page);
  await reply(a.page);
  const attempts = a.trace.chat.filter(({ body }) => body.content === text);
  assertSameRequest(attempts);
  assert.equal(attempts.length, 5);
  assert.equal(await a.page.locator('#prompt').inputValue(), '');
  assert.equal(await a.page.locator('#messages .user').getByText(text, { exact: true }).count(), 1);
  await Promise.all([a.page.close(), b.page.close()]);
}

async function replyActions(context) {
  const { page, trace } = await openPage(context);
  await send(page, 'browser-capped');
  await challenge(page);
  await reply(page);
  const regenerate = page.locator('.regenerate-button:visible');
  const continuation = page.getByRole('button', { name: '继续生成', exact: true });
  await regenerate.click();
  await reply(page);
  assert.equal(trace.signed, 1);

  const startContinue = trace.chat.length;
  const originalReplyId = await page.locator('#messages .assistant').last().getAttribute('data-message-id');
  await continuation.click();
  await challenge(page, '取消');
  await status(page, /已取消人机验证/);
  assert.equal(await page.locator('#messages .assistant').last().getAttribute('data-message-id'), originalReplyId);
  await continuation.click();
  await challenge(page);
  await reply(page, 'answeranswer');
  assertSameRequest(trace.chat.slice(startContinue));
  assert.equal(await page.locator('#messages .assistant').last().getAttribute('data-message-id'), originalReplyId);

  await regenerate.click();
  await reply(page);
  const startRegenerate = trace.chat.length;
  await regenerate.click();
  await challenge(page, '取消');
  await status(page, /已取消人机验证/);
  await regenerate.click();
  await challenge(page);
  await reply(page);
  assertSameRequest(trace.chat.slice(startRegenerate));
  assert.equal(await page.locator('#messages .user').count(), 1);
  await page.close();
}

async function replayAfterLostResponse(context) {
  const { page, trace } = await openPage(context);
  await send(page, 'response-lost');
  await page.locator('#chat-turnstile[open]').waitFor();
  await page.route('**/api/chat', async (route) => {
    const response = await route.fetch();
    assert.equal(response.status(), 200);
    await route.abort();
  }, { times: 1 });
  await challenge(page);
  await status(page, /连接已断开/);
  assert.equal(await page.locator('#prompt').inputValue(), 'response-lost');
  await new Promise((resolve) => setTimeout(resolve, Number(ttl) * 1000 + 250));
  await page.locator('#retry').click();
  await reply(page);
  assertSameRequest(trace.chat);
  assert.equal(trace.chat.length, 3);
  assert.equal(trace.signed, 1);
  assert.equal(await page.locator('#messages .user').count(), 1);
  assert.equal(await page.locator('#messages .assistant').count(), 1);
  await page.close();
}

async function continuationAfterLostTerminalEvent(context) {
  const { page, trace } = await openPage(context);
  await send(page, 'browser-capped');
  await challenge(page);
  await reply(page);
  const firstContinuation = trace.chat.length;
  const continuation = page.getByRole('button', { name: '继续生成', exact: true });
  const meta = {
    user_message_id: await page.locator('#messages .user').last().getAttribute('data-message-id'),
    assistant_message_id: await page.locator('#messages .assistant').last().getAttribute('data-message-id'),
  };
  await page.route('**/api/chat', (route) => route.fulfill({
    contentType: 'text/event-stream', body: `event: meta\ndata: ${JSON.stringify(meta)}\n\n`,
  }), { times: 1 });
  const interrupted = page.waitForResponse((response) => new URL(response.url()).pathname === '/api/chat');
  await continuation.click();
  await interrupted;
  await idle(page);
  await continuation.click();
  await reply(page, 'answeranswer');
  assertSameRequest(trace.chat.slice(firstContinuation));
  assert.equal(trace.chat.length - firstContinuation, 2);
  assert.equal(trace.signed, 1);
  await page.close();
}

async function retryWithExhaustedCredential(context) {
  const { page, trace } = await openPage(context);
  await send(page, 'use first admission');
  await challenge(page);
  await reply(page);
  await send(page, 'use last admission');
  await reply(page);
  const firstAttempt = trace.chat.length;
  await page.route('**/api/chat', (route) => route.abort(), { times: 1 });
  await send(page, 'retry after exhausting the session credential');
  await status(page, /连接已断开/);
  await page.locator('#retry').click();
  await challenge(page);
  await reply(page);
  assertSameRequest(trace.chat.slice(firstAttempt));
  assert.equal(trace.chat.length - firstAttempt, 3);
  assert.equal(trace.signed, 2);
  await page.close();
}

async function refreshStaleChatConfig(context) {
  let configReads = 0;
  const { page, trace } = await openPage(context, false, (page) => page.route('**/api/auth/config', async (route) => {
    const response = await route.fetch();
    const config = await response.json();
    assert.deepEqual(config.turnstile, { enabled: true, site_key: 'fixture-site-key' });
    if (++configReads === 1) config.turnstile.enabled = false;
    await route.fulfill({ response, json: config });
  }));
  await send(page, 'protection enabled after page load');
  await challenge(page);
  await reply(page);
  assert.equal(configReads, 2);
  assertSameRequest(trace.chat);
  assert.equal(trace.chat.length, 2);
  assert.equal(trace.signed, 1);
  await page.close();
}

async function retryAfterAdmissionRollback(context) {
  const { page, trace } = await openPage(context);
  await send(page, 'retry after admission rollback');
  await page.locator('#chat-turnstile[open]').waitFor();
  await page.route('**/api/chat', (route) => route.abort(), { times: 1 });
  await challenge(page);
  await status(page, /连接已断开/);
  await page.route('**/api/chat', (route) => route.fulfill({
    status: 409, json: { code: 'chat_request_in_progress', error: '原请求仍在处理，请稍后重试。' },
  }), { times: 1 });
  await page.locator('#retry').click();
  await status(page, /原请求仍在处理/);
  await page.locator('#retry').click();
  await reply(page);
  assert.equal(trace.chat.length, 4);
  assertSameRequest(trace.chat);
  await page.close();
}

async function expiryDuringStream(context, stop) {
  const { page, trace } = await openPage(context);
  const started = Date.now();
  await send(page, stop ? 'stop-after-expiry' : 'finish-after-expiry');
  const issuance = page.waitForResponse((response) => new URL(response.url()).pathname === '/api/auth/chat-credential');
  await challenge(page);
  assert.equal((await issuance).status(), 200);
  if (stop) {
    await answer(page).getByText('answer', { exact: true }).waitFor();
    await new Promise((resolve) => setTimeout(resolve, Number(ttl) * 1000 + 250));
    await page.locator('#stop').click();
    await reply(page);
    assert.deepEqual(trace.stop, [{
      conversation_id: trace.chat[0].body.conversation_id, request_id: trace.chat[0].body.request_id,
    }]);
    await page.locator('#messages').getByText(/生成已停止/).waitFor();
  } else {
    await reply(page);
    assert.ok(Date.now() - started >= Number(ttl) * 1000);
    assert.equal(await page.locator('#messages .truncated-note').count(), 0);
  }
  assert.equal(trace.signed, 1);
  await page.close();
}

async function main() {
  const browser = await chromium.launch({ executablePath, headless: true });
  try {
    const registrationContext = await browser.newContext();
    try {
      await registerAndSend(registrationContext);
    } finally {
      await registrationContext.close();
    }
    async function run(scenario) {
      const context = await browser.newContext();
      try {
        const login = await context.request.post(new URL('api/auth/login', sessionUrl).href, {
          headers: { 'X-Chat-Request': '1' },
          data: { identifier: process.env.CHAT_BROWSER_TEST_USERNAME, password: process.env.CHAT_BROWSER_TEST_PASSWORD },
        });
        assert.equal(login.status(), 200);
        await scenario(context);
      } finally {
        await context.close();
      }
    }
    if (ttl === 'off') {
      await run(async (context) => {
        const { page, trace } = await openPage(context, true);
        await send(page, 'protection  \t disabled');
        await reply(page);
        assert.equal(await page.locator('.conversation-link[aria-current="page"]').textContent(), 'protection disabled');
        assert.equal(trace.chat.length, 1);
        assert.equal(trace.signed, 0);
      });
      return;
    }
    await run(windowsAndDraft);
    await run(continuationAfterLostTerminalEvent);
    await run(retryWithExhaustedCredential);
    await run(refreshStaleChatConfig);
    await run(retryAfterAdmissionRollback);
    await run(replyActions);
    await run(replayAfterLostResponse);
    await Promise.all([run((context) => expiryDuringStream(context, false)), run((context) => expiryDuringStream(context, true))]);
  } finally {
    await browser.close();
  }
}

main().catch((error) => {
  console.error(error);
  process.exitCode = 1;
});
