import { icon } from '../dom';
import type { ItemKind, LibraryItem, ShareAccess } from './types';

export const dateFormat = new Intl.DateTimeFormat('zh-CN', { dateStyle: 'medium', timeStyle: 'short' });
const sizeFormat = new Intl.NumberFormat('zh-CN', { maximumFractionDigits: 1 });

export function formatSize(bytes: number) {
  if (bytes < 1024) return `${bytes} B`;
  if (bytes < 1024 ** 2) return `${sizeFormat.format(bytes / 1024)} KiB`;
  if (bytes < 1024 ** 3) return `${sizeFormat.format(bytes / 1024 ** 2)} MiB`;
  return `${sizeFormat.format(bytes / 1024 ** 3)} GiB`;
}

export function itemDetails(item: Pick<LibraryItem, 'kind' | 'size'>) {
  return `${item.kind === 'file' ? '文件' : '文本'} · ${formatSize(item.size)}`;
}

export function serverClock(serverNow?: number) {
  const start = performance.now();
  const anchor = typeof serverNow === 'number' && Number.isFinite(serverNow) ? serverNow : Date.now();
  return () => anchor + (performance.now() - start);
}

export function formatCountdown(ms: number) {
  const seconds = Math.max(0, Math.ceil(ms / 1000));
  const days = Math.floor(seconds / 86400);
  const hours = Math.floor(seconds / 3600) % 24;
  const pad = (unit: number) => String(unit).padStart(2, '0');
  const time = `${pad(Math.floor(seconds / 60) % 60)}:${pad(seconds % 60)}`;
  return `${days ? `${days} 天 ` : ''}${days || hours ? `${pad(hours)}:` : ''}${time}`;
}

export function formatRemaining(ms: number) {
  return ms <= 0 ? '已到期' : `剩余 ${formatCountdown(ms)}`;
}

export function retentionDescription(seconds: number) {
  if (!seconds) return '新条目长期保留';
  const units = [[86400, '天'], [3600, '小时'], [60, '分钟'], [1, '秒']] as const;
  const parts = units.map(([divisor, label]) => {
    const count = Math.floor(seconds / divisor);
    seconds %= divisor;
    return count ? `${count} ${label}` : '';
  }).filter(Boolean);
  return `新条目在 ${parts.join(' ')}后自动清理`;
}

export function accessLabel(access: ShareAccess) {
  return access === 'public' ? '知道链接的人' : '仅自己';
}

export function countdown(update: () => boolean) {
  let timer: number | undefined;
  const tick = () => { if (update()) timer = window.setTimeout(tick, 1000); };
  tick();
  return () => window.clearTimeout(timer);
}

export function remainingTime(expiresAt: number, serverNow?: number) {
  const now = serverClock(serverNow);
  const remaining = () => expiresAt - now();
  // Older previews lack a server clock. A skewed local clock should not lock a fresh link.
  if (serverNow === undefined && remaining() <= 0) return undefined;
  return remaining;
}

export function libraryButton(label: string, className: string, run: () => void) {
  const button = document.createElement('button');
  button.type = 'button';
  button.className = className;
  button.textContent = label;
  button.addEventListener('click', run);
  return button;
}

export function itemIcon(kind: ItemKind) {
  const tile = document.createElement('span');
  tile.className = 'library-file-icon';
  tile.dataset.kind = kind;
  tile.append(icon(kind));
  return tile;
}
