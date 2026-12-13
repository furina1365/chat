const assert = require('node:assert/strict');
const { chromium } = require('playwright-core');

const [url, executablePath] = process.argv.slice(2);
const controlBase = process.env.CHAT_UPSTREAM_CONTROL_URL;

async function releaseGate(name) {
  const response = await fetch(`${controlBase}/control/${name}`, { method: 'POST' });
  assert.equal(response.status, 200, `failed to release gate ${name}`);
}

async function waitTurnAnchored(page, turnIndex) {
  await page.waitForFunction((idx) => {
    const scrollArea = document.querySelector('#conversation-scroll');
    const messages = document.querySelector('#messages');
    const turns = [...messages.querySelectorAll('.chat-turn')];
    const turn = turns[idx];
    if (!scrollArea || !messages || !turn || !turn.classList.contains('active-turn')) return false;
    const padTop = parseFloat(getComputedStyle(messages).paddingTop) || 0;
    const delta = Math.abs(turn.getBoundingClientRect().top - scrollArea.getBoundingClientRect().top - padTop);
    return delta <= 2;
  }, turnIndex, { timeout: 5000 });
}

async function main() {
  const browser = await chromium.launch({ executablePath });
  try {
    const context = await browser.newContext({ viewport: { width: 1280, height: 760 } });
    const cookie = process.env.CHAT_TEST_SESSION_COOKIE;
    const separator = cookie.indexOf('=');
    await context.addCookies([{ name: cookie.slice(0, separator), value: cookie.slice(separator + 1), url }]);

    // Desktop scenario
    const page = await context.newPage();
    await page.goto(url);
    await page.locator('#prompt:enabled').waitFor();

    // 1. Send turn 1 (short)
    await page.locator('#prompt').fill('short-turn-1');
    await page.locator('#send').click();
    await page.locator('#messages[aria-busy="false"] .message.assistant').waitFor({ timeout: 5000 });
    await page.waitForFunction(() => /\/c\/\d+$/.test(window.location.pathname));
    const convUrl = page.url();

    // 2. Send turn 2: user message must anchor to top with placeholder spacer below
    await page.locator('#prompt').fill('long-turn-2');
    await page.locator('#send').click();
    await page.locator('#messages .user').nth(1).waitFor({ timeout: 5000 });
    await page.locator('.message.assistant.streaming').getByText(/Opening paragraph/).waitFor({ timeout: 5000 });
    await waitTurnAnchored(page, 1);

    const beforeOverflow = await page.evaluate(() => {
      const scrollArea = document.querySelector('#conversation-scroll');
      const turn2 = document.querySelectorAll('.chat-turn')[1];
      return {
        scrollTop: scrollArea.scrollTop,
        turnMinHeight: parseFloat(getComputedStyle(turn2).minHeight),
        clientHeight: scrollArea.clientHeight,
      };
    });
    assert.ok(beforeOverflow.scrollTop > 0, `expected turn 2 scrollTop > 0 (pushed turn 1 up), got ${beforeOverflow.scrollTop}`);
    assert.ok(beforeOverflow.turnMinHeight >= beforeOverflow.clientHeight - 50,
      `expected active turn min-height near viewport: ${JSON.stringify(beforeOverflow)}`);

    // Release streaming overflow (> 1 screen) and confirm viewport stays anchored at top (no auto-follow!)
    await releaseGate('release-turn-2');
    await page.locator('#messages[aria-busy="false"] .message.assistant:not(.streaming)').nth(1).waitFor({ timeout: 10000 });

    const afterOverflow = await page.evaluate(() => {
      const scrollArea = document.querySelector('#conversation-scroll');
      const turn2 = document.querySelectorAll('.chat-turn')[1];
      const msg2 = turn2.querySelector('.message.assistant');
      return {
        scrollTop: scrollArea.scrollTop,
        scrollHeight: scrollArea.scrollHeight,
        clientHeight: scrollArea.clientHeight,
        msgHeight: msg2.getBoundingClientRect().height,
        turnTopDelta: Math.abs(
          turn2.getBoundingClientRect().top - scrollArea.getBoundingClientRect().top - 20,
        ),
      };
    });
    assert.ok(afterOverflow.msgHeight > afterOverflow.clientHeight,
      `expected streamed reply to exceed viewport: ${JSON.stringify(afterOverflow)}`);
    assert.ok(Math.abs(afterOverflow.scrollTop - beforeOverflow.scrollTop) <= 2,
      `expected Mode B viewport NOT to auto-scroll on overflow: before=${beforeOverflow.scrollTop}, after=${afterOverflow.scrollTop}`);
    assert.ok(afterOverflow.turnTopDelta <= 2,
      `expected turn 2 to remain anchored at top after finish: delta=${afterOverflow.turnTopDelta}`);

    // 3. Send turn 3 (short reply): stays anchored at top without collapsing back down after completion
    await page.locator('#prompt').fill('short-turn-3');
    await page.locator('#send').click();
    await page.locator('#messages[aria-busy="false"] .message.assistant:not(.streaming)').nth(2).waitFor({ timeout: 5000 });
    await waitTurnAnchored(page, 2);

    const turn3State = await page.evaluate(() => {
      const turns = [...document.querySelectorAll('.chat-turn')];
      return {
        turn2Active: turns[1].classList.contains('active-turn'),
        turn3Active: turns[2].classList.contains('active-turn'),
      };
    });
    assert.equal(turn3State.turn2Active, false, 'previous turn should drop active-turn');
    assert.equal(turn3State.turn3Active, true, 'latest sent turn should remain active-turn after short completion');

    // 4. Opening historical conversation lands at bottom without giant empty trailing blank
    await page.locator('#new-chat').click();
    await page.locator('#welcome:visible').waitFor();
    const historyScroll = () => page.evaluate(() => {
      const scrollArea = document.querySelector('#conversation-scroll');
      return {
        activeTurns: document.querySelectorAll('.chat-turn.active-turn').length,
        nearBottom: scrollArea.scrollHeight - scrollArea.scrollTop - scrollArea.clientHeight,
      };
    });
    const backgrounds = [];
    page.on('request', request => {
      if (request.url().includes('/assets/coast-')) backgrounds.push(request.url());
    });
    for (const scrollUp of [false, true]) {
      // Keep Markdown pending until the history is already readable as plain text.
      const blocked = Promise.withResolvers();
      await page.route('**/vendor/markdown.js*', route => blocked.resolve(route), { times: 1 });
      await page.goto(convUrl, { waitUntil: 'domcontentloaded' });
      const last = page.locator('#messages[aria-busy="false"] .message.assistant').nth(2);
      await last.getByText('Short final reply.').waitFor({ timeout: 5000 });
      assert.ok((await historyScroll()).nearBottom <= 5, 'plain history should open at the bottom');
      if (scrollUp) {
        await page.locator('#conversation-scroll').evaluate(el => el.scrollTo({ top: 0, behavior: 'instant' }));
      }
      await (await blocked.promise).continue();
      await last.locator('.message-content p').waitFor({ timeout: 5000 });
      const formatted = await historyScroll();
      assert.equal(formatted.activeTurns, 0, 'finished history should not add a bottom spacer');
      if (scrollUp) assert.ok(formatted.nearBottom > 500, 'formatting must respect a manual scroll');
      else assert.ok(formatted.nearBottom <= 5, 'formatted history should stay at the bottom');
    }
    assert.deepEqual(backgrounds, [], 'direct conversation links should skip home artwork');

    // 5. Mobile 390x844 turn anchor and jumping to the latest reply.
    const mobileContext = await browser.newContext({
      viewport: { width: 390, height: 844 }, isMobile: true, hasTouch: true,
    });
    await mobileContext.addCookies(await context.cookies(url));
    const mobile = await mobileContext.newPage();
    const jump = mobile.getByRole('button', { name: '跳到最新' });
    await mobile.goto(url);
    await mobile.locator('#prompt:enabled').waitFor();
    await jump.waitFor({ state: 'hidden' });
    await mobile.locator('#prompt').fill('mobile-turn-1');
    await mobile.locator('#send').click();
    await mobile.locator('#messages[aria-busy="false"] .message.assistant').waitFor({ timeout: 5000 });
    await jump.waitFor({ state: 'hidden' });

    await mobile.locator('#prompt').fill('请给我一份 80 项出行准备清单。');
    await mobile.locator('#send').click();
    await mobile.locator('#messages .user').nth(1).waitFor({ timeout: 5000 });
    await mobile.getByRole('heading', { name: '出行准备清单' }).waitFor();
    await waitTurnAnchored(mobile, 1);
    await jump.waitFor({ state: 'hidden' });
    const mobileBefore = await mobile.evaluate(() => document.querySelector('#conversation-scroll').scrollTop);
    await releaseGate('release-mobile-2');
    await jump.waitFor({ timeout: 5000 });
    assert.equal(await mobile.locator('.streaming li').count(), 80);
    await releaseGate('finish-mobile-2');
    await mobile.locator('#messages[aria-busy="false"] .message.assistant:not(.streaming)').nth(1).waitFor({ timeout: 10000 });
    const mobileAfter = await mobile.evaluate(() => document.querySelector('#conversation-scroll').scrollTop);
    assert.ok(Math.abs(mobileAfter - mobileBefore) <= 2,
      `expected mobile viewport to stay still on overflow: before=${mobileBefore}, after=${mobileAfter}`);

    const summary = mobile.getByRole('heading', { name: '最后总结' });
    const scroll = mobile.locator('#conversation-scroll');
    assert.ok((await summary.boundingBox()).y > (await scroll.boundingBox()).height * 3);
    await jump.tap();
    await jump.waitFor({ state: 'hidden' });
    const viewport = await scroll.boundingBox();
    const end = await summary.boundingBox();
    assert.ok(end.y >= viewport.y && end.y + end.height <= viewport.y + viewport.height,
      'expected the final summary in the conversation viewport after one tap');
    await scroll.evaluate((element, top) => element.scrollTo({ top, behavior: 'instant' }), mobileBefore);
    await jump.waitFor();
    await mobile.locator('#open-sidebar').tap();
    await mobile.locator('#new-chat').click();
    await jump.waitFor({ state: 'hidden' });
    await mobileContext.close();
  } finally {
    await browser.close();
  }
}

main().catch((error) => {
  console.error(error);
  process.exitCode = 1;
});
