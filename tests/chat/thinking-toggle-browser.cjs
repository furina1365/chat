const assert = require('node:assert/strict');
const { chromium } = require('playwright-core');

const [url, executablePath] = process.argv.slice(2);
const controlBase = process.env.CHAT_UPSTREAM_CONTROL_URL;

async function humanClick(page, locator) {
  const box = await locator.boundingBox();
  assert.ok(box, 'expected summary bounding box');
  await page.mouse.move(box.x + box.width / 2, box.y + box.height / 2);
  await page.mouse.down();
  await page.waitForTimeout(100);
  await page.mouse.up();
}

async function releaseGate(name) {
  const response = await fetch(`${controlBase}/control/${name}`, { method: 'POST' });
  assert.equal(response.status, 200, `failed to release gate ${name}`);
}

async function main() {
  const browser = await chromium.launch({ executablePath });
  try {
    const context = await browser.newContext();
    const cookie = process.env.CHAT_TEST_SESSION_COOKIE;
    const separator = cookie.indexOf('=');
    await context.addCookies([{ name: cookie.slice(0, separator), value: cookie.slice(separator + 1), url }]);
    const page = await context.newPage();
    let reasoningRequests = 0;
    page.on('request', request => {
      if (request.url().includes('/api/conversation/reasoning?')) reasoningRequests++;
    });
    await page.goto(url);
    await page.locator('#prompt:enabled').waitFor();

    // Scenario 1: realistic mouse click & internal scroll while reasoning_delta is streaming fast
    await page.locator('#prompt').fill('stream-thinking-click');
    await page.locator('#send').click();
    const thinking = page.locator('.message.assistant.streaming details.thinking');
    const summary = thinking.locator('summary');
    await thinking.locator('[data-state="thinking"], summary').first().waitFor({ state: 'visible' });
    await page.waitForFunction(() => {
      const el = document.querySelector('.message.assistant.streaming details.thinking');
      return el && el.dataset.state === 'thinking';
    });
    await page.waitForTimeout(80);
    assert.equal(await thinking.evaluate((el) => el.open), true, 'expected reasoning to open on its first delta');
    await humanClick(page, summary);
    await page.waitForTimeout(60);
    assert.equal(await thinking.evaluate((el) => el.open), false, 'expected a click to close live reasoning');
    await humanClick(page, summary);
    await page.waitForTimeout(60);
    const openWhileThinking = await thinking.evaluate((el) => el.open);
    assert.equal(openWhileThinking, true, 'expected thinking block to expand on realistic click during fast reasoning stream');

    const content = thinking.locator('.thinking-content');
    const waitForGrowth = previousHeight => page.waitForFunction(height => {
      const el = document.querySelector('.message.assistant.streaming .thinking-content');
      return el && el.scrollHeight > height;
    }, previousHeight, { timeout: 3000 });
    await page.waitForFunction(() => {
      const el = document.querySelector('.message.assistant.streaming .thinking-content');
      return el && el.scrollHeight > el.clientHeight + 80;
    }, null, { timeout: 10000 });
    const firstScrollState = await content.evaluate((el) => ({
      scrollTop: el.scrollTop,
      scrollHeight: el.scrollHeight,
      clientHeight: el.clientHeight,
    }));
    assert.ok(
      firstScrollState.scrollHeight - firstScrollState.scrollTop - firstScrollState.clientHeight < 40,
      `expected .thinking-content to auto-scroll to bottom while streaming, got ${JSON.stringify(firstScrollState)}`,
    );
    await waitForGrowth(firstScrollState.scrollHeight);
    const secondScrollState = await content.evaluate((el) => ({
      scrollTop: el.scrollTop,
      scrollHeight: el.scrollHeight,
      clientHeight: el.clientHeight,
    }));
    assert.ok(secondScrollState.scrollHeight > firstScrollState.scrollHeight, 'expected reasoning to keep growing');
    assert.ok(secondScrollState.scrollTop > firstScrollState.scrollTop, 'expected .thinking-content scrollTop to advance with new reasoning');
    assert.ok(
      secondScrollState.scrollHeight - secondScrollState.scrollTop - secondScrollState.clientHeight < 40,
      `expected .thinking-content to stay near bottom while following, got ${JSON.stringify(secondScrollState)}`,
    );

    // Scrolling up pauses auto-follow; scrolling back near bottom resumes it
    await content.evaluate((el) => { el.scrollTop = 20; });
    const heightBeforePause = await content.evaluate((el) => el.scrollHeight);
    await waitForGrowth(heightBeforePause);
    const pausedState = await content.evaluate((el) => ({
      scrollTop: el.scrollTop,
      scrollHeight: el.scrollHeight,
    }));
    assert.ok(pausedState.scrollHeight > heightBeforePause, 'expected reasoning to grow while scrolled up');
    assert.equal(pausedState.scrollTop, 20, `expected scrolled-up .thinking-content not to auto-scroll, got ${pausedState.scrollTop}`);

    await content.evaluate((el) => { el.scrollTop = el.scrollHeight; });
    const heightBeforeResume = await content.evaluate((el) => el.scrollHeight);
    await waitForGrowth(heightBeforeResume);
    const resumedState = await content.evaluate((el) => ({
      scrollTop: el.scrollTop,
      scrollHeight: el.scrollHeight,
      clientHeight: el.clientHeight,
    }));
    assert.ok(resumedState.scrollHeight > heightBeforeResume, 'expected reasoning to grow after resuming');
    assert.ok(
      resumedState.scrollHeight - resumedState.scrollTop - resumedState.clientHeight < 40,
      `expected .thinking-content to resume auto-follow near bottom, got ${JSON.stringify(resumedState)}`,
    );

    await releaseGate('release-body');
    const finishedReply = page.locator('#messages[aria-busy="false"] .message.assistant:not(.streaming)');
    await finishedReply.waitFor({ timeout: 10000 });
    const openAfterFinish = await finishedReply.locator('details.thinking').evaluate((el) => el.open);
    assert.equal(openAfterFinish, true, 'expected opened thinking block to stay open after generation completes');

    // Scenario 1b: expanding mid-think after collapsed reasoning already overflowed jumps to bottom; expanding finished stays at top
    await page.locator('#new-chat').click();
    await page.locator('#prompt:enabled').waitFor();
    await page.locator('#prompt').fill('mid-think-open-overflow');
    await page.locator('#send').click();
    await page.waitForFunction(() => {
      const el = document.querySelector('.message.assistant.streaming details.thinking');
      return el && el.dataset.state === 'thinking';
    });
    await humanClick(page, summary);
    assert.equal(await thinking.evaluate((el) => el.open), false);
    await page.waitForTimeout(150);
    await humanClick(page, summary);
    await page.waitForTimeout(40);
    assert.equal(await thinking.evaluate((el) => el.open), true);
    const openedMidThinkState = await content.evaluate((el) => ({
      scrollTop: el.scrollTop,
      scrollHeight: el.scrollHeight,
      clientHeight: el.clientHeight,
    }));
    assert.ok(openedMidThinkState.scrollHeight > openedMidThinkState.clientHeight + 80, 'expected collapsed thinking to overflow');
    assert.ok(
      openedMidThinkState.scrollHeight - openedMidThinkState.scrollTop - openedMidThinkState.clientHeight < 40,
      `expected expanding mid-think to jump to bottom, got ${JSON.stringify(openedMidThinkState)}`,
    );
    await releaseGate('release-mid-open');
    await finishedReply.waitFor({ timeout: 10000 });
    assert.equal(reasoningRequests, 0, 'a completed stream already supplied the reasoning');
    const historyResponse = page.waitForResponse(res => res.url().includes('/api/conversation?id='));
    await page.reload();
    const history = await historyResponse;
    const saved = (await history.json()).messages.at(-1);
    assert.equal(saved.reasoning, '');
    assert.ok(saved.reasoning_bytes > 0);
    assert.equal(reasoningRequests, 0);
    await finishedReply.waitFor({ timeout: 10000 });
    assert.equal(await finishedReply.locator('details.thinking').evaluate((el) => el.open), false);
    const historyContent = finishedReply.locator('.thinking-content');
    assert.equal(await historyContent.evaluate(el => el.childElementCount), 0, 'collapsed history skips Markdown rendering');
    await page.route('**/api/conversation/reasoning?*', route => route.abort(), { times: 1 });
    await humanClick(page, finishedReply.locator('details.thinking summary'));
    await historyContent.getByText(/重新展开/).waitFor();
    const toggle = finishedReply.locator('details.thinking summary');
    await humanClick(page, toggle);
    const pending = Promise.withResolvers();
    await page.route('**/api/conversation/reasoning?*', pending.resolve, { times: 1 });
    await humanClick(page, toggle);
    const route = await pending.promise;
    await historyContent.getByText(/正在加载/).waitFor();
    await humanClick(page, toggle);
    await humanClick(page, toggle);
    assert.equal(reasoningRequests, 2, 'reopening while loading must reuse the pending request');
    await route.continue();
    const paragraph = await historyContent.locator('p').first().elementHandle({ timeout: 5000 });
    assert.match(await paragraph.textContent(), /Pre-open reasoning paragraph 0/);
    assert.match(await historyContent.textContent(), /Continued reasoning 0/);
    const finishedOpenedTop = await historyContent.evaluate((el) => el.scrollTop);
    assert.equal(finishedOpenedTop, 0, `expected expanding finished thinking to start at top, got ${finishedOpenedTop}`);
    await humanClick(page, finishedReply.locator('details.thinking summary'));
    await humanClick(page, finishedReply.locator('details.thinking summary'));
    assert.equal(await historyContent.evaluate((el, first) => el.firstElementChild === first, paragraph), true);
    assert.equal(reasoningRequests, 2, 'one failed request, one retry and no extra request on reopen');

    // Scenario 2: keyboard focus & click toggle while body delta is streaming after thinking
    await page.locator('#new-chat').click();
    await page.locator('#prompt:enabled').waitFor();
    await page.locator('#prompt').fill('stream-body-click');
    await page.locator('#send').click();
    await page.waitForFunction(() => {
      const el = document.querySelector('.message.assistant.streaming details.thinking');
      return el && el.dataset.state === 'done';
    });
    await summary.focus();
    await page.waitForTimeout(100);
    const keptFocus = await summary.evaluate((el) => document.activeElement === el);
    assert.equal(keptFocus, true, 'expected summary to keep focus while answer delta streams');
    assert.equal(await thinking.evaluate((el) => el.open), true, 'expected open reasoning to stay open when the answer starts');
    await summary.press('Enter');
    assert.equal(await thinking.evaluate((el) => el.open), false, 'expected Enter to collapse thinking during the answer stream');
    await humanClick(page, summary);
    await page.waitForTimeout(40);
    assert.equal(await thinking.evaluate((el) => el.open), true, 'expected realistic click to expand thinking during body stream');
    await humanClick(page, summary);
    await page.waitForTimeout(40);
    await releaseGate('release-done');
    await finishedReply.waitFor({ timeout: 10000 });
    assert.equal(await finishedReply.locator('details.thinking').evaluate((el) => el.open), false);

    // Scenario 3: second tab polling a generating conversation keeps expanded thinking open across polls
    await page.locator('#new-chat').click();
    await page.locator('#prompt:enabled').waitFor();
    await page.locator('#prompt').fill('poll-thinking-keep-open');
    await page.locator('#send').click();
    await page.waitForFunction(() => /\/c\/\d+$/.test(window.location.pathname));
    const convUrl = page.url();
    await page.waitForFunction(() => {
      const el = document.querySelector('.message.assistant.streaming details.thinking');
      return el && el.dataset.state === 'thinking';
    });

    const page2 = await context.newPage();
    await page2.goto(convUrl);
    const thinking2 = page2.locator('.message.assistant details.thinking');
    const summary2 = thinking2.locator('summary');
    await page2.waitForFunction(() => {
      const el = document.querySelector('.message.assistant details.thinking');
      return el && el.dataset.state === 'thinking';
    });
    assert.equal(await thinking2.evaluate((el) => el.open), true, 'expected active reasoning to open in a second tab');

    const initialReasoning = await thinking2.locator('.thinking-content').textContent();
    let grewCount = 0;
    for (let i = 0; i < 6 && grewCount < 2; i++) {
      await page2.waitForResponse((res) => res.url().includes('/api/conversation?id=') && res.status() === 200);
      await page2.waitForTimeout(50);
      const nextReasoning = await thinking2.locator('.thinking-content').textContent();
      if (nextReasoning.length > initialReasoning.length) {
        grewCount += 1;
      }
      assert.equal(await thinking2.evaluate((el) => el.open), true, 'expected thinking block to remain open across poll refreshes');
      const pollScrollState = await thinking2.locator('.thinking-content').evaluate((el) => ({
        scrollTop: el.scrollTop,
        scrollHeight: el.scrollHeight,
        clientHeight: el.clientHeight,
      }));
      assert.ok(
        pollScrollState.scrollHeight - pollScrollState.scrollTop - pollScrollState.clientHeight < 40,
        `expected polled .thinking-content to follow bottom across refreshes, got ${JSON.stringify(pollScrollState)}`,
      );
    }
    assert.ok(grewCount >= 2, `expected polled reasoning text to grow across refreshes, grewCount=${grewCount}`);

    await humanClick(page2, summary2);
    assert.equal(await thinking2.evaluate((el) => el.open), false, 'expected click to collapse thinking in polled conversation');
    await releaseGate('release-poll');
    await page.locator('#messages[aria-busy="false"] .message.assistant:not(.streaming)').waitFor({ timeout: 10000 });
    await page2.locator('#messages[aria-busy="false"] .message.assistant:not(.streaming)').waitFor({ timeout: 10000 });
    await page2.close();
  } finally {
    await browser.close();
  }
}

main().catch((error) => { console.error(error); process.exitCode = 1; });
