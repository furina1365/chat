interface WidgetOptions {
  sitekey: string;
  action: string;
  size: 'flexible' | 'compact';
  appearance?: 'always' | 'interaction-only';
  'before-interactive-callback'?: () => void;
  retry: 'never';
  'refresh-expired': 'manual';
  'refresh-timeout': 'manual';
  'response-field': false;
  callback: (token: string) => void;
  'error-callback': () => boolean;
  'expired-callback': () => void;
  'timeout-callback': () => void;
}

export interface TurnstileApi {
  render: (container: HTMLElement, options: WidgetOptions) => string;
  reset: (widgetId: string) => void;
  remove: (widgetId: string) => void;
}

declare global {
  interface Window { turnstile?: TurnstileApi }
}

let loading: Promise<TurnstileApi> | undefined;

export function loadTurnstile(): Promise<TurnstileApi> {
  loading ??= new Promise<TurnstileApi>((resolve, reject) => {
    const script = document.createElement('script');
    const failed = () => {
      clearTimeout(timeout);
      script.remove();
      reject(new Error('无法加载人机验证，请重试。'));
    };
    const timeout = window.setTimeout(failed, 10000);
    const ready = () => {
      const api = window.turnstile;
      if (!api || typeof api.render !== 'function') { failed(); return; }
      clearTimeout(timeout);
      resolve(api);
    };
    if (window.turnstile && typeof window.turnstile.render === 'function') { ready(); return; }
    script.src = 'https://challenges.cloudflare.com/turnstile/v0/api.js?render=explicit';
    script.async = true;
    script.onload = ready;
    script.onerror = failed;
    document.head.append(script);
  }).catch((error) => {
    loading = undefined;
    throw error;
  });
  return loading;
}
