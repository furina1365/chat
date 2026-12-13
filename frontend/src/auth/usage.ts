import type { Client } from '../client';
import { $ } from '../dom';
import { quotaRecovery } from '../errors';
import type { GetResponses, TokenUsage } from '../types';

export function bindTokenUsage(client: Client) {
  const { api } = client;
  let tokenUsageRequest = 0;

  const numberFormat = new Intl.NumberFormat('zh-CN');

  function renderTokenUsage(snapshot: GetResponses['/api/token-usage'] | undefined, placeholder: string) {
    for (const scope of ['personal', 'site'] as const) {
      const usage: TokenUsage | undefined = snapshot?.[scope];
      $(`#${scope}-token-usage`).textContent = usage
        ? `${numberFormat.format(usage.confirmed_tokens)} / ${numberFormat.format(usage.limit)}` : placeholder;
      const bar = document.querySelector<HTMLElement>(`#${scope}-token-bar`);
      if (bar) {
        const ratio = usage && usage.limit > 0 ? Math.min(1, Math.max(0, usage.confirmed_tokens / usage.limit)) : 0;
        bar.style.width = `${Math.round(ratio * 100)}%`;
        bar.classList.toggle('is-warn', ratio >= 0.8 && ratio < 1);
        bar.classList.toggle('is-full', ratio >= 1);
      }
      const details = $(`#${scope}-token-usage-details`);
      const messages = [];
      if (usage?.missing_usage) messages.push('部分调用用量缺报');
      if (usage?.recover_at) messages.push(quotaRecovery(usage.recover_at));
      details.textContent = messages.join('。');
      details.hidden = messages.length === 0;
    }
  }

  async function refreshTokenUsage() {
    if (!client.session) return;
    const epoch = client.epoch;
    const request = ++tokenUsageRequest;
    try {
      const snapshot = await api('/api/token-usage');
      if (epoch === client.epoch && request === tokenUsageRequest) renderTokenUsage(snapshot, '');
    } catch {
      if (epoch === client.epoch && request === tokenUsageRequest) renderTokenUsage(undefined, '暂不可用');
    }
  }
  window.addEventListener('focus', () => void refreshTokenUsage());

  return {
    refresh: refreshTokenUsage,
    clear: () => renderTokenUsage(undefined, '正在读取…'),
  };
}
