const assert = require('node:assert/strict');
const { chromium } = require('playwright-core');

const [url, executablePath] = process.argv.slice(2);

async function checkOverlappingHistoryPages(context) {
  const created = await context.request.post(url + 'api/conversations', {
    headers: { 'X-Chat-Request': '1' },
    data: { title: 'Another conversation for pagination' },
  });
  assert.equal(created.status(), 201);
  const page = await context.newPage();
  let firstPageItem;
  await page.route(/\/api\/conversations(?:\?.*)?$/, async (route) => {
    const endpoint = new URL(route.request().url());
    const more = endpoint.searchParams.has('before_id');
    endpoint.searchParams.set('limit', '2');
    const response = await route.fetch({ url: endpoint.href });
    const data = await response.json();
    // Simulate a later page repeating a conversation the browser already rendered.
    if (more) data.items.unshift(firstPageItem);
    else firstPageItem = data.items[0];
    await route.fulfill({ response, json: data });
  });
  await page.goto(url);
  const more = page.locator('#more-history');
  await more.waitFor();
  const links = page.locator('#conversation-list .conversation-link');
  assert.equal(await links.count(), 2);
  await more.click();
  await more.waitFor({ state: 'hidden' });
  const titles = await links.allTextContents();
  assert.equal(titles.length, 3);
  assert.equal(new Set(titles).size, 3);
  await page.close();
}

async function main() {
  const browser = await chromium.launch({ executablePath });
  try {
    const context = await browser.newContext({ viewport: { width: 1280, height: 800 } });
    const cookie = process.env.CHAT_TEST_SESSION_COOKIE;
    const separator = cookie.indexOf('=');
    await context.addCookies([{ name: cookie.slice(0, separator), value: cookie.slice(separator + 1), url }]);

    const page = await context.newPage();
    let nativeDialogs = 0;
    let renameRequests = 0;
    page.on('dialog', async (dialog) => {
      nativeDialogs += 1;
      await dialog.dismiss();
    });
    page.on('request', (request) => {
      if (new URL(request.url()).pathname === '/api/conversation/rename') renameRequests += 1;
    });

    await page.goto(url);
    await page.locator('#prompt:enabled').waitFor();

    const initialTitle = 'initial question';
    await page.locator('#prompt').fill(initialTitle);
    await page.locator('#send').click();
    await page.locator('#messages[aria-busy="false"] .message.assistant').waitFor({ timeout: 5000 });
    assert.equal(await page.locator('#rename-conversation').count(), 0, 'topbar must not have #rename-conversation button');
    assert.equal(await page.locator('#rename-form button').count(), 0, 'topbar rename form must not have confirm/cancel buttons');

    // 1. Sidebar inline rename opens without native prompt; Escape cancels cleanly
    const firstRow = page.locator('#conversation-list .conversation-item').first();
    await firstRow.hover();
    await firstRow.locator('.rename-conversation-item').click();
    const sidebarInput = firstRow.locator('input.sidebar-rename-input');
    await sidebarInput.waitFor({ state: 'visible' });
    assert.equal(await firstRow.locator('.sidebar-rename-form button').count(), 0, 'sidebar rename form must not have confirm/cancel buttons');
    assert.equal(nativeDialogs, 0, 'must not trigger browser window.prompt');
    assert.equal(await sidebarInput.evaluate((el) => el === document.activeElement), true);
    assert.equal(await sidebarInput.inputValue(), initialTitle);
    assert.equal(await firstRow.locator('.conversation-link').isVisible(), false);

    await sidebarInput.fill('discarded sidebar draft');
    await sidebarInput.press('Escape');
    await firstRow.locator('.conversation-link').waitFor({ state: 'visible' });
    assert.equal(await firstRow.locator('.sidebar-rename-form').isVisible(), false);
    assert.equal(await firstRow.locator('.conversation-link').textContent(), initialTitle);
    assert.equal(renameRequests, 0, 'canceling rename must not send API request');

    // 2. Submitting sidebar inline rename via Enter updates sidebar, topbar title, and document.title
    const sidebarTitle = '侧边栏重命名 🎯';
    await firstRow.hover();
    await firstRow.locator('.rename-conversation-item').click();
    await sidebarInput.waitFor({ state: 'visible' });
    await sidebarInput.fill(`  ${sidebarTitle}  `);
    const sidebarRenameResp = page.waitForResponse((response) => response.request().method() === 'POST'
      && new URL(response.url()).pathname === '/api/conversation/rename');
    await sidebarInput.press('Enter');
    assert.equal((await sidebarRenameResp).status(), 200);
    assert.equal(renameRequests, 1);

    await firstRow.locator('.conversation-link').waitFor({ state: 'visible' });
    assert.equal(await firstRow.locator('.sidebar-rename-form').isVisible(), false);
    assert.equal(await firstRow.locator('.conversation-link').textContent(), sidebarTitle);
    assert.equal(await page.locator('#conversation-title').textContent(), sidebarTitle);
    assert.equal(await page.title(), `Chat · ${sidebarTitle}`);

    // 3. Create a second conversation and rename inactive row by clicking outside (blur confirms without switching chat)
    await page.locator('#new-chat').click();
    const secondTitle = 'second conversation';
    await page.locator('#prompt').fill(secondTitle);
    await page.locator('#send').click();
    await page.locator('#messages[aria-busy="false"] .message.assistant').waitFor({ timeout: 5000 });
    assert.equal(await page.locator('#conversation-title').textContent(), secondTitle);

    const inactiveRow = page.locator('#conversation-list .conversation-item:not(.active)');
    assert.equal(await inactiveRow.locator('.conversation-link').textContent(), sidebarTitle);
    const inactiveNewTitle = '非当前对话改名';
    await inactiveRow.hover();
    await inactiveRow.locator('.rename-conversation-item').click();
    const inactiveInput = inactiveRow.locator('input.sidebar-rename-input');
    await inactiveInput.waitFor({ state: 'visible' });
    await inactiveInput.fill(inactiveNewTitle);
    const inactiveRenameResp = page.waitForResponse((response) => response.request().method() === 'POST'
      && new URL(response.url()).pathname === '/api/conversation/rename');
    await page.locator('#messages').click({ position: { x: 12, y: 12 } });
    assert.equal((await inactiveRenameResp).status(), 200);
    assert.equal(renameRequests, 2);

    await page.locator('#conversation-list .conversation-item').filter({ hasText: inactiveNewTitle }).waitFor();
    assert.equal(await page.locator('#conversation-title').textContent(), secondTitle, 'renaming inactive row must not switch active chat');
    assert.equal(await page.locator('#conversation-list .conversation-item.active .conversation-link').textContent(), secondTitle);

    // 4. Double-clicking topbar title opens compact inline editor; blank/oversized Enter validation works
    await page.locator('#conversation-title').dblclick();
    await page.locator('#rename-input:visible').waitFor();
    assert.equal(await page.evaluate(() => document.activeElement?.id), 'rename-input');
    assert.equal(await page.locator('#rename-input').inputValue(), secondTitle);
    assert.equal(await page.locator('#conversation-title').isVisible(), false);

    await page.locator('#rename-input').fill('hi');
    const shortBox = await page.locator('#rename-input').boundingBox();
    assert.ok(shortBox && shortBox.width <= 120, `short title input should stay compact, got width=${shortBox?.width}`);

    await page.locator('#rename-input').fill('   ');
    await page.locator('#rename-input').press('Enter');
    await page.locator('#status').getByText('请输入对话标题。').waitFor();
    assert.equal(await page.locator('#rename-form').isVisible(), true);
    assert.equal(renameRequests, 2);

    await page.locator('#rename-input').fill('中'.repeat(90));
    await page.locator('#rename-input').press('Enter');
    await page.locator('#status').getByText('对话标题须为 1–256 字节。').waitFor();
    assert.equal(await page.locator('#rename-form').isVisible(), true);
    assert.equal(renameRequests, 2);

    // 5. Clicking outside commits valid topbar rename; clicking outside on blank input reverts cleanly
    const nextTitle = '自定义标题 🎉';
    await page.locator('#rename-input').fill(`  ${nextTitle}  `);
    const renameResponse = page.waitForResponse((response) => response.request().method() === 'POST'
      && new URL(response.url()).pathname === '/api/conversation/rename');
    await page.locator('#messages').click({ position: { x: 12, y: 12 } });
    assert.equal((await renameResponse).status(), 200);
    assert.equal(renameRequests, 3);

    await page.locator('#conversation-title:visible').waitFor();
    assert.equal(await page.locator('#rename-form').isVisible(), false);
    assert.equal(await page.locator('#conversation-title').textContent(), nextTitle);
    assert.equal(await page.locator('#conversation-list .conversation-item.active .conversation-link').textContent(), nextTitle);
    assert.equal(await page.title(), `Chat · ${nextTitle}`);
    assert.equal(await page.locator('#status').textContent(), '');

    await page.locator('#conversation-title').dblclick();
    await page.locator('#rename-input:visible').waitFor();
    await page.locator('#rename-input').fill('   ');
    await page.locator('#messages').click({ position: { x: 12, y: 12 } });
    await page.locator('#conversation-title:visible').waitFor();
    assert.equal(await page.locator('#conversation-title').textContent(), nextTitle);
    assert.equal(renameRequests, 3, 'blurring blank title should cancel without API request');

    // 6. Both renames persist across reload
    await page.reload();
    await page.locator('#prompt:enabled').waitFor();
    assert.equal(await page.locator('#conversation-title').textContent(), nextTitle);
    assert.equal(await page.locator('#conversation-list .conversation-item.active .conversation-link').textContent(), nextTitle);
    await page.locator('#conversation-list .conversation-item').filter({ hasText: inactiveNewTitle }).waitFor();

    // 7. Mobile 390x844 sidebar inline rename fits cleanly without horizontal overflow
    const mobile = await context.newPage();
    await mobile.setViewportSize({ width: 390, height: 844 });
    await mobile.goto(page.url());
    await mobile.locator('#prompt:enabled').waitFor();
    await mobile.locator('#open-sidebar').click();
    const mobileActiveRow = mobile.locator('#conversation-list .conversation-item.active');
    await mobileActiveRow.locator('.rename-conversation-item').waitFor({ state: 'visible' });
    await mobileActiveRow.locator('.rename-conversation-item').click();
    const mobileSidebarInput = mobileActiveRow.locator('input.sidebar-rename-input');
    await mobileSidebarInput.waitFor({ state: 'visible' });
    const mobileTitle = '移动端重命名';
    await mobileSidebarInput.fill(mobileTitle);
    const mobileOverflow = await mobile.evaluate(() => ({
      scrollWidth: document.documentElement.scrollWidth,
      innerWidth: window.innerWidth,
    }));
    assert.ok(mobileOverflow.scrollWidth <= mobileOverflow.innerWidth, `unexpected overflow: ${JSON.stringify(mobileOverflow)}`);
    const mobileRenameResp = mobile.waitForResponse((response) => response.request().method() === 'POST'
      && new URL(response.url()).pathname === '/api/conversation/rename');
    await mobileSidebarInput.press('Enter');
    assert.equal((await mobileRenameResp).status(), 200);
    await mobileActiveRow.locator('.conversation-link').waitFor({ state: 'visible' });
    assert.equal(await mobileActiveRow.locator('.conversation-link').textContent(), mobileTitle);
    assert.equal(await mobile.locator('#conversation-title').textContent(), mobileTitle);
    await mobile.close();
    await checkOverlappingHistoryPages(context);
  } finally {
    await browser.close();
  }
}

main().catch((error) => {
  console.error(error);
  process.exitCode = 1;
});
