const assert = require('node:assert/strict');
const { readFile } = require('node:fs/promises');
const { join } = require('node:path');
const { chromium } = require('playwright-core');

const [url, executablePath] = process.argv.slice(2);
const [name, value] = process.env.CHAT_TEST_SESSION_COOKIE.split('=');
const uploadPath = '/api/chat/attachments';
const notes = { name: 'notes.txt', mimeType: 'text/plain', buffer: Buffer.from('attachment-e2e-notes\n') };
const imageName = 'screenshot.png';

async function addFiles(page, files) {
  const [chooser] = await Promise.all([
    page.waitForEvent('filechooser'),
    page.getByRole('button', { name: '添加附件', exact: true }).click(),
  ]);
  await chooser.setFiles(files);
}

async function send(page, expectedReply) {
  await page.getByRole('button', { name: '发送消息', exact: true }).click();
  const reply = page.locator('#messages[aria-busy="false"] .assistant').getByText(expectedReply, { exact: true });
  await reply.waitFor();
  await page.getByRole('list', { name: '待发送的附件' }).waitFor({ state: 'hidden' });
}

async function dropOntoDraft(page) {
  await page.setViewportSize({ width: 1180, height: 780 });
  const prompt = page.locator('#prompt');
  const draft = '请核对这份演示步骤。';
  const filename = '演示步骤.txt';
  const hint = page.getByText('松开以添加附件', { exact: true });
  await prompt.fill(draft);
  const textAccepted = await prompt.evaluate(element => {
    const dataTransfer = new DataTransfer();
    dataTransfer.setData('text/plain', 'plain text');
    return element.dispatchEvent(new DragEvent('dragover', { bubbles: true, cancelable: true, dataTransfer }));
  });
  assert.ok(textAccepted, 'leave plain text drops to the editor');
  const dataTransfer = await page.evaluateHandle(name => {
    const transfer = new DataTransfer();
    transfer.items.add(new File(['attachment-e2e-notes'], name, { type: 'text/plain' }));
    return transfer;
  }, filename);
  await prompt.dispatchEvent('dragenter', { dataTransfer });
  await prompt.dispatchEvent('dragover', { dataTransfer });
  await hint.waitFor();
  await prompt.dispatchEvent('dragleave', { dataTransfer });
  await hint.waitFor({ state: 'hidden' });
  await dataTransfer.dispose();
  const [upload] = await Promise.all([
    page.waitForResponse(response => new URL(response.url()).pathname === uploadPath),
    prompt.drop({ files: { ...notes, name: filename } }),
  ]);
  assert.equal(upload.status(), 201);
  await hint.waitFor({ state: 'hidden' });
  await page.getByRole('list', { name: '待发送的附件' }).getByText(filename, { exact: true }).waitFor();
  assert.equal(await prompt.inputValue(), draft);
  await send(page, '收到演示步骤和问题。');
  const message = page.getByRole('article', { name: '你', exact: true });
  await message.getByText(filename, { exact: true }).waitFor();
  assert.equal(await message.locator('.user-message-text').textContent(), draft);
}

async function sendAndRestore(page) {
  const imageBytes = await readFile(join(__dirname, '../../postman/fixtures/chat-attachment.png'));
  const pending = page.getByRole('list', { name: '待发送的附件' });
  const sendButton = page.getByRole('button', { name: '发送消息', exact: true });
  const prompt = page.getByRole('textbox', { name: '发送给 AI 的消息' });

  await prompt.fill('请对照图片和笔记。');
  await addFiles(page, [notes, { name: imageName, mimeType: 'image/png', buffer: imageBytes }]);
  await pending.getByText(notes.name, { exact: true }).waitFor();
  await pending.getByText('当前模型仅支持文字。', { exact: true }).waitFor();
  assert.equal(await sendButton.isEnabled(), false, 'text-only model must block sending an image');

  await page.locator('#model-select').click();
  const models = page.getByRole('dialog', { name: '模型和思考强度' });
  await models.getByRole('button', { name: 'local-test / vision', exact: true }).click();
  await send(page, '收到图片和笔记正文。');

  await page.reload();
  await page.getByText('收到图片和笔记正文。', { exact: true }).waitFor();
  const sent = page.getByRole('list', { name: '已发送的附件' });
  const thumbnail = sent.locator('summary').filter({ has: page.locator('img') });
  const preview = thumbnail.locator('img');
  await preview.evaluate((image) => image.decode());
  assert.equal(new URL(await preview.getAttribute('src'), url).pathname, `${uploadPath}/content`);

  await sent.locator('summary').getByText(notes.name, { exact: true }).click();
  const [download] = await Promise.all([
    page.waitForEvent('download'),
    sent.getByRole('link', { name: '打开文件', exact: true }).click(),
  ]);
  assert.equal(download.suggestedFilename(), notes.name);
  assert.deepEqual(await readFile(await download.path()), notes.buffer);

  await thumbnail.click();
  await sent.getByRole('button', { name: `追问 ${imageName}`, exact: true }).click();
  await pending.getByRole('button', { name: `移除 ${imageName}`, exact: true }).waitFor();
  await prompt.fill('请再看一次图片。');
  await send(page, '收到追问中的图片。');
}

async function retryAndRemove(page) {
  const pending = page.getByRole('list', { name: '待发送的附件' });
  const sendButton = page.getByRole('button', { name: '发送消息', exact: true });
  const uploadUrl = (target) => new URL(target).pathname === uploadPath;
  let savedUpload;
  await page.route(uploadUrl, async (route) => {
    // Let the real server save the upload, then drop the response seen by the page.
    const saved = await route.fetch({ maxRedirects: 0 });
    savedUpload = { status: saved.status(), ...(await saved.json()) };
    await route.abort('failed');
  }, { times: 1 });

  await addFiles(page, notes);
  await pending.getByText('连接失败，请重试。', { exact: true }).waitFor();
  assert.equal(savedUpload.status, 201);
  assert.equal(await sendButton.isEnabled(), false, 'a failed upload must block sending');

  const [retried] = await Promise.all([
    page.waitForResponse((response) => uploadUrl(response.url())),
    pending.getByRole('button', { name: '重试', exact: true }).click(),
  ]);
  assert.equal(retried.status(), 201);
  assert.equal((await retried.json()).attachment.id, savedUpload.attachment.id);
  await page.locator('#send:enabled').waitFor();

  const [discarded] = await Promise.all([
    page.waitForResponse((response) => new URL(response.url()).pathname === `${uploadPath}/discard`),
    pending.getByRole('button', { name: `移除 ${notes.name}`, exact: true }).click(),
  ]);
  assert.equal(discarded.status(), 200);
  assert.deepEqual(discarded.request().postDataJSON(), { id: savedUpload.attachment.id });
  await pending.waitFor({ state: 'hidden' });
  assert.equal(await sendButton.isEnabled(), false, 'removing the only file empties the composer');
}

async function sendWithoutPrompt(page) {
  const prompt = page.getByRole('textbox', { name: '发送给 AI 的消息' });
  await addFiles(page, notes);
  assert.equal(await prompt.inputValue(), '');
  await send(page, '收到单独发送的笔记。');
  await page.locator('#conversation-list').getByRole('button', { name: notes.name, exact: true }).waitFor();
  await page.reload();
  await page.getByText('收到单独发送的笔记。', { exact: true }).waitFor();
  const message = page.getByRole('article', { name: '你', exact: true });
  await message.getByRole('list', { name: '已发送的附件' }).getByText(notes.name, { exact: true }).waitFor();
  assert.equal(await message.locator('.user-message-text').count(), 0);
}

async function main() {
  const browser = await chromium.launch({ executablePath, headless: true });
  try {
    for (const [label, run] of [
      ['drop a text file onto a draft and send both', dropOntoDraft],
      ['send image and text, restore history, and reference the image', sendAndRestore],
      ['retry a saved upload after response loss and discard it', retryAndRemove],
      ['send a text attachment without a prompt', sendWithoutPrompt],
    ]) {
      const context = await browser.newContext({ viewport: { width: 1280, height: 800 } });
      context.setDefaultTimeout(5000);
      try {
        await context.addCookies([{ name, value, url }]);
        const page = await context.newPage();
        await page.goto(url);
        await page.locator('#model-select:enabled').waitFor();
        await run(page);
        console.log(`PASS ${label}`);
      } finally {
        await context.close();
      }
    }
  } finally {
    await browser.close();
  }
}

main().catch((error) => {
  console.error(error);
  process.exitCode = 1;
});
