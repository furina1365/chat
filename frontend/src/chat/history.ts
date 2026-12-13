import type { Client } from '../client';
import { $ } from '../dom';
import { ApiError, errorCode, errorMessage } from '../errors';
import type { Conversation, GetResponses, HistoryCursor, Message } from '../types';
import type { Drafts } from './drafts';
import { latestAssistantModel } from './models';
import { type ChatState, isGenerating } from './state';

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
  let nextHistory: HistoryCursor | null = null;
  const polling = new Map<string, number>();

  const latestRefresh = new WeakMap<Conversation, object>();

  async function loadHistory(more = false) {
    if (!client.session) return;
    try {
      let query: '' | `?${string}` = '';
      if (more && nextHistory) query = `?before_updated_at=${nextHistory.before_updated_at}&before_id=${nextHistory.before_id}`;
      const data = await api(`/api/conversations${query}`);
      const existing = new Set(state.conversations.map((item) => item.id));
      state.conversations.push(...data.items.filter((item) => !existing.has(item.id))
        .map((item) => ({ ...item, messages: [], loaded: false })));
      nextHistory = data.next;
      $('#more-history').hidden = !nextHistory;
      state.historyError = '';
      render();
    } catch (error) {
      if (!client.session || errorCode(error) === 'session_changed') return;
      state.historyError = error instanceof TypeError ? '无法连接服务，请稍后重试。' : errorMessage(error);
      render();
    }
  }

  async function refreshRecentOrder() {
    try {
      const { items } = await api('/api/conversations?limit=100');
      const updatedTimes = new Map(items.map((item) => [item.id, item.updated_at]));
      let changed = false;
      for (const conversation of state.conversations) {
        const updated = updatedTimes.get(conversation.id);
        if (updated !== undefined && updated > conversation.updated_at) {
          conversation.updated_at = updated;
          changed = true;
        }
      }
      if (changed) renderList();
    } catch { /* The next history read can restore the order. */ }
  }

  async function refreshConversation(conversation: Conversation) {
    const refresh = {};
    latestRefresh.set(conversation, refresh);
    try {
      const data = await api(`/api/conversation?id=${conversation.id}`);
      if (latestRefresh.get(conversation) === refresh && state.conversations.includes(conversation)) {
        applyConversation(conversation, data);
        return true;
      }
    } catch (error) {
      if (latestRefresh.get(conversation) === refresh && state.conversations.includes(conversation)) throw error;
    }
  }

  function updateConversationMessages(conversation: Conversation, messages: Message[]) {
    const previous = new Map(conversation.messages.map((message) => [message.id, message]));
    conversation.messages = messages.map((message) => {
      const existing = message.id && previous.get(message.id);
      const keys = Object.keys(message) as (keyof Message)[];
      if (!existing || Object.keys(existing).length !== keys.length) return message;
      // 刷新历史时保留内容相同的节点，避免清除用户选中的文字。
      const unchanged = keys.every((key) =>
        key === 'versions' ? JSON.stringify(message.versions) === JSON.stringify(existing.versions)
          : message[key] === existing[key]);
      return unchanged ? existing : message;
    });
  }

  function applyConversation(conversation: Conversation, data: GetResponses[`/api/conversation?${string}`], forceModel = false) {
    const activity = state.activity(conversation.id);
    activity.loadError = undefined;
    if (!conversation.loaded) {
      const draft = drafts.restore(conversation.id);
      if (draft && state.activeId === conversation.id) {
        prompt.value = draft;
        resizePrompt();
      }
    }
    const updated = conversation.updated_at !== data.conversation.updated_at;
    Object.assign(conversation, data.conversation, { loaded: true });
    if (updated) renderList();
    updateConversationMessages(conversation, data.messages);
    if (forceModel || !conversation.modelManual) {
      conversation.modelManual = false;
      const latest = latestAssistantModel(data.messages);
      conversation.provider = latest?.provider;
      conversation.model = latest?.model;
      conversation.reasoningEffort = latest?.reasoningEffort;
    }
    const { action } = activity;
    if (action && 'answerId' in action && !activity.flight && !isGenerating(conversation)
      && !state.matchingAction(conversation)) {
      activity.action = undefined;
    }
    activity.failure = undefined;
    scheduleConversationPoll(conversation);
  }

  function recordConversationError(conversationId: string, error: unknown) {
    state.activity(conversationId).loadError = error instanceof TypeError ? '无法连接服务，请稍后重试。' : errorMessage(error);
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

  $('#more-history').addEventListener('click', () => loadHistory(true));

  async function selectReply(conversation: Conversation, messageId: string, previousMessageId?: string) {
    if (state.busy(conversation)) return;
    const article = [...messagesElement.querySelectorAll<HTMLElement>('[data-message-id]')]
      .find(element => element.dataset.messageId === previousMessageId);
    const top = article?.getBoundingClientRect().top;
    const activity = state.activity(conversation.id);
    activity.selecting = true;
    state.formError = '';
    renderReplyProgress();
    try {
      const data = await api('/api/conversation/select', { conversation_id: conversation.id, message_id: messageId });
      if (!state.conversations.includes(conversation)) return;
      applyConversation(conversation, data, true);
      activity.notice = undefined;
    } catch (error) {
      if (client.session && state.conversations.includes(conversation) && errorCode(error) !== 'session_changed') {
        state.formError = error instanceof TypeError ? '无法切换回复版本，请重试。' : errorMessage(error);
        if (errorCode(error) === 'conflict') {
          try { await refreshConversation(conversation); } catch { /* 保留当前显示，等待下次刷新。 */ }
        }
      }
    } finally {
      activity.selecting = false;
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
    nextHistory = null;
    $('#more-history').hidden = true;
  }

  return {
    load: loadHistory, loadDetail, selectReply, clear, forget, refreshRecentOrder,
    refresh: refreshConversation, recordError: recordConversationError, poll: scheduleConversationPoll,
  };
}

export type History = ReturnType<typeof bindHistory>;
