import type { Conversation, PendingContinue, PendingRegenerate, PendingReply, PendingSend } from '../types';

export function isGenerating(conversation: Conversation | undefined) {
  return Boolean(conversation?.active_message_id) || conversation?.messages.at(-1)?.state === 'generating';
}

export function latestQuestionId(conversation: Conversation): string | undefined {
  const last = conversation.messages.at(-1);
  const question = last?.role === 'assistant' ? conversation.messages.at(-2) : last;
  return question?.role === 'user' ? question.id : undefined;
}

interface ConversationActivity {
  flight?: PendingReply;
  send?: PendingSend;
  action?: PendingRegenerate | PendingContinue;
  selecting?: boolean;
  failure?: string;
  notice?: string;
  loadError?: string;
}

export class ChatState {
  conversations: Conversation[] = [];
  activeId: string | null = null;
  historyError = '';

  conversationLoad: { id: string } | null = null;
  formError = '';
  private readonly activities = new Map<string | null, ConversationActivity>();

  activity(id: string | null): ConversationActivity {
    let item = this.activities.get(id);
    if (!item) {
      item = {};
      this.activities.set(id, item);
    }
    return item;
  }

  isCurrent(id: string, flight: PendingReply) {
    return this.activities.get(id)?.flight === flight;
  }

  current() {
    return this.conversations.find(item => item.id === this.activeId);
  }

  matchingAction(conversation: Conversation) {
    const request = this.activity(conversation.id).action;
    if (!request) return;
    if ('questionId' in request) return request.questionId === latestQuestionId(conversation) ? request : undefined;
    const last = conversation.messages.at(-1);
    return request.answerId === last?.id && request.revision === last.continue_from ? request : undefined;
  }

  busy(conversation: Conversation) {
    const { flight, selecting } = this.activity(conversation.id);
    return !conversation.loaded || this.conversationLoad?.id === conversation.id
      || Boolean(flight || selecting) || isGenerating(conversation);
  }

  forget(id: string) {
    this.activities.get(id)?.flight?.controller.abort();
    this.activities.delete(id);
    this.conversations = this.conversations.filter(conversation => conversation.id !== id);
  }

  reset() {
    for (const { flight } of this.activities.values()) flight?.controller.abort();
    this.activities.clear();
    this.conversationLoad = null;
    this.conversations = [];
    this.activeId = null;
    this.formError = '';
    this.historyError = '';
  }
}
