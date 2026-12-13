const assert = require('node:assert/strict');
const { on } = require('node:events');
const { chromium } = require('playwright-core');

const [url, executablePath] = process.argv.slice(2);
const username = process.env.CHAT_LANDING_USER;
const password = process.env.CHAT_LANDING_PASSWORD;
const tag = process.env.CHAT_LANDING_TAG;

async function openLanding(page, background) {
  const assets = [];
  page.on('request', request => assets.push(new URL(request.url()).pathname));
  const [image] = await Promise.all([
    page.waitForResponse(response => new URL(response.url()).pathname.startsWith('/assets/coast-'), { timeout: 5000 }),
    page.goto(url),
  ]);
  assert.ok(image.ok());
  assert.equal(image.headers()['content-type'], 'image/webp');
  assert.match(image.headers()['cache-control'], /\bimmutable\b/);
  assert.equal(await image.finished(), null);
  assert.deepEqual(assets.filter(path => path.startsWith('/assets/coast-')), [background]);
  assert.ok(!assets.includes('/vendor/markdown.js') && !assets.includes('/vendor/katex.css'),
    'the composer should be usable before downloading the Markdown renderer');
  return assets;
}

async function checkWarmCache(context) {
  // Use a second tab with no request interception. Routing disables Chromium's HTTP cache.
  const page = await context.newPage();
  const network = await context.newCDPSession(page);
  const memoryHits = new Set();
  network.on('Network.requestServedFromCache', ({ requestId }) => memoryHits.add(requestId));
  await network.send('Network.enable');
  // DevTools can deliver cache events after Playwright has finished the corresponding response.
  const responses = on(network, 'Network.responseReceived', { signal: AbortSignal.timeout(10000) });
  const pending = new Set(['/assets/coast-day.webp', '/src/app.js', '/src/styles.css', '/src/library-tools.css']);
  await openLanding(page, '/assets/coast-day.webp');
  for await (const [{ requestId, response }] of responses) {
    const path = new URL(response.url).pathname;
    if (!pending.delete(path)) continue;
    assert.ok(response.fromDiskCache || memoryHits.has(requestId), `the next visit should use the cached ${path}`);
    if (!pending.size) break;
  }
  await page.close();
}

async function checkDelayedAssets(browser) {
  const page = await browser.newPage({ viewport: { width: 390, height: 844 }, isMobile: true });
  page.setDefaultTimeout(5000);
  const image = Promise.withResolvers();
  const renderer = Promise.withResolvers();
  await page.route('**/assets/coast-*', route => image.resolve(route), { times: 1 });
  await page.route('**/vendor/markdown.js*', route => renderer.resolve(route), { times: 1 });
  await Promise.all([
    page.waitForRequest('**/assets/coast-day-sm.webp*'),
    page.goto(url, { waitUntil: 'domcontentloaded' }),
  ]);

  const prompt = page.locator('#landing-prompt');
  const draft = '图片还在加载，先写下问题。';
  await prompt.fill(draft);
  await page.locator('#landing-send:enabled').waitFor();
  const before = await prompt.boundingBox();
  const blockedImage = await image.promise;
  const [response] = await Promise.all([
    page.waitForResponse('**/assets/coast-day-sm.webp*'),
    blockedImage.continue(),
  ]);
  assert.ok(response.ok());
  assert.equal(await response.finished(), null);
  assert.deepEqual(await prompt.boundingBox(), before, 'the background must not move the composer');
  assert.equal(await prompt.inputValue(), draft);

  await Promise.all([
    page.waitForRequest('**/vendor/markdown.js*'),
    page.locator('#landing-examples [data-demo-scene="reasoning"]').click(),
  ]);
  const answer = page.locator('.demo-assistant > .message-content');
  await answer.waitFor();
  assert.match(await answer.innerText(), /function geo/);
  assert.equal(await answer.locator('pre, .katex').count(), 0);
  await (await renderer.promise).continue();
  await answer.locator('.katex-display').waitFor();
  assert.match(await answer.locator('pre code').innerText(), /function geo/);
  await page.locator('#demo-back').click();
  assert.equal(await prompt.inputValue(), draft);
  await page.close();
}

async function main() {
  const browser = await chromium.launch({ executablePath });
  try {
    const context = await browser.newContext({ viewport: { width: 1280, height: 800 } });
    const page = await context.newPage();
    const assets = await openLanding(page, '/assets/coast-day.webp');
    await checkWarmCache(context);
    await checkDelayedAssets(browser);

    // 1. Guests can draft a message before logging in
    await page.locator('#landing-title:visible').waitFor();
    await page.locator('#landing-login:visible').waitFor();
    assert.equal(await page.locator('#auth-dialog').evaluate((el) => el.open), false);
    const prompt = page.locator('#landing-prompt');
    assert.ok(await prompt.isVisible());
    assert.ok(await page.locator('#landing-send').isDisabled());
    assert.equal(await page.locator('#landing-examples button:visible').count(), 3);
    let requests = 0;
    page.on('request', request => {
      if (new URL(request.url()).pathname === '/api/chat') requests++;
    });

    const githubHref = await page.locator('#landing-github').getAttribute('href');
    assert.equal(githubHref, 'https://github.com/furina1365/chat');
    assert.equal(await page.locator('#landing-cta').textContent(), '创建账号');
    assert.equal(await page.locator('.landing-topbar .brand-version:visible').textContent(), tag);
    assert.equal(await page.locator('.landing-nav a[href*="LICENSE"]').count(), 1, 'expected MIT License link');
    assert.equal(await page.locator('.landing-nav a[href*="releases"]').count(), 1, 'expected Releases link');

    // The composer, sample actions and feature headings stay above the fold.
    assert.match(await page.locator('#landing-title').innerText(), /自托管.*AI.*资料库/);
    assert.equal(await page.locator('#project h2').count(), 3);
    for (const selector of ['#landing-prompt', '#landing-examples', '#project h2']) {
      for (const box of await page.locator(selector).evaluateAll(nodes => nodes.map(node => node.getBoundingClientRect()))) {
        assert.ok(box.y >= 0 && box.bottom <= 800, selector + ' should fit the first screen');
      }
    }
    await page.locator('#show-project').click();
    assert.ok(await page.locator('#project').evaluate(node => node === document.activeElement));
    const details = page.locator('#technology details');
    assert.equal(await details.count(), 3);
    for (const item of await details.all()) {
      await item.locator('summary').click();
      assert.ok(await item.locator('p').isVisible());
    }
    assert.match(await page.locator('#technology').innerText(), /C\+\+17/);
    assert.match(await page.locator('#technology').innerText(), /io_uring/);
    assert.equal(await page.locator('a[href$="docs/deployment.md"]').count(), 1);
    await page.locator('#back-to-start').click();
    assert.equal(await page.evaluate(() => document.activeElement.id), 'landing-prompt');

    const draft = '给我一个两天的行程，\n想去看海。';
    await prompt.fill('给我一个两天的行程，');
    await prompt.press('Shift+Enter');
    await page.keyboard.insertText('想去看海。');
    assert.equal(await prompt.inputValue(), draft);
    await prompt.press('Enter');
    await page.locator('#auth-identifier:visible').waitFor();
    await page.locator('#auth-close').click();
    assert.equal(await prompt.inputValue(), draft);

    // 2. Browse examples and change reply versions without losing a draft.
    const demo = page.locator('.demo-window');
    assert.ok(await demo.isHidden());
    const example = (scene) => page.locator(`#landing-examples [data-demo-scene="${scene}"]`);
    await example('reasoning').click();
    assert.ok(await page.locator('#demo-use').isHidden(), 'a sample may not replace a guest draft');
    await demo.locator('pre code').waitFor();
    await demo.locator('.katex-display .katex').waitFor();
    for (const asset of ['/vendor/markdown.js', '/vendor/katex.css']) {
      assert.equal(assets.filter(path => path === asset).length, 1);
    }
    const demoThinking = demo.locator('details.thinking');
    assert.equal(await demoThinking.evaluate((el) => el.open), false);
    await demoThinking.locator('summary').click();
    assert.equal(await demoThinking.evaluate((el) => el.open), true);
    await demoThinking.locator('summary').click();
    assert.equal(await demoThinking.evaluate((el) => el.open), false);

    await page.locator('#demo-back').click();
    assert.ok(await example('reasoning').evaluate(el => el === document.activeElement));
    await example('travel').click();
    await demo.locator('.demo-assistant').getByText(/京都/).first().waitFor();
    await page.keyboard.press('Escape');
    await example('versions').click();
    assert.equal((await demo.locator('.demo-version-count').textContent()).trim(), '2/2');
    await demo.locator('.demo-version-previous').click();
    assert.equal((await demo.locator('.demo-version-count').textContent()).trim(), '1/2');

    await page.locator('#demo-back').click();
    assert.equal(await prompt.inputValue(), draft);

    const beforeTheme = await page.evaluate(() => document.documentElement.dataset.theme);
    await page.locator('#auth-theme-toggle').click();
    const afterTheme = await page.evaluate(() => document.documentElement.dataset.theme);
    assert.notEqual(afterTheme, beforeTheme);
    assert.equal(await page.locator('#auth-theme-toggle').getAttribute('aria-pressed'), 'true');
    assert.equal(await page.evaluate(() => localStorage.getItem('chat:theme')), 'dark');
    assert.equal(await page.locator('#landing-prompt').inputValue(), draft);
    assert.ok(await page.locator('#landing-start .coast').isVisible());
    const savedTheme = await page.context().newPage();
    await openLanding(savedTheme, '/assets/coast-night.webp');
    await savedTheme.locator('#auth-theme-toggle:visible').waitFor();
    assert.equal(await savedTheme.locator('html').getAttribute('data-theme'), 'dark');
    assert.equal(await savedTheme.locator('#landing-prompt').inputValue(), '');
    await savedTheme.close();
    await page.locator('#auth-theme-toggle').click();

    // 3. Primary CTA opens modal in register mode and focuses username; closing restores landing view
    await page.locator('#landing-cta').click();
    await page.locator('#auth-username:visible').waitFor();
    assert.equal(await page.locator('#auth-dialog').evaluate((el) => el.open), true);
    assert.equal(await page.evaluate(() => document.activeElement?.id), 'auth-username');
    await page.locator('#auth-close').click();
    assert.equal(await page.locator('#auth-dialog').evaluate((el) => el.open), false);

    // 4. Registration closed shows a single login button and opens modal in login mode focused on identifier
    const closedPage = await browser.newPage({ viewport: { width: 1280, height: 800 } });
    await closedPage.route('**/api/auth/config', (route) => route.fulfill({
      status: 200,
      json: { registration_enabled: false, turnstile: { enabled: false, site_key: '' } },
    }));
    await closedPage.goto(url);
    await closedPage.locator('#landing-title:visible').waitFor();
    await closedPage.locator('#landing-cta-note:visible').waitFor();
    assert.ok(await closedPage.locator('#landing-cta').isHidden());
    await closedPage.locator('#landing-login').click();
    await closedPage.locator('#auth-identifier:visible').waitFor();
    assert.equal(await closedPage.evaluate(() => document.activeElement?.id), 'auth-identifier');
    await closedPage.close();

    // 5. Mobile viewports keep the tag and login visible without horizontal overflow.
    for (const width of [390, 360, 320]) {
      const mobilePage = await browser.newPage({ viewport: { width, height: 844 }, isMobile: true, hasTouch: true });
      await openLanding(mobilePage, '/assets/coast-day-sm.webp');
      await mobilePage.locator('#landing-title:visible').waitFor();
      await mobilePage.locator('#landing-login:visible').waitFor();
      assert.equal(await mobilePage.locator('.landing-topbar .brand-version:visible').textContent(), tag);
      const mobileOverflow = await mobilePage.evaluate(() => ({
        scrollWidth: document.documentElement.scrollWidth,
        innerWidth: window.innerWidth,
      }));
      assert.equal(await mobilePage.locator('#landing-examples button:visible').count(), 3);
      const send = await mobilePage.locator('#landing-send').boundingBox();
      assert.equal(send.width, send.height, 'the send button should stay round');
      assert.ok(
        mobileOverflow.scrollWidth <= mobileOverflow.innerWidth,
        `expected mobile ${width}px landing page without horizontal overflow: ${JSON.stringify(mobileOverflow)}`,
      );
      const tagFits = await mobilePage.locator('.landing-topbar .brand-version').evaluate(el => el.scrollWidth <= el.clientWidth);
      assert.ok(tagFits, 'small screens should show the full build tag');
      const night = mobilePage.waitForResponse(response =>
        new URL(response.url()).pathname === '/assets/coast-night-sm.webp', { timeout: 5000 });
      await mobilePage.locator('#auth-theme-toggle').tap();
      assert.ok((await night).ok());
      assert.equal(await mobilePage.locator('html').getAttribute('data-theme'), 'dark');
      assert.ok(await mobilePage.locator('#project').isVisible());
      await mobilePage.locator('#landing-examples [data-demo-scene="travel"]').tap();
      await mobilePage.locator('#demo-use').tap();
      const mobilePrompt = mobilePage.locator('#landing-prompt');
      assert.match(await mobilePrompt.inputValue(), /京都/);
      await mobilePrompt.press('Enter');
      assert.ok(await mobilePage.locator('#auth-dialog').isHidden(), 'touch enter inserts a newline');
      await mobilePage.locator('#landing-send').tap();
      await mobilePage.locator('#auth-identifier:visible').waitFor();
      await mobilePage.close();
    }

    // 6. Header login button opens modal and completes existing login flow
    await page.locator('#landing-login').click();
    await page.locator('#auth-identifier:visible').waitFor();
    await page.locator('#auth-identifier').fill(username);
    await page.locator('#auth-password').fill(password);
    await page.locator('#auth-submit').click();
    await page.locator('#prompt:enabled').waitFor();
    assert.equal(await page.locator('#auth-screen').isVisible(), false);
    assert.equal(await page.locator('#prompt').inputValue(), draft);
    assert.equal(await prompt.inputValue(), '');
    assert.ok(await page.locator('#chat-examples').isHidden());
    assert.equal(requests, 0, 'signing in must not send the draft');
    assert.equal(await page.locator('.sidebar-header .brand-version:visible').textContent(), tag);
  } finally {
    await browser.close();
  }
}

main().catch((error) => { console.error(error); process.exitCode = 1; });
