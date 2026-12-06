const assert = require('node:assert/strict');
const { chromium } = require('playwright-core');

const [url, executablePath, mode] = process.argv.slice(2);
const username = process.env.CHAT_USERNAME;
const password = process.env.CHAT_PASSWORD;

async function login(page) {
  await page.goto(url);
  await page.locator('#landing-login').click();
  await page.locator('#auth-identifier:visible').waitFor();
  await page.locator('#auth-identifier').fill(username);
  await page.locator('#auth-password').fill(password);
  await page.locator('#auth-submit').click();
  await page.locator('#account-name').getByText(username, { exact: true }).waitFor();
  await page.locator('#model-select:enabled').waitFor();
  await page.locator('#prompt:enabled').waitFor();
}

async function waitReady(page) {
  await page.locator('#model-select:enabled').waitFor();
  await page.locator('#prompt:enabled').waitFor();
}

async function currentSelection(page) {
  const label = (await page.locator('#model-label').textContent()).trim();
  const effortEl = page.locator('#model-effort-label');
  const effortHidden = await effortEl.isHidden();
  const effort = effortHidden ? null : (await effortEl.textContent()).trim();
  return { label, effort };
}

async function expectSelection(page, expectedLabel, expectedEffort = null) {
  try {
    await page.waitForFunction(
      ({ expectedLabel, expectedEffort }) => {
        const label = document.querySelector('#model-label')?.textContent?.trim();
        const effortEl = document.querySelector('#model-effort-label');
        const effort = !effortEl || effortEl.hidden ? null : effortEl.textContent?.trim();
        return label === expectedLabel && effort === expectedEffort;
      },
      { expectedLabel, expectedEffort },
      { timeout: 5000 },
    );
  } catch (error) {
    const actual = await currentSelection(page);
    throw new Error(`expected selection ${JSON.stringify({ label: expectedLabel, effort: expectedEffort })}, got ${JSON.stringify(actual)}`, { cause: error });
  }
  const actual = await currentSelection(page);
  assert.deepEqual(actual, { label: expectedLabel, effort: expectedEffort });
}

async function chooseModel(page, modelTitle, effort = null) {
  const menu = page.locator('#model-menu');
  if (!await menu.evaluate((el) => el.matches(':popover-open'))) {
    await page.locator('#model-select').click();
    await menu.waitFor({ state: 'visible' });
  }
  const options = page.locator('#model-options');
  if (await options.isHidden()) {
    await page.locator('#model-options-toggle').click();
    await options.waitFor({ state: 'visible' });
  }
  await options.getByRole('button', { name: modelTitle, exact: true }).click();
  if (effort !== null) {
    if (!await menu.evaluate((el) => el.matches(':popover-open'))) {
      await page.locator('#model-select').click();
      await menu.waitFor({ state: 'visible' });
    }
    const slider = page.locator('#effort-slider');
    await slider.waitFor({ state: 'visible' });
    const value = effort === 'Max' ? '1' : '0';
    await slider.fill(value);
    await slider.dispatchEvent('input');
  }
  if (await menu.evaluate((el) => el.matches(':popover-open'))) {
    await page.keyboard.press('Escape');
  }
  await expectSelection(page, modelTitle, effort);
}

async function sendAndCapture(page, text, expectedReplyFragment) {
  const chatReqPromise = page.waitForRequest(
    (req) => req.url().endsWith('/api/chat') && req.method() === 'POST',
  );
  const previousCount = await page.locator('.message.assistant').count();
  await page.locator('#prompt').fill(text);
  await page.locator('#send').click();
  const chatReq = await chatReqPromise;
  await page.waitForFunction(
    ({ count, fragment }) => {
      const nodes = [...document.querySelectorAll('.message.assistant:not(.streaming) .message-content')];
      return nodes.length > count && nodes.at(-1)?.textContent?.includes(fragment);
    },
    { count: previousCount, fragment: expectedReplyFragment },
    { timeout: 10000 },
  );
  await waitReady(page);
  return chatReq.postDataJSON();
}

async function regenerateAndCapture(page, expectedReplyFragment) {
  const chatReqPromise = page.waitForRequest(
    (req) => req.url().endsWith('/api/chat') && req.method() === 'POST',
  );
  const donePromise = page.waitForResponse(
    (res) => res.url().includes('/api/conversation?id=') && res.status() === 200,
  );
  await page.locator('.message.assistant').last().locator('.regenerate-button').click();
  const chatReq = await chatReqPromise;
  await donePromise;
  await waitReady(page);
  const content = await page.locator('.message.assistant').last().locator('.message-content').textContent();
  assert.ok(content.includes(expectedReplyFragment), `expected ${expectedReplyFragment} in ${content}`);
  return chatReq.postDataJSON();
}

function conversationIdFromUrl(page) {
  const match = /\/c\/(\d+)$/.exec(new URL(page.url()).pathname);
  assert.ok(match, `expected /c/<id> URL, got ${page.url()}`);
  return match[1];
}

async function runPrimary(browser) {
  const context = await browser.newContext();
  try {
    const page = await context.newPage();
    await login(page);
    await expectSelection(page, 'alpha / default-plain', null);

    // 1. Non-default plain model: send -> reload -> follow-up send -> reload -> regenerate
    await chooseModel(page, 'openai / gpt-alt', null);
    const plainFirst = await sendAndCapture(page, 'plain turn 1', 'reply[gpt-alt|none]: plain turn 1');
    assert.equal(plainFirst.provider, 'openai');
    assert.equal(plainFirst.model, 'gpt-alt');
    assert.equal(plainFirst.reasoning_effort, undefined);
    const plainConvId = conversationIdFromUrl(page);

    await page.reload();
    await waitReady(page);
    await expectSelection(page, 'openai / gpt-alt', null);

    const plainFollowup = await sendAndCapture(page, 'plain turn 2', 'reply[gpt-alt|none]: plain turn 2');
    assert.equal(plainFollowup.provider, 'openai');
    assert.equal(plainFollowup.model, 'gpt-alt');
    assert.equal(plainFollowup.reasoning_effort, undefined);

    await page.reload();
    await waitReady(page);
    await expectSelection(page, 'openai / gpt-alt', null);

    const plainRegen = await regenerateAndCapture(page, 'reply[gpt-alt|none]: plain turn 2');
    assert.equal(plainRegen.provider, 'openai');
    assert.equal(plainRegen.model, 'gpt-alt');
    assert.equal(plainRegen.reasoning_effort, undefined);
    assert.ok(plainRegen.regenerate_message_id);

    // 2. New Chat resets to default model; pick reasoning-effort model + Max -> reload -> send -> reload -> regenerate
    await page.locator('#new-chat').click();
    await waitReady(page);
    await expectSelection(page, 'alpha / default-plain', null);

    await chooseModel(page, 'deepseek / deepseek-v4-pro', 'Max');
    const maxFirst = await sendAndCapture(page, 'max turn 1', 'reply[deepseek-v4-pro|max]: max turn 1');
    assert.equal(maxFirst.provider, 'deepseek');
    assert.equal(maxFirst.model, 'deepseek-v4-pro');
    assert.equal(maxFirst.reasoning_effort, 'max');
    const maxConvId = conversationIdFromUrl(page);

    await page.reload();
    await waitReady(page);
    await expectSelection(page, 'deepseek / deepseek-v4-pro', 'Max');
    // Verify effort slider reflects Max
    await page.locator('#model-select').click();
    await page.locator('#effort-slider:visible').waitFor();
    assert.equal(await page.locator('#effort-slider').inputValue(), '1');
    assert.equal(await page.locator('#effort-slider').getAttribute('aria-valuetext'), 'Max');
    await page.keyboard.press('Escape');

    const maxFollowup = await sendAndCapture(page, 'max turn 2', 'reply[deepseek-v4-pro|max]: max turn 2');
    assert.equal(maxFollowup.provider, 'deepseek');
    assert.equal(maxFollowup.model, 'deepseek-v4-pro');
    assert.equal(maxFollowup.reasoning_effort, 'max');

    await page.reload();
    await waitReady(page);
    await expectSelection(page, 'deepseek / deepseek-v4-pro', 'Max');

    const maxRegen = await regenerateAndCapture(page, 'reply[deepseek-v4-pro|max]: max turn 2');
    assert.equal(maxRegen.provider, 'deepseek');
    assert.equal(maxRegen.model, 'deepseek-v4-pro');
    assert.equal(maxRegen.reasoning_effort, 'max');
    assert.ok(maxRegen.regenerate_message_id);

    // 3. Multi-conversation isolation & New Chat isolation & closing/reopening tab
    await page.getByRole('button', { name: 'plain turn 1', exact: true }).click();
    await waitReady(page);
    await expectSelection(page, 'openai / gpt-alt', null);

    await page.locator('#new-chat').click();
    await waitReady(page);
    await expectSelection(page, 'alpha / default-plain', null);

    await page.getByRole('button', { name: 'max turn 1', exact: true }).click();
    await waitReady(page);
    await expectSelection(page, 'deepseek / deepseek-v4-pro', 'Max');

    const maxUrl = page.url();
    await page.close();
    const reopened = await context.newPage();
    await reopened.goto(maxUrl);
    await waitReady(reopened);
    await expectSelection(reopened, 'deepseek / deepseek-v4-pro', 'Max');

    // 4. Reply version / branch switching follows selected branch's model & effort
    await reopened.locator('#new-chat').click();
    await waitReady(reopened);
    await chooseModel(reopened, 'openai / gpt-alt', null);
    await sendAndCapture(reopened, 'branch question', 'reply[gpt-alt|none]: branch question');
    await chooseModel(reopened, 'deepseek / deepseek-v4-pro', 'Max');
    await regenerateAndCapture(reopened, 'reply[deepseek-v4-pro|max]: branch question');

    await reopened.reload();
    await waitReady(reopened);
    await expectSelection(reopened, 'deepseek / deepseek-v4-pro', 'Max');
    await reopened.locator('.reply-version-count').getByText('2/2', { exact: true }).waitFor();

    await reopened.locator('.reply-version-previous').click();
    await reopened.locator('.reply-version-count').getByText('1/2', { exact: true }).waitFor();
    await waitReady(reopened);
    await expectSelection(reopened, 'openai / gpt-alt', null);

    await reopened.reload();
    await waitReady(reopened);
    await expectSelection(reopened, 'openai / gpt-alt', null);

    await reopened.locator('.reply-version-next').click();
    await reopened.locator('.reply-version-count').getByText('2/2', { exact: true }).waitFor();
    await waitReady(reopened);
    await expectSelection(reopened, 'deepseek / deepseek-v4-pro', 'Max');

    // 5. Concurrent reload where /api/models returns AFTER /api/conversation
    await reopened.goto(maxUrl);
    await waitReady(reopened);
    const convDone = Promise.withResolvers();
    const modelsStarted = Promise.withResolvers();
    const releaseModels = Promise.withResolvers();
    const convPattern = /\/api\/conversation\?id=/;
    const modelsPattern = /\/api\/models$/;
    let modelsHeld = false;
    await reopened.route(convPattern, async (route) => {
      const response = await route.fetch();
      await route.fulfill({ response });
      convDone.resolve();
    });
    await reopened.route(modelsPattern, async (route) => {
      if (!modelsHeld) {
        modelsHeld = true;
        modelsStarted.resolve();
        await releaseModels.promise;
      }
      await route.continue();
    });
    const reloadPromise = reopened.reload();
    try {
      await Promise.all([convDone.promise, modelsStarted.promise]);
      await new Promise((r) => setTimeout(r, 100));
    } finally {
      releaseModels.resolve();
    }
    await reloadPromise;
    await waitReady(reopened);
    await reopened.unroute(convPattern);
    await reopened.unroute(modelsPattern);
    await expectSelection(reopened, 'deepseek / deepseek-v4-pro', 'Max');

    // 6. Manual selection before sending is NOT overwritten by background polling
    const pollConvId = process.env.CHAT_POLL_CONVERSATION_ID;
    const controlUrl = process.env.CHAT_UPSTREAM_CONTROL_URL;
    await reopened.goto(`${url}c/${pollConvId}`);
    await reopened.locator('#model-select:enabled').waitFor();
    // Generating assistant message restores its model (`openai / gpt-alt`)
    await expectSelection(reopened, 'openai / gpt-alt', null);

    // Manually switch to deepseek-v4-pro + Max while reply is still generating
    await chooseModel(reopened, 'deepseek / deepseek-v4-pro', 'Max');

    // Wait for a background poll while still generating
    await reopened.waitForResponse(
      (res) => res.url().includes(`/api/conversation?id=${pollConvId}`) && res.status() === 200,
    );
    await expectSelection(reopened, 'deepseek / deepseek-v4-pro', 'Max');

    // Release slow upstream so polling sees completion of the old gpt-alt reply
    const releaseRes = await fetch(controlUrl, { method: 'POST' });
    assert.equal(releaseRes.status, 200);
    await waitReady(reopened);
    // Manual pick MUST still be intact after completion poll
    await expectSelection(reopened, 'deepseek / deepseek-v4-pro', 'Max');

    // Sending now uses the manual pick and clears manual override after persistence
    const afterManual = await sendAndCapture(
      reopened, 'after manual override', 'reply[deepseek-v4-pro|max]: after manual override',
    );
    assert.equal(afterManual.provider, 'deepseek');
    assert.equal(afterManual.model, 'deepseek-v4-pro');
    assert.equal(afterManual.reasoning_effort, 'max');
    await reopened.reload();
    await waitReady(reopened);
    await expectSelection(reopened, 'deepseek / deepseek-v4-pro', 'Max');

    // 7. Failed regeneration after switching model preserves the newly selected model so clicking retry uses it
    await reopened.locator('#new-chat').click();
    await waitReady(reopened);
    await chooseModel(reopened, 'openai / gpt-alt', null);
    await sendAndCapture(reopened, 'regen fail-once prompt', 'reply[gpt-alt|none]: regen fail-once prompt');
    const regenFailConvId = conversationIdFromUrl(reopened);

    await chooseModel(reopened, 'deepseek / deepseek-v4-pro', 'Max');
    const failRegenReqPromise = reopened.waitForRequest(
      (req) => req.url().endsWith('/api/chat') && req.method() === 'POST',
    );
    const failRegenRefreshPromise = reopened.waitForResponse(
      (res) => res.url().includes(`/api/conversation?id=${regenFailConvId}`) && res.status() === 200,
    );
    await reopened.locator('.message.assistant').last().locator('.regenerate-button').click();
    const failRegenReq = (await failRegenReqPromise).postDataJSON();
    await failRegenRefreshPromise;
    await reopened.locator('#retry:visible').waitFor();
    await waitReady(reopened);
    assert.equal(failRegenReq.provider, 'deepseek');
    assert.equal(failRegenReq.model, 'deepseek-v4-pro');
    assert.equal(failRegenReq.reasoning_effort, 'max');
    assert.ok(failRegenReq.regenerate_message_id);
    // Failed regeneration MUST NOT revert picker to old reply's model (`openai / gpt-alt`)
    await expectSelection(reopened, 'deepseek / deepseek-v4-pro', 'Max');

    const retryRegenReqPromise = reopened.waitForRequest(
      (req) => req.url().endsWith('/api/chat') && req.method() === 'POST',
    );
    const retryRegenRefreshPromise = reopened.waitForResponse(
      (res) => res.url().includes(`/api/conversation?id=${regenFailConvId}`) && res.status() === 200,
    );
    await reopened.locator('#retry').click();
    const retryRegenReq = (await retryRegenReqPromise).postDataJSON();
    await retryRegenRefreshPromise;
    await waitReady(reopened);
    assert.equal(retryRegenReq.provider, 'deepseek');
    assert.equal(retryRegenReq.model, 'deepseek-v4-pro');
    assert.equal(retryRegenReq.reasoning_effort, 'max');
    assert.ok(retryRegenReq.regenerate_message_id);
    const retriedContent = await reopened.locator('.message.assistant').last().locator('.message-content').textContent();
    assert.ok(
      retriedContent.includes('reply[deepseek-v4-pro|max]: regen fail-once prompt'),
      `expected retried deepseek-v4-pro reply, got ${retriedContent}`,
    );
    await expectSelection(reopened, 'deepseek / deepseek-v4-pro', 'Max');
    await reopened.reload();
    await waitReady(reopened);
    await expectSelection(reopened, 'deepseek / deepseek-v4-pro', 'Max');

    // 8. Switching model during an in-flight request BEFORE `meta` arrives preserves manual pick after completion
    await reopened.locator('#new-chat').click();
    await waitReady(reopened);
    await chooseModel(reopened, 'openai / gpt-alt', null);
    await sendAndCapture(reopened, 'pre-meta base turn', 'reply[gpt-alt|none]: pre-meta base turn');
    const preMetaConvId = conversationIdFromUrl(reopened);

    const chatHeld = Promise.withResolvers();
    const releaseChat = Promise.withResolvers();
    let heldPayload = null;
    const chatPattern = /\/api\/chat$/;
    await reopened.route(chatPattern, async (route) => {
      if (route.request().method() === 'POST' && !heldPayload) {
        heldPayload = route.request().postDataJSON();
        chatHeld.resolve();
        await releaseChat.promise;
      }
      await route.continue();
    });
    const previousCount = await reopened.locator('.message.assistant').count();
    let preMetaRefreshPromise;
    try {
      await reopened.locator('#prompt').fill('pre-meta manual switch');
      await reopened.locator('#send').click();
      await chatHeld.promise;
      await chooseModel(reopened, 'deepseek / deepseek-v4-flash', 'Max');
      preMetaRefreshPromise = reopened.waitForResponse(
        (res) => res.url().includes(`/api/conversation?id=${preMetaConvId}`) && res.status() === 200,
      );
    } finally {
      releaseChat.resolve();
    }
    try {
      await preMetaRefreshPromise;
      await reopened.waitForFunction(
        ({ count, fragment }) => {
          const nodes = [...document.querySelectorAll('.message.assistant:not(.streaming) .message-content')];
          return nodes.length > count && nodes.at(-1)?.textContent?.includes(fragment);
        },
        { count: previousCount, fragment: 'reply[gpt-alt|none]: pre-meta manual switch' },
        { timeout: 10000 },
      );
      await waitReady(reopened);
    } finally {
      await reopened.unroute(chatPattern);
    }
    assert.equal(heldPayload.provider, 'openai');
    assert.equal(heldPayload.model, 'gpt-alt');
    assert.equal(heldPayload.reasoning_effort, undefined);
    await expectSelection(reopened, 'deepseek / deepseek-v4-flash', 'Max');

    const afterPreMeta = await sendAndCapture(
      reopened, 'after pre-meta switch', 'reply[deepseek-v4-flash|max]: after pre-meta switch',
    );
    assert.equal(afterPreMeta.provider, 'deepseek');
    assert.equal(afterPreMeta.model, 'deepseek-v4-flash');
    assert.equal(afterPreMeta.reasoning_effort, 'max');
    await reopened.reload();
    await waitReady(reopened);
    await expectSelection(reopened, 'deepseek / deepseek-v4-flash', 'Max');

    console.log(JSON.stringify({ plainConvId, maxConvId }));
  } finally {
    await context.close();
  }
}

async function runFallback(browser) {
  const context = await browser.newContext();
  try {
    const page = await context.newPage();
    await login(page);

    // 7a. Retired model (`openai / gpt-alt` removed) falls back to default (`deepseek / deepseek-v4-flash` · High)
    const retiredConvId = process.env.CHAT_RETIRED_CONV_ID;
    await page.goto(`${url}c/${retiredConvId}`);
    await waitReady(page);
    await expectSelection(page, 'deepseek / deepseek-v4-flash', 'High');

    const retiredSend = await sendAndCapture(
      page, 'after retirement', 'reply[deepseek-v4-flash|high]: after retirement',
    );
    assert.equal(retiredSend.provider, 'deepseek');
    assert.equal(retiredSend.model, 'deepseek-v4-flash');
    assert.equal(retiredSend.reasoning_effort, 'high');

    // 7b. Model still exists (`deepseek / deepseek-v4-pro`) but reasoning_efforts removed -> keeps model, drops effort
    const strippedConvId = process.env.CHAT_STRIPPED_EFFORT_CONV_ID;
    await page.goto(`${url}c/${strippedConvId}`);
    await waitReady(page);
    await expectSelection(page, 'deepseek / deepseek-v4-pro', null);

    const strippedSend = await sendAndCapture(
      page, 'after effort removed', 'reply[deepseek-v4-pro|none]: after effort removed',
    );
    assert.equal(strippedSend.provider, 'deepseek');
    assert.equal(strippedSend.model, 'deepseek-v4-pro');
    assert.equal(strippedSend.reasoning_effort, undefined);

    // 7c. Legacy conversation with NULL model columns smoothly uses default model & effort
    const legacyConvId = process.env.CHAT_LEGACY_CONV_ID;
    await page.goto(`${url}c/${legacyConvId}`);
    await waitReady(page);
    await expectSelection(page, 'deepseek / deepseek-v4-flash', 'High');
  } finally {
    await context.close();
  }
}

async function main() {
  const browser = await chromium.launch({ executablePath, headless: true });
  try {
    if (mode === 'primary') await runPrimary(browser);
    else if (mode === 'fallback') await runFallback(browser);
    else throw new Error(`unknown mode: ${mode}`);
  } finally {
    await browser.close();
  }
}

main().catch((error) => {
  console.error(error);
  process.exitCode = 1;
});
