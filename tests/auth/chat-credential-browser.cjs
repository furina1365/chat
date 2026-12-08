const assert = require('node:assert/strict');
const { randomBytes } = require('node:crypto');
const { setTimeout: delay } = require('node:timers/promises');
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
      if (options.action === 'chat_credential') {
        widget.style.width = options.size === 'compact' ? '150px' : 'max(100%, 300px)';
      }
      if (options.action === 'chat_credential' && window.chatTestAutomaticVerification) {
        container.append(widget);
        queueMicrotask(() => options.callback(crypto.randomUUID()));
        return widget.id;
      }
      if (options.action === 'chat_credential' && window.chatTestAwaitingInteraction) {
        widget.hidden = options.appearance === 'interaction-only';
        widget.addEventListener('test-turnstile-interactive', () => {
          widget.hidden = false;
          options['before-interactive-callback']?.();
        }, { once: true });
      } else {
        options['before-interactive-callback']?.();
      }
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
    if (path === '/api/auth/chat-credential' && request.method() === 'POST') trace.signed += 1;
    if (path === '/api/chat') {
      const body = request.postDataJSON();
      assert.equal(Object.hasOwn(body, 'chat_credential'), false);
      assert.ok(request.headers()['x-chat-session']);
      trace.chat.push({ body });
    }
    if (path === '/api/chat/stop') trace.stop.push(request.postDataJSON());
  });
  await configure?.(page);
  await page.goto(url, { waitUntil: 'domcontentloaded' });
  if (waitForPrompt) await completeEntry(page);
  return { page, trace };
}

async function completeEntry(page) {
  const prompt = page.locator('#prompt:enabled:visible');
  const entry = page.locator('#chat-entry').getByRole('button', { name: '通过测试验证', exact: true });
  await prompt.or(entry).first().waitFor();
  if (await entry.isVisible()) await entry.click();
  await prompt.waitFor();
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

async function withPendingCredentialPost(page, check, finish = (route) => route.continue()) {
  let release;
  const pending = new Promise((resolve) => { release = resolve; });
  const endpoint = '**/api/auth/chat-credential';
  const delayPost = async (route) => {
    if (route.request().method() !== 'POST') return route.fallback();
    await pending;
    await finish(route);
  };
  await page.route(endpoint, delayPost);
  try {
    const submitted = page.waitForRequest((request) => request.method() === 'POST'
      && new URL(request.url()).pathname === '/api/auth/chat-credential');
    await Promise.all([submitted, challenge(page)]);
    await check();
  } finally {
    release();
    await page.unroute(endpoint, delayPost);
  }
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

async function entryBeforeChat(context) {
  const { page, trace } = await openPage(context, false, (tab) => tab.addInitScript(() => {
    window.chatTestAwaitingInteraction = true;
  }), false);
  const entry = page.locator('#chat-entry');
  const widget = entry.locator('#chat-turnstile-widget > div');
  const notice = entry.locator('#chat-turnstile-status');
  await widget.waitFor({ state: 'attached', timeout: 2500 });
  assert.ok(await widget.isVisible(), 'Turnstile should be visible before it asks for interaction');
  assert.equal(await page.locator('#prompt').isVisible(), false);
  assert.equal(trace.signed, 0);
  assert.equal(trace.chat.length, 0);
  await widget.dispatchEvent('test-turnstile-interactive');
  assert.equal(await notice.textContent(), '');
  assert.equal(await notice.evaluate((element) => getComputedStyle(element).display), 'none');

  await withPendingCredentialPost(page, async () => {
    assert.ok(await widget.isVisible(), 'Turnstile should remain visible while credential issuance is pending');
    assert.equal(await notice.textContent(), '');
    assert.equal(await page.locator('#prompt').isVisible(), false);
    assert.equal(trace.chat.length, 0);
  });
  await page.locator('#prompt:enabled:visible').waitFor();
  await entry.waitFor({ state: 'hidden' });
  await page.locator('#chat-turnstile-widget > div').waitFor({ state: 'detached' });
  await send(page, 'first message after entry verification');
  await reply(page);
  assert.equal(trace.chat.length, 1);
  assert.equal(trace.signed, 1);
  await page.close();
}

async function entryFitsNarrowViewport(context) {
  const { page, trace } = await openPage(context, false,
    (tab) => tab.setViewportSize({ width: 320, height: 640 }), false);
  const container = page.locator('#chat-entry #chat-turnstile-widget');
  const widget = container.locator('div').first();
  await widget.waitFor();
  const [widgetBox, containerBox] = await Promise.all([widget.boundingBox(), container.boundingBox()]);
  assert.ok(widgetBox && containerBox);
  assert.equal(widgetBox.width, 150, 'The narrow entry should render the compact Turnstile widget');
  assert.ok(widgetBox.x >= containerBox.x && widgetBox.x + widgetBox.width <= containerBox.x + containerBox.width);
  await completeEntry(page);
  await send(page, 'first message on a narrow screen');
  await reply(page);
  assert.equal(trace.signed, 1);
  assert.equal(trace.chat.length, 1);
  await page.close();
}

async function entryLoadsAndVerifiesAutomatically(context) {
  let releaseSdk;
  const sdkReady = new Promise((resolve) => { releaseSdk = resolve; });
  const { page, trace } = await openPage(context, false, async (tab) => {
    await tab.addInitScript(() => { window.chatTestAutomaticVerification = true; });
    await tab.route(SDK, async (route) => {
      await sdkReady;
      await route.fallback();
    });
  }, false);
  const entry = page.locator('#chat-entry');
  try {
    await entry.getByText('正在加载人机验证…', { exact: true }).waitFor({ timeout: 5000 });
    assert.equal(await entry.locator('#chat-turnstile-widget > div').count(), 0);
    assert.equal(await page.locator('#prompt').isVisible(), false);
    assert.equal(trace.signed, 0);
  } finally {
    releaseSdk();
  }
  await page.locator('#prompt:enabled:visible').waitFor({ timeout: 5000 });
  await entry.waitFor({ state: 'hidden' });
  assert.equal(trace.signed, 1);
  await send(page, 'first message after automatic entry verification');
  await reply(page);
  assert.equal(trace.chat.length, 1);
  await page.close();
}

async function entryRetriesCredentialStatus(context) {
  const { page, trace } = await openPage(context, false, (tab) =>
    tab.route('**/api/auth/chat-credential', (route) => route.abort(), { times: 1 }), false);
  const entry = page.locator('#chat-entry');
  const retry = entry.locator('#chat-turnstile-retry');
  const verify = entry.getByRole('button', { name: '通过测试验证', exact: true });
  await entry.getByText('无法连接服务，请重试。', { exact: true }).waitFor({ timeout: 5000 });
  assert.equal(await verify.isVisible(), false);
  assert.equal(await page.locator('#prompt').isVisible(), false);
  assert.equal(trace.signed, 0);
  assert.equal(trace.chat.length, 0);

  await retry.click();
  await verify.waitFor();
  assert.equal(await retry.isVisible(), false);
  assert.equal(await page.locator('#prompt').isVisible(), false);
  await completeEntry(page);
  await send(page, 'first message after retrying the credential status check');
  await reply(page);
  assert.equal(trace.signed, 1);
  assert.equal(trace.chat.length, 1);
  await page.close();
}

async function entryRetriesVerification(context) {
  const { page, trace } = await openPage(context, false, undefined, false);
  const entry = page.locator('#chat-entry');
  const widget = entry.locator('#chat-turnstile-widget > div');
  const retry = entry.locator('#chat-turnstile-retry');
  for (const [action, error, posts] of [
    ['模拟验证超时', /人机验证超时/, 0],
    ['模拟验证服务不可用', /验证服务暂不可用/, 1],
  ]) {
    await challenge(page, action);
    await entry.getByText(error).waitFor();
    await widget.waitFor({ state: 'detached' });
    assert.equal(await page.locator('#prompt').isVisible(), false);
    assert.equal(trace.signed, posts);
    assert.equal(trace.chat.length, 0);
    await retry.click();
    await widget.waitFor();
    assert.equal(await retry.isVisible(), false);
  }
  await challenge(page);
  await page.locator('#prompt:enabled:visible').waitFor();
  await send(page, 'first message after retrying entry verification');
  await reply(page);
  assert.equal(trace.signed, 2);
  assert.equal(trace.chat.length, 1);
  await page.close();
}

async function entryRecoversAfterLostCredentialResponse(context) {
  const { page, trace } = await openPage(context, false, undefined, false);
  const entry = page.locator('#chat-entry');
  const verify = entry.getByRole('button', { name: '通过测试验证', exact: true });
  await verify.waitFor();
  let issuanceStatus;
  await page.route('**/api/auth/chat-credential', async (route) => {
    const response = await route.fetch();
    issuanceStatus = response.status();
    await route.abort();
  }, { times: 1 });
  await verify.click();
  await entry.getByText('无法连接服务，请重试。', { exact: true }).waitFor();
  await verify.waitFor({ state: 'detached' });
  assert.equal(issuanceStatus, 200);
  assert.equal(await page.locator('#prompt').isVisible(), false);
  assert.equal(trace.chat.length, 0);

  const [credential] = await Promise.all([
    page.waitForResponse((response) => response.request().method() === 'GET'
      && new URL(response.url()).pathname === '/api/auth/chat-credential'),
    entry.locator('#chat-turnstile-retry').click(),
  ]);
  assert.equal(credential.status(), 200);
  assert.ok((await credential.json()).remaining_generations > 0);
  await page.locator('#prompt:enabled:visible').waitFor({ timeout: 5000 });
  await entry.waitFor({ state: 'hidden' });
  await send(page, 'first message after recovering the issued credential');
  await reply(page);
  assert.equal(trace.signed, 1);
  assert.equal(trace.chat.length, 1);
  await page.close();
}

async function entryUsesSharedCredentialWhileIssuanceIsPending(context) {
  const first = await openPage(context, false, undefined, false);
  const second = await openPage(context, false, undefined, false);
  const entry = first.page.locator('#chat-entry');
  const prompt = first.page.locator('#prompt:enabled:visible');
  await withPendingCredentialPost(first.page, async () => {
    await entry.waitFor();
    assert.equal(await prompt.isVisible(), false);
    await completeEntry(second.page);
    await prompt.waitFor({ timeout: 3000 });
    await entry.waitFor({ state: 'hidden' });
    await first.page.locator('#chat-turnstile-widget > div').waitFor({ state: 'detached' });
  }, (route) => route.abort());
  await send(first.page, 'the other tab verified while this one was waiting');
  await reply(first.page);
  assert.equal(first.trace.signed, 1);
  assert.equal(second.trace.signed, 1);
  assert.equal(first.trace.chat.length, 1);
  await Promise.all([first.page.close(), second.page.close()]);
}

async function entryReusesAnotherTabsRenewal(context) {
  const first = await openPage(context, false, undefined, false);
  const second = await openPage(context, false, undefined, false);
  await first.page.locator('#chat-entry #chat-turnstile-widget button').first().waitFor();
  await second.page.locator('#chat-entry #chat-turnstile-widget button').first().waitFor();
  await challenge(second.page);
  await second.page.locator('#prompt:enabled').waitFor();
  await first.page.locator('#prompt:enabled').waitFor({ timeout: 3000 });
  assert.equal(first.trace.signed, 0);
  await send(first.page, 'the other tab already verified');
  await reply(first.page);
  assert.equal(first.trace.chat.length, 1);
  await Promise.all([first.page.close(), second.page.close()]);
}

async function entryKeepsTheBrowserHistoryDestination(context) {
  const { page } = await openPage(context);
  await send(page, 'conversation before the entry gate');
  await reply(page);
  const firstPath = new URL(page.url()).pathname;
  await page.locator('#new-chat').click();
  await send(page, 'conversation used to exhaust the grant');
  await reply(page);
  await page.reload();
  await page.locator('#chat-entry #chat-turnstile-widget button').first().waitFor();
  await page.evaluate((priorPath) => {
    const currentPath = location.pathname;
    history.replaceState(null, '', priorPath);
    history.pushState(null, '', currentPath);
    history.back();
  }, firstPath);
  await page.waitForURL(new URL(firstPath, url).href);
  await challenge(page);
  await page.locator('#messages .user').getByText('conversation before the entry gate', { exact: true }).waitFor();
  assert.equal(new URL(page.url()).pathname, firstPath);
  await page.close();
}

async function sendWhileStatusIsStale(context) {
  const first = await openPage(context);
  await send(first.page, 'use first generation before the stale check');
  await reply(first.page);
  const second = await openPage(context);

  let releaseStatus;
  const release = new Promise((resolve) => { releaseStatus = resolve; });
  let capturedStatus;
  const captured = new Promise((resolve) => { capturedStatus = resolve; });
  await first.page.route('**/api/auth/chat-credential', async (route) => {
    const response = await route.fetch();
    const body = await response.json();
    capturedStatus(body);
    await release;
    await route.fulfill({ response });
  }, { times: 1 });
  await first.page.evaluate(() => document.dispatchEvent(new Event('visibilitychange')));
  assert.equal((await captured).remaining_generations, 1);

  try {
    await send(second.page, 'use the last generation in the other tab');
    await reply(second.page);
    await send(first.page, 'continue after stale credential status');
    await status(first.page, /验证通过后发送/);
  } finally {
    releaseStatus();
  }
  await challenge(first.page);
  await reply(first.page);
  const attempts = first.trace.chat.filter(({ body }) => body.content === 'continue after stale credential status');
  assertSameRequest(attempts);
  assert.equal(await first.page.locator('#messages .user').getByText('continue after stale credential status').count(), 1);
  await Promise.all([first.page.close(), second.page.close()]);
}

async function windowsAndDraft(context) {
  const a = await openPage(context, true, undefined, false);
  await a.page.locator('#chat-entry').getByText(/无法加载人机验证/).waitFor();
  assert.equal(await a.page.locator('#prompt').isVisible(), false);
  assert.equal(a.trace.chat.length, 0);
  a.trace.sdkBlocked = false;
  await a.page.locator('#chat-turnstile-retry').click();
  await completeEntry(a.page);
  await send(a.page, 'first window');
  await reply(a.page);
  assert.equal(a.trace.signed, 1);

  const b = await openPage(context);
  await b.page.evaluate(() => { window.chatTestAwaitingInteraction = true; });
  await send(b.page, 'second window');
  await reply(b.page);
  const inline = b.page.locator('#chat-verification-inline');
  const widget = inline.locator('#chat-turnstile-widget > div');
  await widget.waitFor({ state: 'attached' });
  assert.equal(await widget.isVisible(), false, 'Automatic renewal should wait for Turnstile to request interaction');
  assert.ok(await b.page.locator('#prompt:enabled').isVisible());
  await widget.dispatchEvent('test-turnstile-interactive');
  await inline.getByText('请完成人机验证。', { exact: true }).waitFor();
  await inline.getByRole('button', { name: '通过测试验证', exact: true }).waitFor();
  assert.equal(b.trace.signed, 0);
  await b.page.reload();
  await b.page.locator('#chat-entry').waitFor();
  assert.equal(await b.page.locator('#prompt').isVisible(), false);
  await completeEntry(b.page);
  await send(b.page, 'after refreshing B');
  await reply(b.page);
  assert.equal(b.trace.signed, 1);

  await a.page.reload();
  await send(a.page, 'A uses remaining credential');
  await reply(a.page);
  assert.equal(a.trace.signed, 1);

  const text = 'preserve original draft';
  await send(a.page, text);
  await status(a.page, /验证通过后发送/);
  await a.page.locator('#stop').click();
  await status(a.page, /已取消发送/);
  assert.equal(await a.page.locator('#prompt').inputValue(), text);
  assert.equal(a.trace.stop.length, 0);
  assert.equal(await a.page.locator('#messages .user').getByText(text, { exact: true }).count(), 0);
  await a.page.locator('#retry').click();
  await status(a.page, /验证通过后发送/);
  await challenge(a.page, '模拟验证超时');
  await status(a.page, /人机验证超时/);
  assert.equal(await a.page.locator('#prompt').inputValue(), text);
  await a.page.locator('#retry').click();
  await status(a.page, /验证通过后发送/);
  await challenge(a.page, '模拟验证服务不可用');
  await status(a.page, /验证服务暂不可用/);
  assert.equal(await a.page.locator('#prompt').inputValue(), text);
  await a.page.locator('#retry').click();
  await status(a.page, /验证通过后发送/);
  await a.page.locator('#prompt').fill('draft for the next message');
  await challenge(a.page);
  await reply(a.page);
  const attempts = a.trace.chat.filter(({ body }) => body.content === text);
  assertSameRequest(attempts);
  assert.equal(attempts.length, 5);
  assert.equal(await a.page.locator('#prompt').inputValue(), 'draft for the next message');
  assert.equal(await a.page.locator('#messages .user').getByText(text, { exact: true }).count(), 1);
  await Promise.all([a.page.close(), b.page.close()]);
}

async function automaticRenewal(context) {
  const { page, trace } = await openPage(context);
  await send(page, 'first automatic renewal use');
  await reply(page);
  await page.evaluate(() => { window.chatTestAutomaticVerification = true; });
  const renewal = page.waitForResponse((response) => response.request().method() === 'POST'
    && new URL(response.url()).pathname === '/api/auth/chat-credential');
  await send(page, 'last automatic renewal use');
  assert.equal((await renewal).status(), 200);
  await reply(page);
  await page.waitForFunction(() => document.querySelector('#chat-turnstile').hidden);
  assert.equal(trace.signed, 2);
  assert.equal(await page.locator('#chat-turnstile').isVisible(), false);
  await send(page, 'after automatic renewal');
  await reply(page);
  assert.equal(trace.chat.length, 3);
  await page.close();
}

async function replyActions(context) {
  const { page, trace } = await openPage(context);
  await send(page, 'browser-capped');
  await reply(page);
  const regenerate = page.locator('.regenerate-button:visible');
  const continuation = page.getByRole('button', { name: '继续生成', exact: true });
  await regenerate.click();
  await reply(page);
  assert.equal(trace.signed, 1);

  const startContinue = trace.chat.length;
  const originalReplyId = await page.locator('#messages .assistant').last().getAttribute('data-message-id');
  await continuation.click();
  await status(page, /验证通过后生成/);
  await page.locator('#stop').click();
  await status(page, /已取消生成/);
  assert.equal(await page.locator('#messages .assistant').last().getAttribute('data-message-id'), originalReplyId);
  await continuation.click();
  await status(page, /验证通过后生成/);
  await challenge(page);
  await reply(page, 'answeranswer');
  assertSameRequest(trace.chat.slice(startContinue));
  assert.equal(await page.locator('#messages .assistant').last().getAttribute('data-message-id'), originalReplyId);

  await regenerate.click();
  await reply(page);
  const startRegenerate = trace.chat.length;
  await regenerate.click();
  await status(page, /验证通过后生成/);
  await page.locator('#stop').click();
  await status(page, /已取消生成/);
  await regenerate.click();
  await status(page, /验证通过后生成/);
  await challenge(page);
  await reply(page);
  assertSameRequest(trace.chat.slice(startRegenerate));
  assert.equal(await page.locator('#messages .user').count(), 1);
  await page.close();
}

async function replayAfterLostResponse(context) {
  const { page, trace } = await openPage(context);
  await page.route('**/api/chat', async (route) => {
    const response = await route.fetch();
    assert.equal(response.status(), 200);
    await route.abort();
  }, { times: 1 });
  await send(page, 'response-lost');
  await status(page, /连接已断开/);
  assert.equal(await page.locator('#prompt').inputValue(), 'response-lost');
  await page.locator('#chat-verification-inline #chat-turnstile:visible').waitFor();
  await page.locator('#retry').click();
  await reply(page);
  assertSameRequest(trace.chat);
  assert.equal(trace.chat.length, 2);
  assert.equal(trace.signed, 1);
  assert.equal(await page.locator('#messages .user').count(), 1);
  assert.equal(await page.locator('#messages .assistant').count(), 1);
  await page.close();
}

async function continuationAfterLostTerminalEvent(context) {
  const { page, trace } = await openPage(context);
  await send(page, 'browser-capped');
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
  await reply(page);
  await send(page, 'use last admission');
  await reply(page);
  const firstAttempt = trace.chat.length;
  await page.route('**/api/chat', (route) => route.abort(), { times: 1 });
  await send(page, 'retry after exhausting the session credential');
  await status(page, /连接已断开/);
  await page.locator('#retry').click();
  await status(page, /验证通过后发送/);
  await challenge(page);
  await reply(page);
  assertSameRequest(trace.chat.slice(firstAttempt));
  assert.equal(trace.chat.length - firstAttempt, 3);
  assert.equal(trace.signed, 2);
  await page.close();
}

async function entryUsesTheCredentialStatusConfig(context) {
  let releaseConfig;
  const delayedConfig = new Promise((resolve) => { releaseConfig = resolve; });
  const { page, trace } = await openPage(context, false, (page) => page.route('**/api/auth/config', async (route) => {
    const response = await route.fetch();
    await delayedConfig;
    const config = await response.json();
    config.turnstile = { enabled: false, site_key: '' };
    await route.fulfill({ response, json: config });
  }), false);
  try {
    await page.locator('#chat-entry #chat-turnstile-widget button').first().waitFor();
    await challenge(page);
    await page.locator('#prompt:enabled').waitFor();
  } finally {
    releaseConfig();
  }
  await send(page, 'first message despite delayed public config');
  await reply(page);
  assert.equal(trace.chat.length, 1);
  assert.equal(trace.signed, 1);
  await page.close();
}

async function retryAfterAdmissionRollback(context) {
  const { page, trace } = await openPage(context);
  await page.route('**/api/chat', (route) => route.abort(), { times: 1 });
  await send(page, 'retry after admission rollback');
  await status(page, /连接已断开/);
  await page.route('**/api/chat', (route) => route.fulfill({
    status: 409, json: { code: 'chat_request_in_progress', error: '原请求仍在处理，请稍后重试。' },
  }), { times: 1 });
  await page.locator('#retry').click();
  await status(page, /原请求仍在处理/);
  await page.locator('#retry').click();
  await reply(page);
  assert.equal(trace.chat.length, 3);
  assertSameRequest(trace.chat);
  await page.close();
}

async function expiryDuringStream(context, stop) {
  const { page, trace } = await openPage(context);
  const started = Date.now();
  await send(page, stop ? 'stop-after-expiry' : 'finish-after-expiry');
  await answer(page).getByText('answer', { exact: true }).waitFor();
  await page.locator('#chat-verification-inline #chat-turnstile:visible').waitFor();
  if (stop) {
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

async function entryRechecksExpiredCredential(context) {
  const { page, trace } = await openPage(context);
  const statusUrl = new URL('api/auth/chat-credential', url).href;
  const statusRequest = { headers: { 'X-Chat-Request': '1' } };
  const active = await context.request.get(statusUrl, statusRequest);
  assert.equal(active.status(), 200);
  const { remaining_generations: remaining, expires_in_ms: expiresIn } = await active.json();
  assert.ok(remaining > 0 && expiresIn > 0);
  assert.equal(trace.chat.length, 0);

  await delay(expiresIn + 100);
  const expired = await context.request.get(statusUrl, statusRequest);
  assert.equal(expired.status(), 200);
  assert.equal((await expired.json()).remaining_generations, 0);
  assert.equal(trace.signed, 1);

  await page.reload({ waitUntil: 'domcontentloaded' });
  const entry = page.locator('#chat-entry');
  await entry.getByRole('button', { name: '通过测试验证', exact: true }).waitFor({ timeout: 5000 });
  assert.equal(await page.locator('#prompt').isVisible(), false);
  await completeEntry(page);
  await send(page, 'first message after the previous credential expired');
  await reply(page);
  assert.equal(trace.signed, 2);
  assert.equal(trace.chat.length, 1);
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
    await run(entryBeforeChat);
    await run(entryFitsNarrowViewport);
    await run(entryLoadsAndVerifiesAutomatically);
    await run(entryRetriesCredentialStatus);
    await run(entryRetriesVerification);
    await run(entryRecoversAfterLostCredentialResponse);
    await run(entryUsesSharedCredentialWhileIssuanceIsPending);
    await run(entryReusesAnotherTabsRenewal);
    await run(entryKeepsTheBrowserHistoryDestination);
    await run(sendWhileStatusIsStale);
    await run(windowsAndDraft);
    await run(automaticRenewal);
    await run(continuationAfterLostTerminalEvent);
    await run(retryWithExhaustedCredential);
    await run(entryUsesTheCredentialStatusConfig);
    await run(retryAfterAdmissionRollback);
    await run(replyActions);
    await run(replayAfterLostResponse);
    await Promise.all([
      run((context) => expiryDuringStream(context, false)),
      run((context) => expiryDuringStream(context, true)),
      run(entryRechecksExpiredCredential),
    ]);
  } finally {
    await browser.close();
  }
}

main().catch((error) => {
  console.error(error);
  process.exitCode = 1;
});
