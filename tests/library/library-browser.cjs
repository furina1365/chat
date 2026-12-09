const assert = require('node:assert/strict');
const { chromium, devices } = require('playwright-core');

const [url, executablePath] = process.argv.slice(2);
const first = process.env.CHAT_LIBRARY_FIRST_ACCOUNT;
const second = process.env.CHAT_LIBRARY_SECOND_ACCOUNT;
const password = process.env.CHAT_LIBRARY_PASSWORD;
const textName = '第一行';
const exactText = '  第一行\n\n  <b>第二行</b>  \n末尾空格  ';

async function openLibrary(page) {
  if (await page.locator('#open-sidebar').isVisible()) await page.locator('#open-sidebar').click();
  await page.getByRole('button', { name: 'Library', exact: true }).click({ timeout: 3000 });
  await page.getByRole('heading', { name: 'Library', exact: true }).waitFor();
}

async function openLogin(page, base = url) {
  await page.goto(base);
  await page.locator('#landing-login').click();
}

async function login(page, username) {
  await page.locator('#auth-identifier').fill(username);
  await page.locator('#auth-password').fill(password);
  await page.locator('#auth-submit').click();
  await page.locator('#account-name').getByText(username, { exact: true }).waitFor({ state: 'attached' });
  await page.locator('#prompt').waitFor();
}

function item(page, name) {
  return page.getByRole('list', { name: '已保存项目' }).getByRole('listitem')
    .filter({ has: page.getByText(name, { exact: true }) });
}

async function saveText(page) {
  await page.getByRole('button', { name: '粘贴文本', exact: true }).click();
  const dialog = page.getByRole('dialog');
  assert.equal(await dialog.getByLabel('标题', { exact: true }).count(), 0);
  await dialog.getByLabel('文本内容').fill(exactText);
  const saved = page.waitForRequest('**/api/library/items?kind=text**');
  await dialog.getByRole('button', { name: '保存', exact: true }).click();
  const request = await saved;
  assert.equal(new URL(request.url()).searchParams.has('name'), false);
  await item(page, textName).waitFor();
}

async function previewText(page, closeWithEscape = false) {
  const search = page.getByRole('searchbox');
  await search.fill(textName);
  const title = item(page, textName).getByRole('button', { name: textName, exact: true });
  const dialog = page.getByRole('dialog', { name: textName, exact: true });
  await title.click({ timeout: 3000 });
  const content = dialog.locator('pre');
  await content.waitFor();
  assert.equal(await content.textContent(), exactText);
  assert.equal(await content.locator('b').count(), 0);
  assert.equal(await content.evaluate((element) => getComputedStyle(element).whiteSpace), 'pre-wrap');
  if (closeWithEscape) await page.keyboard.press('Escape');
  else await dialog.getByRole('button', { name: '关闭', exact: true }).click();
  await dialog.waitFor({ state: 'hidden' });
  assert.equal(await title.evaluate((element) => document.activeElement === element), true);
  assert.equal(await search.inputValue(), textName);
  await search.fill('');
}

async function openShareEditor(page, name) {
  await item(page, name).getByRole('button', { name: '分享', exact: true }).click();
  const dialog = page.getByRole('dialog', { name: '分享', exact: true });
  await dialog.locator('#library-share-save:enabled').waitFor({ state: 'attached' });
  return dialog;
}

async function openShare(page, name) {
  const dialog = await openShareEditor(page, name);
  const link = dialog.getByRole('textbox', { name: '分享链接', exact: true });
  if (!await link.isVisible()) await dialog.getByRole('button', { name: '生成链接', exact: true }).click();
  await link.waitFor();
  return dialog;
}

async function setDefaultAccess(page, access, previous) {
  await page.getByRole('button', { name: '权限设置', exact: true }).click();
  const dialog = page.getByRole('dialog', { name: '权限设置', exact: true });
  const picker = dialog.getByRole('combobox', { name: '默认访问范围' });
  if (previous !== undefined) assert.equal(await picker.inputValue(), previous);
  await picker.selectOption(access);
  await dialog.getByRole('button', { name: '保存', exact: true }).click();
  await dialog.waitFor({ state: 'hidden' });
}

async function setItemAccess(page, name, access, previous) {
  await item(page, name).getByRole('button', { name: '权限', exact: true }).click();
  const dialog = page.getByRole('dialog', { name: '项目权限', exact: true });
  const picker = dialog.getByRole('combobox', { name: '访问范围' });
  if (previous !== undefined) assert.equal(await picker.inputValue(), previous);
  await picker.selectOption(access);
  await dialog.getByRole('button', { name: '保存', exact: true }).click();
  await dialog.waitFor({ state: 'hidden' });
}

async function withShareAddresses(page, addresses, check) {
  const target = /\/api\/library\/share(?:\?|$)/;
  await page.route(target, async (route) => {
    const request = route.request();
    const browserUrl = new URL(request.url());
    const endpoint = new URL(`${browserUrl.pathname}${browserUrl.search}`, url);
    const response = await route.fetch({
      url: endpoint.href,
      headers: { ...await request.allHeaders(), host: browserUrl.host },
    });
    assert.equal(response.status(), 200);
    const body = await response.json();
    const withAddresses = ({ token, expires_at, access }) => ({ token, expires_at, access, ...addresses });
    const json = request.method() === 'GET' ? { share: body.share && withAddresses(body.share) } : withAddresses(body);
    await route.fulfill({ response, json });
  });
  try {
    return await check();
  } finally {
    await page.unroute(target);
  }
}

async function readShareLink(dialog) {
  const link = await dialog.getByRole('textbox', { name: '分享链接', exact: true }).inputValue();
  assert.match(link, /\/#library-share=[a-f0-9]{64}$/);
  return link;
}

async function share(page, name) {
  return withShareAddresses(page, {}, async () => {
    const dialog = await openShare(page, name);
    await dialog.getByText('仅本机可用', { exact: true }).waitFor({ timeout: 5000 });
    assert.equal(await dialog.getByRole('img', { name: '分享链接二维码' }).isVisible(), false);
    const link = await readShareLink(dialog);
    assert.equal(new URL(link).origin, new URL(url).origin);
    await dialog.getByRole('button', { name: '关闭', exact: true }).click();
    return link;
  });
}

async function assertShareQr(page, dialog, link) {
  const qr = dialog.getByRole('img', { name: '分享链接二维码' });
  await qr.waitFor();
  const expected = await page.evaluate(async (expectedLink) => {
    const tools = await import('/vendor/library-tools.js');
    return tools.makeLibraryQrCode(expectedLink);
  }, link);
  assert.equal(await qr.getAttribute('src'), expected);
}

async function shareOnLan(page, name) {
  const firstOrigin = 'http://192.168.50.12:53411';
  const secondOrigin = 'http://10.11.12.13:53411';
  await withShareAddresses(page, { share_base_url: null, lan_origins: [firstOrigin, secondOrigin] }, async () => {
    const dialog = await openShare(page, name);
    const picker = dialog.getByRole('combobox', { name: '局域网地址' });
    await picker.waitFor();
    assert.deepEqual(await picker.getByRole('option').allTextContents(), [firstOrigin, secondOrigin]);
    const firstLink = await readShareLink(dialog);
    assert.equal(new URL(firstLink).origin, firstOrigin);
    await assertShareQr(page, dialog, firstLink);
    await dialog.getByRole('button', { name: '复制链接' }).click();
    const copiedStatus = dialog.getByText('已复制链接。', { exact: true });
    await copiedStatus.waitFor();
    assert.equal(await page.evaluate(() => navigator.clipboard.readText()), firstLink);

    await picker.selectOption(secondOrigin);
    const secondLink = await readShareLink(dialog);
    assert.equal(secondLink, `${secondOrigin}/${new URL(firstLink).hash}`);
    await picker.selectOption(firstOrigin);
    await picker.selectOption(secondOrigin);
    await assertShareQr(page, dialog, secondLink);
    await copiedStatus.waitFor({ state: 'hidden' });
    await dialog.getByRole('button', { name: '复制链接' }).click();
    await copiedStatus.waitFor();
    assert.equal(await page.evaluate(() => navigator.clipboard.readText()), secondLink);
    await dialog.getByRole('button', { name: '关闭', exact: true }).click();
  });
}

async function shareFromDomain(browser, name) {
  const base = new URL(url);
  base.hostname = 'library.test';
  const context = await browser.newContext();
  try {
    const page = await context.newPage();
    await openLogin(page, base.href);
    await login(page, first);
    await openLibrary(page);
    const lan = ['http://192.168.50.12:53411'];
    const canonical = 'https://files.example.test:8443';
    for (const [configured, expected] of [[null, base.origin], [canonical, canonical]]) {
      await withShareAddresses(page, { share_base_url: configured, lan_origins: lan }, async () => {
        const dialog = await openShare(page, name);
        const link = await readShareLink(dialog);
        assert.equal(new URL(link).origin, expected);
        assert.equal(await dialog.getByRole('combobox', { name: '局域网地址' }).isVisible(), false);
        await assertShareQr(page, dialog, link);
        await dialog.getByRole('button', { name: '关闭', exact: true }).click();
        if (!configured) {
          const guest = await browser.newPage();
          try {
            await guest.goto(link);
            await guest.getByRole('heading', { name, exact: true }).waitFor();
          } finally {
            await guest.close();
          }
        }
      });
    }
  } finally {
    await context.close();
  }
}

async function shareExpiryCountdown(browser, page, name, link) {
  const serverNow = Date.parse('2026-12-01T00:00:00Z');
  const expiresAt = serverNow + 6000;
  const skewedClock = { time: new Date('2040-12-01T00:00:00Z') };
  await page.clock.install(skewedClock);
  await page.route('**/api/library/items?q=**', async (route) => {
    const response = await route.fetch();
    const data = await response.json();
    const items = data.items.map((entry) => ({ ...entry, expires_at: expiresAt }));
    items.push({ id: '999999999', kind: 'file', name: '永久条目', size: 512, expires_at: null });
    const used_bytes = items.reduce((total, entry) => total + entry.size, 0);
    await route.fulfill({ response, json: { ...data, items, used_bytes, server_now: serverNow } });
  }, { times: 1 });
  const search = page.getByRole('searchbox');
  await search.fill(name);
  const row = item(page, name);
  await row.getByText(/^00:0[4-6]$/).waitFor({ timeout: 5000 });
  const column = await page.locator('.library-list-columns').getByText('剩余时间', { exact: true }).boundingBox();
  const timer = await row.locator('.library-item-lifetime').boundingBox();
  assert.ok(Math.abs(column.x - timer.x) < 1);

  await withShareAddresses(page, {
    share_base_url: 'https://files.example.test', server_now: serverNow, expires_at: expiresAt,
  }, async () => {
    const dialog = await openShare(page, name);
    await dialog.getByText(/剩余 00:0[4-6]/).waitFor();
    await dialog.getByRole('img', { name: '分享链接二维码' }).waitFor();
    await page.clock.runFor(3000);
    await dialog.getByText(/剩余 00:0[1-3]/).waitFor();
    await page.clock.runFor(4000);
    await dialog.getByText('分享链接已到期。', { exact: true }).waitFor();
    assert.equal(await dialog.getByRole('button', { name: '复制链接' }).isDisabled(), true);
    assert.equal(await dialog.getByRole('img', { name: '分享链接二维码' }).isVisible(), false);
    await dialog.getByRole('button', { name: '关闭', exact: true }).click();
  });
  await row.waitFor({ state: 'detached' });
  await item(page, '永久条目').getByText('长期保留', { exact: true }).waitFor();
  assert.match(await page.locator('#library-quota').textContent(), /^已用 512 B \//);
  await search.fill('');
  await row.getByRole('button', { name: '分享' }).waitFor();

  const guest = await browser.newPage();
  try {
    await guest.clock.install(skewedClock);
    await guest.route('**/api/library/shared?token=**', async (route) => {
      const response = await route.fetch();
      const data = await response.json();
      await route.fulfill({ response, json: { ...data, server_now: serverNow, expires_at: expiresAt } });
    }, { times: 1 });
    await guest.goto(link);
    await guest.getByText(/剩余 00:0[4-6]/).waitFor();
    const copy = guest.getByRole('button', { name: '复制文本' });
    assert.equal(await copy.isEnabled(), true);
    await guest.clock.runFor(7000);
    await guest.getByText('分享链接已失效。', { exact: true }).waitFor();
    assert.equal(await copy.isDisabled(), true);
  } finally {
    await guest.close();
  }
}

async function receiverLogin(page, label, username) {
  await page.getByRole('button', { name: label, exact: true }).click();
  await page.locator('#auth-identifier').fill(username);
  await page.locator('#auth-password').fill(password);
  await page.locator('#auth-submit').click();
}

async function ownerShareAccess(browser, page, name) {
  await setItemAccess(page, name, 'owner', 'default');
  const editor = await openShare(page, name);
  await editor.getByText('访问范围：仅自己', { exact: true }).waitFor();
  assert.equal(await editor.getByRole('combobox', { name: '访问范围' }).count(), 0);
  const privateLink = await readShareLink(editor);
  await editor.getByRole('button', { name: '关闭', exact: true }).click();

  const guest = await browser.newPage();
  try {
    await guest.goto(privateLink);
    await guest.getByText('请登录有访问权限的 Chat 账号。', { exact: true }).waitFor();
    assert.equal(await guest.getByRole('heading', { name, exact: true }).count(), 0);
    await receiverLogin(guest, '登录', second);
    await guest.getByText('当前账号无权查看此分享。', { exact: true }).waitFor();
    assert.equal(guest.url(), privateLink);
    assert.equal(await guest.getByRole('heading', { name, exact: true }).count(), 0);
    assert.equal(await guest.getByRole('button', { name: '下载文件' }).isVisible(), false);
    await receiverLogin(guest, '切换账号', first);
    await guest.getByRole('heading', { name, exact: true }).waitFor();
    assert.equal(guest.url(), privateLink);
    const downloaded = guest.waitForEvent('download');
    await guest.getByRole('button', { name: '下载文件' }).click();
    assert.equal((await downloaded).suggestedFilename(), name);
  } finally {
    await guest.close();
  }

  await openShare(page, name);
  assert.equal(await readShareLink(editor), privateLink);
  await editor.getByRole('button', { name: '关闭', exact: true }).click();
  await setItemAccess(page, name, 'default', 'owner');
  await openShare(page, name);
  await editor.getByText('访问范围：知道链接的人', { exact: true }).waitFor();
  const publicLink = await readShareLink(editor);
  assert.notEqual(publicLink, privateLink);
  await editor.getByRole('button', { name: '关闭', exact: true }).click();

  const anonymous = await browser.newPage();
  try {
    await anonymous.goto(privateLink);
    await anonymous.getByText('分享链接已失效。', { exact: true }).waitFor();
    await anonymous.goto(publicLink);
    await anonymous.getByRole('heading', { name, exact: true }).waitFor();
    await setItemAccess(page, name, 'owner', 'default');
    await openShare(page, name);
    assert.notEqual(await readShareLink(editor), publicLink);
    await anonymous.reload();
    await anonymous.getByText('分享链接已失效。', { exact: true }).waitFor();
  } finally {
    await anonymous.close();
  }
  await editor.getByRole('button', { name: '关闭', exact: true }).click();
}

async function uploadAndRetry(page) {
  const attempts = [];
  const target = '**/api/library/items?kind=file**';
  await page.route(target, async (route) => {
    const request = route.request();
    const query = new URL(request.url()).searchParams;
    if (query.get('name') === '重试.bin') {
      attempts.push(query.get('request_id'));
      assert.ok(request.headers()['x-chat-session']);
      if (attempts.length === 1) {
        const response = await route.fetch();
        assert.equal(response.status(), 201);
        await route.abort();
        return;
      }
    }
    await route.continue();
  });
  await page.locator('input[type=file]#library-files').setInputFiles([
    { name: '重试.bin', mimeType: 'application/octet-stream', buffer: Buffer.from([0, 255, 9]) },
    { name: '空文件.bin', mimeType: 'application/octet-stream', buffer: Buffer.alloc(0) },
  ]);
  await page.getByRole('button', { name: '重试 重试.bin', exact: true }).click();
  await item(page, '空文件.bin').waitFor();
  await item(page, '重试.bin').waitFor();
  await page.getByRole('button', { name: '重试 重试.bin', exact: true }).waitFor({ state: 'detached' });
  assert.equal(attempts.length, 2);
  assert.equal(attempts[0], attempts[1]);
  assert.equal(await item(page, '重试.bin').count(), 1);
  await page.unroute(target);
}

async function dropAndCancel(page) {
  const devtools = await page.context().newCDPSession(page);
  const requestPattern = '**/api/library/items?kind=file&name=cancel.bin**';
  await devtools.send('Network.emulateNetworkConditions', {
    offline: false, latency: 0, downloadThroughput: -1, uploadThroughput: 32 * 1024,
  });
  const files = await page.evaluateHandle(() => {
    const data = new DataTransfer();
    data.items.add(new File([new Uint8Array(512 * 1024)], 'cancel.bin'));
    return data;
  });
  try {
    const sent = page.waitForRequest(requestPattern);
    await page.locator('#library-dropzone').dispatchEvent('drop', { dataTransfer: files });
    const original = await sent;
    await page.getByRole('progressbar', { name: 'cancel.bin 上传进度' }).waitFor();
    await page.getByRole('button', { name: '取消 cancel.bin' }).click();
    const retry = page.getByRole('button', { name: '重试 cancel.bin' });
    await retry.waitFor();
    assert.equal(await item(page, 'cancel.bin').count(), 0);

    await devtools.send('Network.emulateNetworkConditions', {
      offline: false, latency: 0, downloadThroughput: -1, uploadThroughput: -1,
    });
    const resending = page.waitForRequest(requestPattern);
    await retry.click();
    const repeated = await resending;
    const key = (request) => new URL(request.url()).searchParams.get('request_id');
    assert.ok(key(original));
    assert.equal(key(original), key(repeated));
    await item(page, 'cancel.bin').waitFor();
  } finally {
    await devtools.detach();
    await files.dispose();
  }
}

async function savingIsNotCancellable(page) {
  const devtools = await page.context().newCDPSession(page);
  const intercepted = Promise.withResolvers();
  await devtools.send('Fetch.enable', {
    patterns: [{ urlPattern: '*/api/library/items?kind=file&name=saving.bin*', requestStage: 'Response' }],
  });
  devtools.on('Fetch.requestPaused', (event) => intercepted.resolve(event));
  const complete = page.waitForResponse('**/api/library/items?kind=file&name=saving.bin**');
  try {
    await page.locator('#library-files').setInputFiles({
      name: 'saving.bin', mimeType: 'application/octet-stream', buffer: Buffer.from('saving'),
    });
    const paused = await intercepted.promise;
    assert.equal(paused.responseStatusCode, 201);
    const transfer = page.locator('#library-transfer-list').getByRole('listitem')
      .filter({ has: page.getByText('saving.bin', { exact: true }) });
    await transfer.getByText('正在保存…', { exact: true }).waitFor();
    const cancel = transfer.getByRole('button', { name: '取消 saving.bin' });
    assert.ok(!await cancel.isVisible() || await cancel.isDisabled());
    await devtools.send('Fetch.continueResponse', { requestId: paused.requestId });
    assert.equal((await complete).status(), 201);
    await item(page, 'saving.bin').waitFor();
  } finally {
    await devtools.detach();
  }
}

async function savePdfAfterFailure(page) {
  const name = 'retry-output.pdf';
  const attempts = [];
  await page.route('**/api/library/items?kind=file&name=retry-output.pdf**', async (route) => {
    attempts.push(new URL(route.request().url()).searchParams.get('request_id'));
    if (attempts.length === 1) {
      await route.fulfill({ status: 409, json: { code: 'library_quota_exceeded', error: '个人 Library 容量不足。' } });
    } else if (attempts.length === 2) {
      const response = await route.fetch();
      assert.equal(response.status(), 201);
      await route.abort();
    } else {
      await route.continue();
    }
  });
  try {
    await page.getByRole('button', { name: '图片转 PDF', exact: true }).click();
    const dialog = page.getByRole('dialog', { name: '图片转 PDF' });
    await dialog.locator('input[type=file]').setInputFiles({
      name: 'pixel.png', mimeType: 'image/png',
      buffer: Buffer.from('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+/orkAAAAASUVORK5CYII=', 'base64'),
    });
    await dialog.getByLabel('文件名').fill(name);
    await dialog.getByRole('button', { name: '生成 PDF' }).click();
    const save = dialog.getByRole('button', { name: '保存到资料库' });
    await save.click();
    const error = dialog.getByRole('alert');
    await error.getByText('个人 Library 容量不足。', { exact: true }).waitFor({ timeout: 5000 });
    const downloaded = page.waitForEvent('download');
    await dialog.getByRole('link', { name: '下载 PDF' }).click();
    assert.equal((await downloaded).suggestedFilename(), name);

    await save.click();
    await error.getByText(/连接已断开/).waitFor();
    await save.click();
    await dialog.waitFor({ state: 'hidden' });
    await item(page, name).waitFor();
    assert.equal(attempts.length, 3);
    assert.ok(attempts[0]);
    assert.equal(new Set(attempts).size, 1);
    assert.equal(await item(page, name).count(), 1);
  } finally {
    await page.unroute('**/api/library/items?kind=file&name=retry-output.pdf**');
  }
}

async function browserLibrary() {
  const browser = await chromium.launch({
    executablePath, headless: true,
    args: ['--no-sandbox', '--no-proxy-server', '--host-resolver-rules=MAP library.test 127.0.0.1'],
  });
  try {
    const desktop = await browser.newContext({
      viewport: { width: 1180, height: 780 }, permissions: ['clipboard-read', 'clipboard-write'],
    });
    const switching = await desktop.newPage();
    await openLogin(switching);
    const page = await desktop.newPage();
    await openLogin(page);
    await login(page, first);
    await openLibrary(page);
    await page.locator('.library-list-columns').getByText('剩余时间', { exact: true }).waitFor({ timeout: 5000 });
    await page.getByText('新条目在 10 分钟后自动清理', { exact: true }).waitFor();
    await setDefaultAccess(page, 'public', 'owner');
    await savePdfAfterFailure(page);
    await saveText(page);
    await previewText(page, true);
    await item(page, textName).getByRole('button', { name: '复制文本', exact: true }).click();
    await page.getByRole('status').getByText('已复制文本。', { exact: true }).waitFor();
    assert.equal(await page.evaluate(() => navigator.clipboard.readText()), exactText);
    const textLink = await share(page, textName);
    await shareOnLan(page, textName);
    await shareFromDomain(browser, textName);
    await shareExpiryCountdown(browser, page, textName, textLink);
    await uploadAndRetry(page);
    await dropAndCancel(page);
    await savingIsNotCancellable(page);
    await ownerShareAccess(browser, page, 'saving.bin');
    const fileLink = await share(page, '重试.bin');

    const phone = await browser.newContext({ ...devices['Pixel 7'], permissions: ['clipboard-read', 'clipboard-write'] });
    await phone.addInitScript(() => { Object.defineProperty(window, 'BroadcastChannel', { value: undefined }); });
    const receiving = await phone.newPage();
    await receiving.goto(textLink);
    await receiving.getByRole('heading', { name: textName, exact: true }).waitFor();
    await receiving.getByRole('button', { name: '复制文本', exact: true }).click();
    await receiving.getByText('已复制文本。', { exact: true }).waitFor();
    assert.equal(await receiving.evaluate(() => navigator.clipboard.readText()), exactText);
    await receiving.goto(fileLink);
    await receiving.getByRole('heading', { name: '重试.bin', exact: true }).waitFor();
    const downloaded = receiving.waitForEvent('download');
    await receiving.getByRole('button', { name: '下载文件', exact: true }).click();
    assert.equal((await downloaded).suggestedFilename(), '重试.bin');

    await openLogin(receiving);
    await login(receiving, first);
    await openLibrary(receiving);
    await previewText(receiving);
    await receiving.getByRole('searchbox').fill('空文件');
    await item(receiving, '空文件.bin').waitFor();
    await item(receiving, '空文件.bin').getByText('剩余时间', { exact: true }).waitFor();
    await item(receiving, textName).waitFor({ state: 'detached' });
    assert.equal(await receiving.locator('#library-page').evaluate((element) => element.scrollWidth > element.clientWidth), false);

    await item(page, textName).getByRole('button', { name: '删除', exact: true }).click();
    await page.getByRole('dialog').getByRole('button', { name: '删除', exact: true }).click();
    await item(page, textName).waitFor({ state: 'detached' });
    await receiving.goto(textLink);
    await receiving.getByText(/链接已失效/).waitFor();

    const requested = Promise.withResolvers();
    const finish = Promise.withResolvers();
    await page.route('**/api/library/items?q=**', async (route) => {
      const response = await route.fetch();
      assert.equal(response.status(), 200);
      requested.resolve();
      await finish.promise;
      await route.fulfill({ response }).catch(() => {});
    }, { times: 1 });
    await page.getByRole('searchbox').fill('重试');
    try {
      await requested.promise;
      await login(switching, second);
      await page.locator('#library-page').waitFor({ state: 'hidden' });
    } finally {
      finish.resolve();
    }
    assert.equal(await page.getByText('重试.bin', { exact: true }).count(), 0);
    await page.reload();
    await page.locator('#account-name').getByText(second, { exact: true }).waitFor({ state: 'attached' });
    await openLibrary(page);
    await page.getByText('还没有保存项目。', { exact: true }).waitFor();
  } finally {
    await browser.close();
  }
}

module.exports = { openLibrary };
if (require.main === module) {
  browserLibrary().catch((error) => { console.error(error); process.exitCode = 1; });
}
