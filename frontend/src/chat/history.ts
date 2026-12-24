import type { Client } from '../client';
import { $ } from '../dom';
import { ApiError, errorCode, errorMessage } from '../errors';
import type { Conversation, ConversationView, Message } from '../types';
import type { Drafts } from './drafts';
import { createHistoryPages } from './history-pages';
import { readHistory, type HistorySnapshot } from './history-sync';
import { latestAssistantModel } from './models';
import type { ChatState } from './state';
import { isGenerating } from './activity';

export function bindHistory(client: Client, state: ChatState, drafts: Drafts, view: {
  render(): void;
  renderList(): void;
  renderReplyProgress(): void;
  resizePrompt(): void;
  refreshTokenUsage(): void;
}) {
  const { api } = client;
  const { render, renderList, renderReplyProgress, resizePrompt, refreshTokenUsage } = view;
  const prompt = $('#prompt');
  const messagesElement = $('#messages');
  const scrollArea = $('#conversation-scroll');
  const pages = createHistoryPages(client, state, view);
  const polling = new Map<string, number>();

  const snapshots = new WeakMap<Conversation, HistorySnapshot>();
  const latestRefresh = new WeakMap<Conversation, object>();

  async function refreshRecentOrder() {
    try {
      const { items } = await api('/api/conversations?limit=100');
      const updatedTimes = new Map(items.map((item) => [item.id, item.updated_at]));
      let changed = false;
      for (const conversation of state.conversations) {
        const updated = updatedTimes.get(conversation.id);
        if (updated !== undefined && updated > conversation.updated_at) {
          conversation.updated_at = updated;
          pages.markRecent(conversation);
          changed = true;
        }
      }
      if (changed) renderList();
    } catch { /* The next history read can restore the order. */ }
  }

  async function loadReasoning(conversationId: string, messageId: string) {
    const data = await api(`/api/conversation/reasoning?conversation_id=${conversationId}&message_id=${messageId}`);
    if (data.message_id !== messageId || typeof data.reasoning !== 'string' || !data.reasoning) {
      throw new Error('思考内容格式异常。');
    }
    return data.reasoning;
  }

  async function refreshConversation(conversation: Conversation) {
    const refresh = {};
    latestRefresh.set(conversation, refresh);
    const current = () => latestRefresh.get(conversation) === refresh && state.conversations.includes(conversation);
    try {
      const data = await readHistory(api, conversation.id, snapshots.get(conversation), current);
      if (data && current()) {
        applyConversation(conversation, data);
        return true;
      }
    } catch (error) {
      if (current()) throw error;
    }
  }

  function updateConversationMessages(conversation: Conversation, messages: Message[], retained: number) {
    const previous = new Map(conversation.messages.slice(retained).map((message) => [message.id, message]));
    conversation.messages = messages.map((message, index) => {
      if (index < retained) return message;
      const existing = message.id && previous.get(message.id);
      // 正常完成的 SSE 已收到这条定稿回复。轮询中的片段和可续写的旧前缀不能复用。
      if (message.reasoning_bytes && existing && existing.state === 'completed' && existing.finish_reason !== 'length'
          && existing.reasoning && new TextEncoder().encode(existing.reasoning).length === message.reasoning_bytes) {
        message.reasoning = existing.reasoning;
        delete message.reasoning_bytes;
      }
      const keys = Object.keys(message) as (keyof Message)[];
      if (!existing || Object.keys(existing).length !== keys.length) return message;
      // 刷新历史时保留内容相同的节点，避免清除用户选中的文字。
      const unchanged = keys.every((key) =>
        key === 'versions' ? JSON.stringify(message.versions) === JSON.stringify(existing.versions)
          : message[key] === existing[key]);
      return unchanged ? existing : message;
    });
  }

  function applyConversation(conversation: Conversation, data: ConversationView, forceModel = false) {
    const activity = state.activity(conversation.id);
    if (!conversation.loaded) {
      const draft = drafts.restore(conversation.id);
      if (draft && state.activeId === conversation.id) {
        prompt.value = draft;
        resizePrompt();
      }
    }
    const updated = conversation.updated_at !== data.conversation.updated_at;
    Object.assign(conversation, data.conversation, { loaded: true });
    if (updated) {
      pages.markRecent(conversation);
      renderList();
    }
    updateConversationMessages(conversation, data.messages, data.retained ?? 0);
    if (data.sync_token) snapshots.set(conversation, { token: data.sync_token, messages: conversation.messages.slice() });
    else snapshots.delete(conversation);
    if (forceModel || !conversation.modelManual) {
      conversation.modelManual = false;
      const latest = latestAssistantModel(data.messages);
      conversation.provider = latest?.provider;
      conversation.model = latest?.model;
      conversation.reasoningEffort = latest?.reasoningEffort;
    }
    activity.loaded(conversation, forceModel);
    scheduleConversationPoll(conversation);
  }

  function recordConversationError(conversationId: string, error: unknown) {
    state.activity(conversationId).loadFailed(error instanceof TypeError ? '无法连接服务，请稍后重试。' : errorMessage(error));
  }

  function isRetryableConversationError(error: unknown) {
    return error instanceof TypeError || (error instanceof ApiError
      && (!error.status || error.status >= 500 || error.status === 429));
  }

  function scheduleConversationPoll(conversation: Conversation, delay = 1000) {
    const { id } = conversation;
    if (polling.has(id) || state.activity(id).flight || !isGenerating(conversation)) return;
    polling.set(id, window.setTimeout(async () => {
      polling.delete(id);
      if (!client.session || !state.conversations.includes(conversation) || state.activity(id).flight || !isGenerating(conversation)) return;
      if (state.conversationLoad?.id === id) return;
      try {
        await refreshConversation(conversation);
        if (!isGenerating(conversation)) void refreshTokenUsage();
      } catch (error) {
        if (!client.session || !state.conversations.includes(conversation) || errorCode(error) === 'session_changed') return;
        recordConversationError(id, error);
        if (isRetryableConversationError(error)) scheduleConversationPoll(conversation, 2000);
      }
      if (state.activeId === id && state.conversations.includes(conversation)) renderReplyProgress();
    }, delay));
  }

  async function selectReply(conversation: Conversation, messageId: string, previousMessageId?: string) {
    if (state.busy(conversation)) return;
    const article = [...messagesElement.querySelectorAll<HTMLElement>('[data-message-id]')]
      .find(element => element.dataset.messageId === previousMessageId);
    const top = article?.getBoundingClientRect().top;
    const activity = state.activity(conversation.id);
    latestRefresh.delete(conversation);
    activity.setSelecting(true);
    state.formError = '';
    renderReplyProgress();
    try {
      const data = await api('/api/conversation/select', { conversation_id: conversation.id, message_id: messageId });
      if (!state.conversations.includes(conversation)) return;
      applyConversation(conversation, data, true);
    } catch (error) {
      if (client.session && state.conversations.includes(conversation) && errorCode(error) !== 'session_changed') {
        state.formError = error instanceof TypeError ? '无法切换回复版本，请重试。' : errorMessage(error);
        if (errorCode(error) === 'conflict') {
          try { await refreshConversation(conversation); } catch { /* 保留当前显示，等待下次刷新。 */ }
        }
      }
    } finally {
      activity.setSelecting(false);
      if (client.session && state.conversations.includes(conversation) && state.activeId === conversation.id) {
        render();
        const selected = [...messagesElement.querySelectorAll<HTMLElement>('[data-message-id]')]
          .find(element => element.dataset.messageId === messageId);
        if (selected && top !== undefined) scrollArea.scrollTop += selected.getBoundingClientRect().top - top;
        selected?.querySelector<HTMLElement>('.reply-version-count')?.focus({ preventScroll: true });
      }
    }
  }

  async function loadDetail(load: { id: string }) {
    const conversation = state.current();
    try {
      if (conversation) await refreshConversation(conversation);
      else {
        const data = await api(`/api/conversation?id=${load.id}`);
        if (state.conversationLoad !== load) return;
        const existing = state.current();
        const target: Conversation = existing ?? { ...data.conversation, messages: [], loaded: false };
        if (!existing) state.conversations.push(target);
        applyConversation(target, data);
      }
    } catch (error) {
      if (state.conversationLoad !== load) return;
      if (error instanceof ApiError && error.status === 404) return 'missing';
      if (client.session && errorCode(error) !== 'session_changed') {
        recordConversationError(load.id, error);
        if (conversation && isRetryableConversationError(error)) scheduleConversationPoll(conversation, 2000);
      }
    }
  }

  function forget(id: string) {
    clearTimeout(polling.get(id));
    polling.delete(id);
  }

  function clear() {
    for (const timer of polling.values()) clearTimeout(timer);
    polling.clear();
    pages.clear();
  }

  return {
    pages, loadDetail, loadReasoning, selectReply, clear, forget, refreshRecentOrder,
    refresh: refreshConversation, recordError: recordConversationError, poll: scheduleConversationPoll,
  };
}

export type History = ReturnType<typeof bindHistory>;
