const assert = require('node:assert/strict');
const { chromium } = require('playwright-core');

const [url, executablePath] = process.argv.slice(2);
const [name, value] = process.env.CHAT_TEST_SESSION_COOKIE.split('=');

function checkStreamingMarkdown() {
  const parent = document.createElement('div');
  const render = (source, streaming = true) => window.ChatMarkdown.renderInto(parent, source, streaming);
  for (const marker of ['````', '~~~']) {
    const prefix = '# Title\n\n' + marker + 'js\n';
    const code = 'const example = "<img src=x>";\n'.repeat(160);
    render(prefix + code);
    if (parent.querySelector('code span, img') || parent.querySelector('code').textContent !== code)
      throw new Error('An open long fence should display escaped, unhighlighted code');
    const heading = parent.firstElementChild;
    render(prefix + code + marker);
    const highlighted = parent.querySelector('code .hljs-keyword');
    if (!highlighted || parent.firstElementChild !== heading) throw new Error('Closing a fence must only update the code');
    render(prefix + code + marker + '\n\nMore');
    if (parent.querySelector('code .hljs-keyword') !== highlighted) throw new Error('Rebuilt an unchanged code block');
    render(prefix + code, false);
    if (!parent.querySelector('code .hljs-keyword')) throw new Error('Final render must highlight an unterminated fence');
  }
  render('[link][ref]\n\nText');
  render('[link][ref]\n\nText\n\n[ref]: https://example.com');
  if (!parent.querySelector('a')) throw new Error('A late reference must update the earlier paragraph');

  const complete = document.createElement('div');
  let source = '';
  for (const part of ['# Title\n\n- [x] item', '\n- more\n\n> $x^2$', '\n\n|a|b|', '\n|-|-|\n|1|2|', '\n\nEnd']) {
    source += part;
    render(source);
    window.ChatMarkdown.renderInto(complete, source);
    if (parent.innerHTML !== complete.innerHTML) throw new Error('Streaming changed the structure of a Markdown block');
  }
}

async function checkRendering(page) {
  const reply = page.locator('#messages .message-content').last();
  await reply.getByText('Rendering end marker').waitFor();
  await reply.getByRole('heading', { name: 'Rendering marker' }).waitFor();
  await reply.getByText('A quote', { exact: true }).waitFor();
  await reply.getByRole('columnheader', { name: 'Name' }).waitFor();
  await reply.getByRole('cell', { name: 'Alpha' }).waitFor();
  await reply.locator('li', { hasText: 'A list item' }).waitFor();
  await reply.getByText('Task finished').waitFor();
  await reply.locator('s, del').getByText('removed').waitFor();
  await reply.locator('code').getByText('inline $math$ stays literal').waitFor();
  assert.ok(await reply.locator('.katex').count() >= 2, 'both math expressions should render');
  assert.equal(await reply.locator('script, img[onerror], a[href^="javascript:"]').count(), 0);
  assert.equal(await reply.locator('img[src^="file:"], img[src^="data:"]:not(.svg-preview)').count(), 0);
  assert.match(await reply.innerText(), /!\[Inline PNG fixture\]/);
  assert.match(await reply.innerText(), /!\[File fixture\]/);
  const webImage = reply.locator('img[alt="HTTPS image fixture"]');
  assert.equal(await webImage.getAttribute('src'), 'https://example.test/image.png');
  assert.equal(await page.evaluate(() => window.chatFixtureScriptRan), undefined);
  const external = reply.getByRole('link', { name: 'Allowed link' });
  await external.waitFor();
  assert.match(await external.getAttribute('rel'), /\bnoopener\b/);
  assert.match(await external.getAttribute('rel'), /\bnoreferrer\b/);
  return reply.innerText();
}

async function main() {
  const browser = await chromium.launch({ executablePath, headless: true });
  try {
    const context = await browser.newContext({ viewport: { width: 390, height: 844 } });
    await context.grantPermissions(['clipboard-read', 'clipboard-write'], { origin: url });
    await context.addCookies([{ name, value, url }]);
    await context.route('**/*', (route) => {
      return route.request().url().startsWith(url) ? route.continue() : route.abort();
    });
    const page = await context.newPage();
    let chatRequests = 0;
    page.on('request', (request) => {
      if (request.method() === 'POST' && request.url() === url + 'api/chat') {
        chatRequests++;
      }
    });
    await page.goto(url);
    const prompt = page.locator('#prompt');
    await page.locator('#model-select:enabled').waitFor();
    await prompt.fill('   ');
    await prompt.press('Enter');
    assert.equal(chatRequests, 0);
    assert.ok(!(await page.locator('#send').isEnabled()));

    await prompt.fill('first line');
    await prompt.press('End');
    await prompt.press('Shift+Enter');
    await page.keyboard.insertText('second line');
    assert.equal(await prompt.inputValue(), 'first line\nsecond line');
    await prompt.evaluate((element) => {
      element.dispatchEvent(new KeyboardEvent('keydown', {
        key: 'Enter', isComposing: true, bubbles: true, cancelable: true,
      }));
    });
    assert.equal(chatRequests, 0);
    assert.equal(await prompt.inputValue(), 'first line\nsecond line');

    const posted = page.waitForRequest((request) => request.method() === 'POST' && request.url() === url + 'api/chat');
    await prompt.press('Enter');
    assert.equal((await posted).postDataJSON().content, 'first line\nsecond line');
    const rendered = await checkRendering(page);
    await page.evaluate(checkStreamingMarkdown);
    await page.locator('#stop').waitFor({ state: 'hidden' });
    await page.reload();
    assert.equal(await checkRendering(page), rendered);
    const message = page.locator('#messages .message-content').last();
    for (const selector of ['pre', '.table-scroll', '.katex-display']) {
      assert.ok(await message.locator(selector).last().evaluate((element) =>
        element.scrollWidth > element.clientWidth), selector + ' should scroll within the message');
    }

    const html = message.locator('.html-artifact');
    await html.getByRole('button', { name: '预览', exact: true }).click();
    await html.getByRole('button', { name: '查看源码', exact: true }).click();
    await html.getByRole('button', { name: '复制 HTML 源码' }).click({ timeout: 3000 });
    await html.getByText('已复制', { exact: true }).waitFor();
    assert.equal(await page.evaluate(() => navigator.clipboard.readText()), '<p>These are HTML bytes.</p>\n');
    const svg = message.locator('.svg-artifact');
    await svg.getByText('查看 SVG 源码').click();
    await svg.getByRole('button', { name: '复制 SVG 源码' }).click();
    await svg.getByText('已复制', { exact: true }).waitFor();
    assert.equal(await page.evaluate(() => navigator.clipboard.readText()),
      '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 10 10"><circle cx="5" cy="5" r="4"/></svg>\n');

    function nextChatRequest() {
      return page.waitForRequest((request) => request.method() === 'POST' && request.url() === url + 'api/chat');
    }
    await prompt.fill('Retain this prompt during a disconnect');
    await context.setOffline(true);
    const firstAttempt = nextChatRequest();
    try {
      await prompt.press('Enter');
      await page.getByText('连接已断开，保存结果尚未确认，可用原请求重试。', { exact: true }).waitFor();
      assert.equal(await prompt.inputValue(), 'Retain this prompt during a disconnect');
    } finally {
      await context.setOffline(false);
    }
    const retry = nextChatRequest();
    await page.locator('#retry').click();
    assert.deepEqual((await retry).postDataJSON(), (await firstAttempt).postDataJSON());
    await page.getByRole('heading', { name: 'Rendering marker' }).nth(1).waitFor();
    await page.locator('#stop').waitFor({ state: 'hidden' });
    assert.equal(await page.getByRole('heading', { name: 'Rendering marker' }).count(), 2);
    assert.equal(await prompt.inputValue(), '');
    const browserStorage = await page.evaluate(() => JSON.stringify(Object.entries(localStorage)));
    for (const privateValue of [value, 'first line', 'Retain this prompt during a disconnect', 'Rendering end marker']) {
      assert.ok(!browserStorage.includes(privateValue), 'localStorage retained private chat data');
    }

    await page.locator('#open-sidebar').click();
    await page.locator('#sidebar').waitFor({ state: 'visible' });
    await page.locator('#model-select').waitFor({ state: 'visible' });
    assert.equal(await page.evaluate(() => document.documentElement.scrollWidth), 390);
  } finally {
    await browser.close();
  }
}

main().catch((error) => {
  process.stderr.write(error.stack + '\n');
  process.exitCode = 1;
});
