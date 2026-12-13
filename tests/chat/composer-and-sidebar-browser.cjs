const assert = require('node:assert/strict');
const { chromium } = require('playwright-core');

const [url, executablePath] = process.argv.slice(2);
const [name, value] = process.env.CHAT_TEST_SESSION_COOKIE.split('=');
const mobile = { viewport: { width: 390, height: 844 }, isMobile: true, hasTouch: true };
const desktop = { viewport: { width: 1280, height: 800 } };

async function ready(page) {
  await page.locator('#prompt:enabled').waitFor();
  await page.locator('#model-select:enabled').waitFor();
}

async function send(page, text) {
  await page.locator('#prompt').fill(text);
  await page.locator('#send').click();
  await page.locator('#messages[aria-busy="false"] .assistant').last().waitFor();
}

async function paste(page, text) {
  await page.evaluate((value) => navigator.clipboard.writeText(value), text);
  await page.locator('#prompt').focus();
  await page.keyboard.press('Control+v');
}

async function longPaste(page) {
  await page.context().grantPermissions(['clipboard-read', 'clipboard-write'], { origin: url });
  const prompt = page.locator('#prompt');
  const sendButton = page.locator('#send');
  const marker = 'LOG_END_MARKER';
  const text = 'x'.repeat(21_000 - marker.length) + marker;
  await paste(page, text);
  assert.equal(await prompt.inputValue(), text, 'oversized paste keeps the complete text');
  assert.equal(await sendButton.isEnabled(), false);
  await page.locator('#status').getByText(/20,000/).waitFor();
  await prompt.press('Enter');
  assert.equal(await page.locator('#messages .user').count(), 0);

  const exact = text.slice(1000);
  await prompt.press('Control+a');
  await paste(page, exact);
  const sent = page.waitForRequest((request) => new URL(request.url()).pathname === '/api/chat');
  await sendButton.click();
  assert.equal((await sent).postDataJSON().content, exact);
  await page.locator('#messages[aria-busy="false"] .assistant').waitFor();
  await page.reload();
  assert.equal(await page.locator('#messages .user-message-text').textContent(), exact);
}

async function newChatLayout(page) {
  assert.ok(await page.locator('#welcome .welcome-mark').isVisible());
  assert.ok(await page.locator('#workspace .coast').isVisible());
  await page.locator('#theme-toggle').click();
  assert.equal(await page.locator('#library-theme-toggle').getAttribute('aria-pressed'), 'true');
  const box = await page.locator('#chat-form .composer-box').boundingBox();
  const files = await page.locator('#chat-add-files').boundingBox();
  const model = page.locator('#model-select');
  const trigger = await model.boundingBox();
  const send = await page.locator('#send').boundingBox();
  assert.ok(box.height >= 100 && box.height <= 140, 'the empty composer should fit two lines and controls');
  assert.ok(files.x + files.width <= trigger.x && trigger.x + trigger.width <= send.x);
  assert.ok(send.x + send.width <= box.x + box.width, 'the composer controls must fit');
  await model.click();
  const menu = await page.locator('#model-menu').boundingBox();
  assert.ok(menu.y > box.y + box.height, 'leave a gap between the menu and the new chat composer');
  assert.ok(menu.x >= 0 && menu.x + menu.width <= page.viewportSize().width);
  await page.keyboard.press('Escape');
  const starters = page.locator('#chat-examples');
  assert.equal(await starters.locator('button:visible').count(), 3);
  await starters.locator('[data-demo-scene="travel"]').click();
  const prompt = page.locator('#prompt');
  assert.match(await prompt.inputValue(), /京都/);
  assert.ok(await prompt.evaluate(el => el === document.activeElement));
  assert.ok(await starters.isHidden());
  assert.equal(await page.locator('#messages .user').count(), 0);
  await prompt.fill('');
  assert.ok(await starters.isVisible());
}

async function recentHistory(page) {
  const titles = ['recent order A', 'recent order B'];
  const links = page.locator('#conversation-list .conversation-link');
  for (const title of titles) {
    await page.locator('#new-chat').click();
    await send(page, title);
    assert.ok(await page.locator('#workspace .coast').isHidden());
    assert.ok(await page.locator('#chat-examples').isHidden());
  }
  assert.deepEqual((await links.allTextContents()).slice(0, 2), titles.toReversed());
  await page.locator('#search-history').click();
  const search = page.locator('#history-search');
  await search.fill('RECENT ORDER B');
  await links.filter({ hasText: titles[1] }).waitFor();
  assert.deepEqual(await links.allTextContents(), [titles[1]]);
  await search.fill('missing title');
  await page.locator('#history-empty').getByText('没有匹配的对话').waitFor();
  await search.press('Escape');
  assert.equal(await search.isVisible(), false);
  assert.deepEqual((await links.allTextContents()).slice(0, 2), titles.toReversed());
  await links.getByText(titles[0], { exact: true }).click();
  await ready(page);
  await page.locator('#prompt').fill('a follow-up in A');
  await page.locator('#send').click();
  try {
    await links.first().getByText(titles[0], { exact: true }).waitFor();
    assert.equal(await page.locator('#messages').getAttribute('aria-busy'), 'true');
  } finally {
    const released = await fetch(`${process.env.CHAT_UPSTREAM_CONTROL_URL}/control/release-recent-reply`, { method: 'POST' });
    assert.equal(released.status, 200);
  }
  await ready(page);
  assert.deepEqual((await links.allTextContents()).slice(0, 2), titles);

  const oldRow = page.locator('.conversation-item').filter({ hasText: titles[1] });
  await oldRow.hover();
  await oldRow.getByRole('button', { name: `重命名对话：${titles[1]}` }).click();
  const renamed = 'recent order B renamed';
  const titleInput = page.locator('#conversation-list .sidebar-rename-input');
  await titleInput.fill(renamed);
  await titleInput.press('Enter');
  await links.first().getByText(renamed, { exact: true }).waitFor();
  await page.reload();
  await links.first().getByText(renamed, { exact: true }).waitFor();
  assert.deepEqual((await links.allTextContents()).slice(0, 2), [renamed, titles[0]]);
}

async function searchAllHistory(page) {
  const title = '会议纪要 · 山茶计划';
  async function create(text) {
    const response = await page.request.post(new URL('/api/conversations', url).href, {
      headers: { 'X-Chat-Request': '1' }, data: { title: text },
    });
    assert.equal(response.status(), 201);
    return (await response.json()).conversation.id;
  }
  const id = await create(title);
  for (let i = 1; i <= 53; ++i) await create(`例会记录 ${i}`);
  await page.reload();
  const links = page.locator('#conversation-list .conversation-link');
  const more = page.locator('#more-history');
  const search = page.locator('#history-search');
  const target = links.filter({ hasText: title });
  await more.waitFor();
  const recent = await links.allTextContents();
  assert.equal(recent.length, 50);
  assert.ok(!recent.includes(title));

  await page.locator('#search-history').click();
  await search.fill('山茶');
  await target.waitFor();
  assert.deepEqual(await links.allTextContents(), [title]);
  assert.ok(await more.isHidden());
  await target.click();
  await page.waitForURL(`**/c/${id}`);
  await page.locator('#conversation-title[data-renamable="true"]').filter({ hasText: title }).waitFor();
  await page.locator('#prompt').fill('保留山茶草稿');
  await search.fill('');
  assert.deepEqual(await links.allTextContents(), recent);
  assert.ok(await more.isVisible());

  await search.fill('茶'.repeat(86));
  await page.locator('#history-empty').filter({ hasText: '搜索词最多 256 字节' }).waitFor();
  assert.ok(await more.isHidden());
  await search.fill('例会记录');
  await more.waitFor();
  assert.deepEqual(await links.allTextContents(), recent);
  await page.route('**/api/conversations?*before_id=*', route =>
    route.fulfill({ status: 503, json: { code: 'unavailable', error: '暂时无法查询' } }), { times: 1 });
  await more.click();
  await page.locator('#history-empty').filter({ hasText: '暂时无法查询' }).waitFor();
  assert.equal(await more.textContent(), '重试');
  assert.deepEqual(await links.allTextContents(), recent);
  await more.click();
  await links.filter({ hasText: /^例会记录 1$/ }).waitFor();
  assert.equal(await links.count(), 53);
  assert.ok(await more.isHidden());
  await search.press('Escape');
  assert.deepEqual(await links.allTextContents(), recent);
  await more.click();
  await target.waitFor();
  assert.equal(await target.count(), 1);
  assert.equal(await target.getAttribute('aria-current'), 'page');
  assert.equal(await page.locator('#prompt').inputValue(), '保留山茶草稿');

  const renamed = '会议纪要 · 春季安排';
  const result = await page.request.post(new URL('/api/conversation/rename', url).href, {
    headers: { 'X-Chat-Request': '1' }, data: { conversation_id: id, title: renamed },
  });
  assert.equal(result.status(), 200);
  await page.locator('#search-history').click();
  await search.fill('春季');
  await links.filter({ hasText: renamed }).waitFor();
  assert.equal(await page.locator('#conversation-title').textContent(), renamed);
  assert.equal(await page.locator('#prompt').inputValue(), '保留山茶草稿');
}

async function deleteFromTouchSidebar(page, title = 'touch deletion fixture') {
  await send(page, title);
  const original = page.url();
  let deletes = 0;
  page.on('request', (request) => {
    if (new URL(request.url()).pathname === '/api/conversation/delete') deletes++;
  });
  await page.locator('#open-sidebar').tap();
  const trash = page.getByRole('button', { name: `删除对话：${title}`, exact: true });
  const confirmation = page.getByRole('dialog', { name: '删除对话' });
  await trash.tap();
  await confirmation.waitFor();
  assert.equal(deletes, 0);
  await confirmation.getByRole('button', { name: '取消', exact: true }).tap();
  await confirmation.waitFor({ state: 'hidden' });
  assert.equal(deletes, 0);
  await trash.tap();
  const deleted = page.waitForResponse((response) => new URL(response.url()).pathname === '/api/conversation/delete');
  await confirmation.getByRole('button', { name: '删除', exact: true }).tap();
  assert.equal((await deleted).status(), 200);
  assert.equal(deletes, 1);
  await trash.waitFor({ state: 'detached' });
  await page.goto(original);
  await page.locator('#status').getByText(/对话不存在或已删除/).waitFor();
}

async function deleteFromHybridTouchSidebar(page) {
  await page.addInitScript(() => {
    const matchMedia = window.matchMedia.bind(window);
    window.matchMedia = (query) => matchMedia(query === '(pointer: coarse)' ? '(max-width: 0px)' : query);
  });
  await page.reload();
  await ready(page);
  assert.equal(await page.evaluate(() => matchMedia('(pointer: coarse)').matches), false);
  await deleteFromTouchSidebar(page, 'hybrid deletion fixture');
}

async function landscapeComposer(page) {
  const draft = Array.from({ length: 16 }, (_, index) => `Landscape line ${index + 1}`).join('\n');
  await page.locator('#prompt').fill(draft);
  await page.setViewportSize({ width: 800, height: 360 });
  const sendButton = page.locator('#send');
  const button = await sendButton.boundingBox();
  assert.ok(button && button.y >= 0 && button.y + button.height <= 360,
    `send must fit inside the 360px viewport, got ${JSON.stringify(button)}`);
  const message = page.waitForRequest((request) => new URL(request.url()).pathname === '/api/chat');
  await sendButton.tap();
  assert.equal((await message).postDataJSON().content, draft);
}

async function firstDraft(page) {
  const draft = 'first draft\nsecond line\n';
  const prompt = page.locator('#prompt');
  await prompt.fill(draft);
  await page.reload();
  await ready(page);
  assert.equal(await prompt.inputValue(), draft);
  const another = await page.context().newPage();
  await another.goto(url);
  await ready(another);
  assert.equal(await another.locator('#prompt').inputValue(), '', 'a separate tab starts with a separate draft');
  await another.close();

  await page.locator('#send').click();
  await page.locator('#messages[aria-busy="false"] .assistant').waitFor();
  await page.goto(url);
  await ready(page);
  assert.equal(await prompt.inputValue(), '', 'a sent draft does not return on the new-chat page');

  await prompt.fill(draft);
  await page.locator('#new-chat').click();
  await page.reload();
  await ready(page);
  assert.equal(await prompt.inputValue(), '', 'explicitly starting over clears a draft');
}

async function touchEnter(page) {
  const prompt = page.locator('#prompt');
  await prompt.fill('first touch line');
  await prompt.press('End');
  await prompt.press('Enter');
  assert.equal(await prompt.inputValue(), 'first touch line\n');
  assert.equal(await page.locator('#messages .user').count(), 0);
  await page.keyboard.insertText('second touch line');
  const sent = page.waitForRequest((request) => new URL(request.url()).pathname === '/api/chat');
  await page.locator('#send').tap();
  assert.equal((await sent).postDataJSON().content, 'first touch line\nsecond touch line');
}

async function main() {
  const browser = await chromium.launch({ executablePath, headless: true });
  const failures = [];
  try {
    for (const [issue, run, options] of [
      ['new chat layout', newChatLayout, desktop],
      ['narrow chat layout', newChatLayout, { ...mobile, viewport: { width: 320, height: 640 } }],
      [71, longPaste, desktop], [72, recentHistory, desktop], [73, deleteFromTouchSidebar, mobile],
      ['73 (hybrid)', deleteFromHybridTouchSidebar, mobile], [74, landscapeComposer, mobile], [75, firstDraft, desktop], [77, touchEnter, mobile],
      [151, searchAllHistory, { viewport: { width: 1180, height: 780 } }],
    ]) {
      const context = await browser.newContext(options);
      context.setDefaultTimeout(5000);
      try {
        await context.addCookies([{ name, value, url }]);
        const page = await context.newPage();
        await page.goto(url);
        await ready(page);
        await run(page);
        console.log(`PASS #${issue}`);
      } catch (error) {
        console.error(`FAIL #${issue}: ${error.stack}`);
        failures.push(issue);
      } finally {
        await context.close();
      }
    }
  } finally {
    await browser.close();
  }
  assert.deepEqual(failures, []);
}

main().catch((error) => {
  console.error(error);
  process.exitCode = 1;
});
