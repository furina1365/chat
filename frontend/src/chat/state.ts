import type { Conversation, PendingReply } from '../types';
import { ConversationActivity, isGenerating } from './activity';

export class ChatState {
  conversations: Conversation[] = [];
  activeId: string | null = null;

  conversationLoad: { id: string } | null = null;
  formError = '';
  private readonly activities = new Map<string | null, ConversationActivity>();

  activity(id: string | null): Readonly<ConversationActivity> {
    let item = this.activities.get(id);
    if (!item) {
      item = new ConversationActivity();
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
  }
}
