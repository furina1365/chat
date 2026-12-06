const assert = require('node:assert/strict');
const { chromium } = require('playwright-core');

const [url, executablePath] = process.argv.slice(2);
const hint = '模型拒绝回答此问题。';

async function main() {
  const browser = await chromium.launch({ executablePath });
  try {
    const context = await browser.newContext();
    const cookie = process.env.CHAT_TEST_SESSION_COOKIE;
    const separator = cookie.indexOf('=');
    await context.addCookies([{ name: cookie.slice(0, separator), value: cookie.slice(separator + 1), url }]);
    const page = await context.newPage();
    await page.goto(url);
    await page.locator('#prompt:enabled').waitFor();
    const reply = page.locator('#messages[aria-busy="false"] .message.assistant');

    async function checkReply(text, expectsHint) {
      await reply.waitFor();
      const body = reply.getByText(text, { exact: true });
      assert.equal(await body.count(), 1, `expected one visible reply: ${text}`);
      assert.equal(await body.isVisible(), true);
      assert.equal(await reply.getByText(hint, { exact: true }).count(), Number(expectsHint));
      assert.equal(await reply.getByRole('button', { name: '复制回复' }).count(), Number(!expectsHint));
    }

    for (const [prompt, text] of [['refusal-at-text-limit', hint], ['refusal-with-body', '模型提供的拒答说明。']]) {
      await page.locator('#new-chat').click();
      let failedHistory;
      if (text === hint) {
        const historyUrl = /\/api\/conversation\?id=\d+$/;
        // 在历史刷新失败时验证 SSE 完成后的本地回复，再通过正常刷新验证历史回复。
        await page.route(historyUrl, (route) => route.fulfill({
          status: 503, json: { code: 'unavailable', error: '历史暂不可用。' },
        }), { times: 1 });
        failedHistory = page.waitForResponse((response) => response.status() === 503 && historyUrl.test(response.url()));
      }
      await page.locator('#prompt').fill(prompt);
      await page.locator('#send').click();
      if (failedHistory) await failedHistory;
      await checkReply(text, text === hint);
      await page.reload();
      await checkReply(text, text === hint);
      if (text === hint) {
        const thinking = reply.locator('details.thinking');
        await thinking.locator('summary').click();
        assert.equal(await thinking.evaluate((node) => node.open), true);
      }
    }
  } finally {
    await browser.close();
  }
}

main().catch(error => { console.error(error); process.exitCode = 1; });
