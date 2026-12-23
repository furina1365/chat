import type { Client } from '../client';
import { ApiError } from '../errors';
import type { ConversationView, Message } from '../types';

export interface HistorySnapshot {
  token: string;
  messages: readonly Message[];
}

// SSE 会向展示列表追加临时消息，也会在续写和重新生成时替换末条。
// retained 始终相对于上次服务端快照，不能按当前展示列表截取。
function mergeHistory(snapshot: HistorySnapshot, data: ConversationView) {
  const count = data.retained ?? 0;
  if (count === 0) return data.messages;
  if (!Number.isInteger(count) || count < 0 || count > snapshot.messages.length) return;
  const prefix = snapshot.messages.slice(0, count);
  const last = prefix.at(-1)!;
  if (data.messages.length) {
    if (data.messages[0]!.parent_id !== last.id) return;
    if (last.continue_from) {
      const copy = { ...last };
      delete copy.continue_from;
      prefix[count - 1] = copy;
    }
  }
  if ((data.messages.at(-1) ?? last).id !== data.conversation.current_message_id) return;
  return prefix.concat(data.messages);
}

export async function readHistory(api: Client['api'], id: string, snapshot: HistorySnapshot | undefined,
  current: () => boolean) {
  const path = `/api/conversation?id=${id}` as const;
  if (!snapshot) return api(path);
  try {
    const data = await api(`${path}&sync=${snapshot.token}`);
    if (!current()) return;
    const messages = mergeHistory(snapshot, data);
    if (messages) return { ...data, messages };
  } catch (error) {
    // 滚动升级期间旧服务可能拒绝 sync。其他错误交给原有的重试和登录处理。
    if (!(error instanceof ApiError) || error.status !== 400 || error.code !== 'invalid_request') throw error;
  }
  if (current()) return api(path);
}
