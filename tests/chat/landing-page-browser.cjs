const assert = require('node:assert/strict');
const { chromium } = require('playwright-core');

const [url, executablePath] = process.argv.slice(2);
const username = process.env.CHAT_LANDING_USER;
const password = process.env.CHAT_LANDING_PASSWORD;
const tag = process.env.CHAT_LANDING_TAG;

async function main() {
  const browser = await chromium.launch({ executablePath });
  try {
    const page = await browser.newPage({ viewport: { width: 1280, height: 800 } });
    await page.goto(url);

    // 1. Visitor sees pure product showcase landing page without pre-opened login card
    await page.locator('#landing-title:visible').waitFor();
    await page.locator('#landing-login:visible').waitFor();
    assert.equal(await page.locator('#auth-dialog').evaluate((el) => el.open), false);
    assert.ok((await page.locator('.landing-features li').count()) >= 3, 'expected at least 3 feature points');

    const githubHref = await page.locator('#landing-github').getAttribute('href');
    assert.equal(githubHref, 'https://github.com/furina1365/chat');
    assert.equal(await page.locator('#landing-cta').textContent(), '创建账号');
    assert.equal(await page.locator('.landing-topbar .brand-version:visible').textContent(), tag);
    assert.equal(await page.locator('.landing-nav a[href*="LICENSE"]').count(), 1, 'expected MIT License link');
    assert.equal(await page.locator('.landing-nav a[href*="releases"]').count(), 1, 'expected Releases link');

    const fitsViewport = await page.evaluate(() => ({
      scrollHeight: document.documentElement.scrollHeight,
      innerHeight: window.innerHeight,
    }));
    assert.ok(
      fitsViewport.scrollHeight <= fitsViewport.innerHeight,
      `expected landing page to fit 1280x800 without scrolling: ${JSON.stringify(fitsViewport)}`,
    );

    const dotColors = await page.locator('.demo-dots span').evaluateAll(
      (dots) => dots.map((dot) => getComputedStyle(dot).backgroundColor),
    );
    assert.equal(new Set(dotColors).size, 3, `expected 3 distinct traffic-light dot colors, got ${dotColors}`);

    // 2. Interactive demo works without logging in: thinking toggle + scene tab + version switch + theme toggle
    const demo = page.locator('.demo-window');
    await demo.waitFor({ state: 'visible' });
    const demoThinking = demo.locator('details.thinking');
    assert.equal(await demoThinking.evaluate((el) => el.open), false);
    await demoThinking.locator('summary').click();
    assert.equal(await demoThinking.evaluate((el) => el.open), true);
    await demoThinking.locator('summary').click();
    assert.equal(await demoThinking.evaluate((el) => el.open), false);

    await demo.getByRole('tab', { name: '续写与多版本' }).click();
    assert.equal((await demo.locator('.demo-version-count').textContent()).trim(), '2/2');
    await demo.locator('.demo-version-previous').click();
    assert.equal((await demo.locator('.demo-version-count').textContent()).trim(), '1/2');

    const beforeTheme = await page.evaluate(() => document.documentElement.dataset.theme);
    await page.locator('#auth-theme-toggle').click();
    const afterTheme = await page.evaluate(() => document.documentElement.dataset.theme);
    assert.notEqual(afterTheme, beforeTheme);
    await page.locator('#auth-theme-toggle').click();

    // 3. Primary CTA opens modal in register mode and focuses username; closing restores landing view
    await page.locator('#landing-cta').click();
    await page.locator('#auth-username:visible').waitFor();
    assert.equal(await page.locator('#auth-dialog').evaluate((el) => el.open), true);
    assert.equal(await page.evaluate(() => document.activeElement?.id), 'auth-username');
    await page.locator('#auth-close').click();
    assert.equal(await page.locator('#auth-dialog').evaluate((el) => el.open), false);

    // 4. Registration closed adapts CTA to login and opens modal in login mode focused on identifier
    const closedPage = await browser.newPage({ viewport: { width: 1280, height: 800 } });
    await closedPage.route('**/api/auth/config', (route) => route.fulfill({
      status: 200,
      json: { registration_enabled: false, turnstile: { enabled: false, site_key: '' } },
    }));
    await closedPage.goto(url);
    await closedPage.locator('#landing-title:visible').waitFor();
    await closedPage.waitForFunction(() => document.querySelector('#landing-cta')?.textContent === '登录使用');
    assert.equal(await closedPage.locator('#landing-cta-note').isVisible(), true);
    await closedPage.locator('#landing-cta').click();
    await closedPage.locator('#auth-identifier:visible').waitFor();
    assert.equal(await closedPage.evaluate(() => document.activeElement?.id), 'auth-identifier');
    await closedPage.close();

    // 5. Mobile viewports keep the tag and login visible without horizontal overflow.
    for (const width of [390, 360, 320]) {
      const mobilePage = await browser.newPage({ viewport: { width, height: 844 } });
      await mobilePage.goto(url);
      await mobilePage.locator('#landing-title:visible').waitFor();
      await mobilePage.locator('#landing-login:visible').waitFor();
      assert.equal(await mobilePage.locator('.landing-topbar .brand-version:visible').textContent(), tag);
      const mobileOverflow = await mobilePage.evaluate(() => ({
        scrollWidth: document.documentElement.scrollWidth,
        innerWidth: window.innerWidth,
      }));
      assert.ok(
        mobileOverflow.scrollWidth <= mobileOverflow.innerWidth,
        `expected mobile ${width}px landing page without horizontal overflow: ${JSON.stringify(mobileOverflow)}`,
      );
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
    assert.equal(await page.locator('.sidebar-header .brand-version:visible').textContent(), tag);
  } finally {
    await browser.close();
  }
}

main().catch((error) => { console.error(error); process.exitCode = 1; });
