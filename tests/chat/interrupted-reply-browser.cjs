const assert = require('node:assert/strict');
const { chromium } = require('playwright-core');

const [url, executablePath] = process.argv.slice(2);
const [name, value] = process.env.CHAT_TEST_SESSION_COOKIE.split('=');
const question = 'browser-disconnect: continue this reply';

async function main() {
  const browser = await chromium.launch({ executablePath, headless: true });
  try {
    const context = await browser.newContext();
    context.setDefaultTimeout(10000);
    await context.addCookies([{ name, value, url }]);

    const page = await context.newPage();
    await page.goto(url);
    await page.getByRole('textbox', { name: '发送给 AI 的消息' }).fill(question);
    await page.getByRole('button', { name: '发送消息', exact: true }).click();
    await page.locator('#messages[aria-busy="true"] .assistant.streaming .message-content')
      .getByText('Before', { exact: true }).waitFor();
    const conversationUrl = page.url();
    assert.match(new URL(conversationUrl).pathname, /^\/c\/\d+$/);
    await page.close();

    const reopened = await context.newPage();
    await reopened.goto(conversationUrl);
    const messages = reopened.locator('#messages[aria-busy="false"]');
    const answer = messages.getByRole('article', { name: 'AI 的回复', exact: true });
    const continuation = answer.getByRole('button', { name: '继续生成', exact: true });
    await continuation.waitFor();
    await answer.getByText('Before', { exact: true }).waitFor();
    await answer.getByText('客户端连接已断开，生成已中断。', { exact: true }).waitFor();
    const originalId = await answer.getAttribute('data-message-id');
    assert.ok(originalId);

    await continuation.click();
    await answer.getByText('Before after', { exact: true }).waitFor();
    assert.equal(await answer.getAttribute('data-message-id'), originalId);
    await continuation.waitFor({ state: 'hidden' });

    await reopened.reload();
    await answer.getByText('Before after', { exact: true }).waitFor();
    assert.equal(await answer.getAttribute('data-message-id'), originalId);
    assert.equal(await messages.getByRole('article').count(), 2);
    await messages.getByRole('article', { name: '你', exact: true }).getByText(question, { exact: true }).waitFor();
  } finally {
    await browser.close();
  }
}

main().catch((error) => {
  console.error(error);
  process.exitCode = 1;
});
