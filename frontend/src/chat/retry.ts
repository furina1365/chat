import type { Conversation, PendingSend } from '../types';
import { isGenerating } from './activity';
import type { ReplyRequest } from './request';
import type { ChatState } from './state';

type RetryAction =
  | { kind: 'refresh'; id: string }
  | { kind: 'submit' }
  | { kind: 'request'; conversation: Conversation; request: ReplyRequest }
  | { kind: 'regenerate'; conversation: Conversation };

interface RetryOptions {
  send?: PendingSend;
  hasModel: boolean;
  creating: boolean;
  retryCreate: boolean;
}

export function retryAction(state: ChatState, options: RetryOptions): RetryAction | undefined {
  const id = state.activeId;
  const activity = state.activity(id);
  if (state.conversationLoad || options.creating || activity.flight || activity.selecting) return;
  if (id === null) return options.retryCreate ? { kind: 'submit' } : undefined;

  const conversation = state.current();
  const refresh = activity.loadError ? { kind: 'refresh' as const, id } : undefined;
  if (!conversation?.loaded || isGenerating(conversation)) return refresh;

  // 未确认的请求复用原 ID，明确被拒绝的草稿交回表单重新校验。
  const request = options.send ?? activity.matchingAction(conversation);
  if (request) {
    if ('content' in request && request.rejected) return options.hasModel ? { kind: 'submit' } : refresh;
    return { kind: 'request', conversation, request };
  }
  if (refresh) return refresh;
  const last = conversation.messages.at(-1);
  if (last && (last.role === 'user' || activity.failure !== undefined)) return { kind: 'regenerate', conversation };
}
