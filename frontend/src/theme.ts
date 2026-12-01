const THEME_KEY = 'chat:theme';

type Theme = 'light' | 'dark';

function readStoredTheme(): Theme {
  try {
    return localStorage.getItem(THEME_KEY) === 'dark' ? 'dark' : 'light';
  } catch {
    return 'light';
  }
}

function applyTheme(theme: Theme, instant = false) {
  if (instant) document.documentElement.classList.add('theme-switching');
  document.documentElement.dataset.theme = theme;
  const meta = document.querySelector<HTMLMetaElement>('meta[name="theme-color"]');
  if (meta) meta.content = theme === 'dark' ? '#0f1012' : '#ffffff';
  if (instant) {
    void document.documentElement.offsetHeight;
    document.documentElement.classList.remove('theme-switching');
  }
}

function syncToggleLabel(button: HTMLElement, theme: Theme) {
  const label = theme === 'dark' ? '切换浅色模式' : '切换深色模式';
  button.title = label;
  button.setAttribute('aria-label', label);
  button.setAttribute('aria-pressed', String(theme === 'dark'));
}

export function initTheme(): Theme {
  const theme = readStoredTheme();
  applyTheme(theme);
  return theme;
}

export function bindThemeToggle(button: HTMLElement) {
  let theme = initTheme();
  syncToggleLabel(button, theme);
  button.addEventListener('click', () => {
    theme = theme === 'dark' ? 'light' : 'dark';
    applyTheme(theme, true);
    syncToggleLabel(button, theme);
    try {
      localStorage.setItem(THEME_KEY, theme);
    } catch { /* 存储不可用时仅在当前会话生效。 */ }
  });
}
