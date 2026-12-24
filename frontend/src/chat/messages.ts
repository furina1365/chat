import { clipboardText } from '../browser';
import type { AttachmentDrafts } from './attachments';
import { renderContent } from '../content';
import { $, icon, syncChildren } from '../dom';
import type { Conversation, Message, PendingReply } from '../types';
import type { ChatState } from './state';

interface ReasoningView {
  details: HTMLDetailsElement;
  title: HTMLSpanElement;
  content: HTMLDivElement;
  text: string;
  needsRender: boolean;
  deferred?: { load(): Promise<string>; loading: boolean };
  messageId?: string;
}

interface StreamView {
  article: HTMLElement;
  content: HTMLDivElement;
  text: string;
  reasoning?: ReasoningView;
}

export type MessageView =
  | {
    role: 'user';
    article: HTMLElement;
    message: Message;
    content: HTMLDivElement;
    actions: HTMLDivElement;
    time: HTMLTimeElement;
    copy: HTMLButtonElement;
    createdAt?: number;
    bodyText?: string;
    attachmentsKey?: string;
    attachments?: HTMLUListElement;
  }
  | {
    role: 'assistant';
    article: HTMLElement;
    message: Message;
    content: HTMLDivElement;
    bodyText?: string;
    streaming?: boolean;
    note?: HTMLParagraphElement;
    reasoning?: ReasoningView;
    actions: HTMLDivElement;
    copy: HTMLButtonElement;
    regenerate: HTMLButtonElement;
    showRegenerateLabel?: boolean;
    continueButton?: HTMLButtonElement;
    versionsKey?: string;
    versionsElement?: HTMLElement | null;
  };

function createCopyButton(label: string, readText: () => string) {
  const copy = document.createElement('button');
  copy.type = 'button';
  copy.className = 'icon-button';
  copy.title = label;
  copy.setAttribute('aria-label', label);
  copy.append(icon('copy'));
  let restore: number | undefined;
  copy.addEventListener('click', async () => {
    try {
      await clipboardText(readText());
      copy.title = '已复制';
      copy.replaceChildren(icon('check'));
    } catch {
      copy.title = '复制失败，请选择文字复制';
      copy.replaceChildren(icon('copy'));
    }
    copy.setAttribute('aria-label', copy.title);
    window.clearTimeout(restore);
    restore = window.setTimeout(() => {
      copy.title = label;
      copy.setAttribute('aria-label', label);
      copy.replaceChildren(icon('copy'));
    }, 1600);
  });
  return copy;
}

export function scrollToEnd(target: HTMLElement) {
  target.scrollTo({ top: target.scrollHeight, behavior: 'instant' });
}

export function isNearEnd(target: HTMLElement, threshold = 120) {
  return target.scrollHeight - target.scrollTop - target.clientHeight < threshold;
}

export function createMessageRenderer(state: ChatState, attachmentDrafts: AttachmentDrafts, actions: {
  loadReasoning(conversationId: string, messageId: string): Promise<string>;
  selectReply(conversation: Conversation, messageId: string, previousMessageId?: string): void;
  regenerateReply(conversation: Conversation): void;
  continueReply(conversation: Conversation, message: Message): void;
}) {
  const { selectReply, regenerateReply, continueReply } = actions;
  const prompt = $('#prompt');
  let streamElement: HTMLElement | null = null;

  const messageViews = new WeakMap<Message, MessageView>();
  const conversationMessageViews = new WeakMap<Conversation, Map<string, MessageView>>();
  const streamViews = new WeakMap<PendingReply, StreamView>();

  const expandedReasoning = new WeakMap<Conversation, Map<string, boolean>>();

  function setReasoningExpanded(conversation: Conversation | undefined, messageId: string | undefined, open: boolean) {
    if (!conversation || !messageId) return;
    let expanded = expandedReasoning.get(conversation);
    if (!expanded) {
      expanded = new Map();
      expandedReasoning.set(conversation, expanded);
    }
    expanded.set(messageId, open);
  }

  function isReasoningExpanded(conversation: Conversation | undefined, messageId: string | undefined, fallback: boolean) {
    const saved = conversation && messageId ? expandedReasoning.get(conversation)?.get(messageId) : undefined;
    return saved ?? fallback;
  }

  function createReasoningView(
    conversation: Conversation | undefined, messageId: string | undefined, openByDefault: boolean,
  ): ReasoningView {
    const details = document.createElement('details');
    details.className = 'thinking';
    details.open = isReasoningExpanded(conversation, messageId, openByDefault);
    if (details.open) setReasoningExpanded(conversation, messageId, true);
    const summary = document.createElement('summary');
    const title = document.createElement('span');
    title.className = 'thinking-title';
    summary.append(title, icon('chevron-down'));
    const content = document.createElement('div');
    content.className = 'message-content thinking-content';
    details.append(summary, content);
    const view: ReasoningView = { details, title, content, text: '', needsRender: false, messageId };
    details.addEventListener('toggle', () => {
      if (!details.isConnected) return;
      setReasoningExpanded(conversation, view.messageId, details.open);
      if (!details.open) return;
      if (view.deferred && !view.text) view.needsRender = true;
      renderReasoning(view);
      if (details.dataset.state === 'thinking') scrollToEnd(content);
    });
    return view;
  }

  function renderReasoning(view: ReasoningView) {
    if (!view.needsRender) return;
    view.needsRender = false;
    const deferred = view.deferred;
    if (deferred && !view.text) {
      if (deferred.loading) return;
      deferred.loading = true;
      view.content.textContent = '正在加载思考过程…';
      void deferred.load().then(text => {
        if (view.deferred !== deferred) return;
        view.text = text;
        view.needsRender = true;
        if (view.details.open) renderReasoning(view);
      }).catch(() => {
        if (view.deferred === deferred) view.content.textContent = '加载失败，请重新展开重试。';
      }).finally(() => { deferred.loading = false; });
      return;
    }
    renderContent(view.content, view.text, view.details.dataset.state === 'thinking');
  }

  function syncReasoningView(
    view: ReasoningView, text: string, state: 'thinking' | 'interrupted' | 'done',
    conversation: Conversation | undefined, messageId?: string,
  ) {
    if (messageId && view.messageId !== messageId) {
      view.messageId = messageId;
      view.details.open = isReasoningExpanded(conversation, messageId, view.details.open);
      setReasoningExpanded(conversation, messageId, view.details.open);
    }
    const wasThinking = view.details.dataset.state === 'thinking';
    if (view.details.dataset.state !== state) view.details.dataset.state = state;
    const heading = state === 'thinking' ? '正在思考…' : state === 'interrupted' ? '思考已中断' : '思考过程';
    if (view.title.textContent !== heading) view.title.textContent = heading;
    if (view.text !== text || wasThinking !== (state === 'thinking')) {
      view.text = text;
      // 折叠期间可能收到多个增量，展开时只排版最新内容。
      view.needsRender = true;
    }
    if (view.details.open && view.needsRender) {
      const follow = state === 'thinking' && isNearEnd(view.content, 40);
      renderReasoning(view);
      if (follow) {
        if (view.content.isConnected) scrollToEnd(view.content);
        else requestAnimationFrame(() => {
          if (view.details.open && view.details.dataset.state === 'thinking') scrollToEnd(view.content);
        });
      }
    }
    return view.details;
  }

  function replyVersionPicker(conversation: Conversation, message: Message) {
    const versions = message.versions;
    if (!versions || versions.total < 2) return null;
    const picker = document.createElement('div');
    picker.className = 'reply-versions';
    picker.setAttribute('role', 'group');
    picker.setAttribute('aria-label', '回复版本');
    const count = document.createElement('span');
    count.className = 'reply-version-count'; count.tabIndex = -1;
    count.textContent = `${versions.index}/${versions.total}`;
    count.setAttribute('aria-label', `第 ${versions.index} 个回复，共 ${versions.total} 个`);
    for (const direction of ['previous', 'next'] as const) {
      const targetId = direction === 'previous' ? versions.previous_id : versions.next_id;
      const button = document.createElement('button');
      button.type = 'button'; button.className = `icon-button reply-version-${direction}`;
      button.title = direction === 'previous' ? '上一版回复' : '下一版回复';
      button.setAttribute('aria-label', button.title);
      button.disabled = !targetId || state.busy(conversation);
      button.append(icon('chevron-down'));
      button.addEventListener('click', () => { if (targetId) selectReply(conversation, targetId, message.id); });
      if (direction === 'previous') picker.append(button, count);
      else picker.append(button);
    }
    return picker;
  }

  function createMessageView(conversation: Conversation, message: Message): MessageView {
    const article = document.createElement('article');
    article.className = `message ${message.role}`;
    if (message.id) article.dataset.messageId = message.id;
    article.setAttribute('aria-label', message.role === 'user' ? '你' : 'AI 的回复');

    const content = document.createElement('div');
    const actions = document.createElement('div');
    if (message.role === 'user') {
      content.className = 'user-message-text';
      actions.className = 'message-actions user-message-actions';
      const time = document.createElement('time');
      time.hidden = true;
      const view: Extract<MessageView, { role: 'user' }> = {
        role: 'user', article, message, content, actions, time,
        copy: createCopyButton('复制提示词', () => view.message.content),
      };
      actions.append(time, view.copy);
      return view;
    }

    content.className = 'message-content';
    actions.className = 'message-actions';
    const regenerate = document.createElement('button');
    regenerate.className = 'regenerate-button';
    const view: Extract<MessageView, { role: 'assistant' }> = {
      role: 'assistant', article, message, content, actions,
      copy: createCopyButton('复制回复', () => view.message.content),
      regenerate,
    };
    regenerate.addEventListener('click', () => regenerateReply(conversation));
    return view;
  }

  function syncAssistantMessage(conversation: Conversation, view: Extract<MessageView, { role: 'assistant' }>, message: Message) {
    const hasBody = Boolean(message.content.trim());
    const showRefusal = !hasBody && message.state === 'completed' && message.finish_reason === 'refusal';
    const bodyText = showRefusal ? '模型拒绝回答此问题。' : hasBody ? message.content : '';
    const interrupted = message.state !== 'generating' && message.interrupted;

    view.copy.hidden = !hasBody;
    const showRegenerateLabel = !hasBody && !message.continue_from
      && (message.state === 'failed' || message.state === 'interrupted');
    if (view.showRegenerateLabel !== showRegenerateLabel) {
      view.showRegenerateLabel = showRegenerateLabel;
      const title = showRegenerateLabel ? '重新生成' : '重新生成这条回复';
      view.regenerate.title = title;
      view.regenerate.setAttribute('aria-label', title);
      view.regenerate.classList.toggle('regenerate-labeled', showRegenerateLabel);
      view.regenerate.replaceChildren(icon('retry'), ...(showRegenerateLabel ? ['重新生成'] : []));
    }

    if (message.continue_from) {
      if (!view.continueButton) {
        const continueButton = document.createElement('button');
        continueButton.type = 'button';
        continueButton.className = 'continue-button';
        continueButton.textContent = '继续生成';
        continueButton.addEventListener('click', () => continueReply(conversation, view.message));
        view.continueButton = continueButton;
      }
    } else {
      view.continueButton = undefined;
    }

    const versionsKey = JSON.stringify(message.versions ?? null);
    if (view.versionsKey !== versionsKey) {
      view.versionsKey = versionsKey;
      view.versionsElement = replyVersionPicker(conversation, message);
    }

    const actionChildren: HTMLElement[] = [view.copy];
    if (view.continueButton) actionChildren.push(view.continueButton);
    actionChildren.push(view.regenerate);
    if (view.versionsElement) actionChildren.push(view.versionsElement);
    syncChildren(view.actions, actionChildren);

    const parts: HTMLElement[] = [];
    if (message.reasoning?.trim() || message.reasoning_bytes) {
      const state = message.state === 'generating' && !hasBody ? 'thinking'
        : interrupted && !hasBody ? 'interrupted' : 'done';
      view.reasoning ??= createReasoningView(conversation, message.id, message.state === 'generating');
      const reasoning = view.reasoning;
      const id = message.id;
      // 同一条已定稿回复复用加载结果，包括在切换分支之后。
      if (message.reasoning_bytes && id) {
        if (!reasoning.deferred) {
          reasoning.deferred = { load: () => actions.loadReasoning(conversation.id, id), loading: false };
          reasoning.text = '';
          reasoning.content.replaceChildren();
          reasoning.needsRender = true;
        }
      } else {
        reasoning.deferred = undefined;
      }
      parts.push(syncReasoningView(reasoning, reasoning.deferred ? reasoning.text : message.reasoning ?? '',
        state, conversation, id));
    }
    if (hasBody || showRefusal) {
      const streaming = message.state === 'generating';
      if (view.bodyText !== bodyText || view.streaming !== streaming) {
        renderContent(view.content, bodyText, streaming);
        view.bodyText = bodyText;
        view.streaming = streaming;
      }
      parts.push(view.content);
    }
    const noteText = message.error || (interrupted
      ? message.state ? '生成已中断，以上是已收到的内容。' : '接收已中断，以上是已收到的内容。'
      : message.truncated ? '回复达到长度限制。' : '');
    if (noteText) {
      if (!view.note) {
        const note = document.createElement('p');
        note.className = 'truncated-note';
        view.note = note;
      }
      if (view.note.textContent !== noteText) view.note.textContent = noteText;
      parts.push(view.note);
    }
    parts.push(view.actions);
    syncChildren(view.article, parts);
  }

  function syncMessageView(conversation: Conversation, message: Message): MessageView {
    let cache = message.id ? conversationMessageViews.get(conversation) : undefined;
    if (message.id && !cache) {
      cache = new Map();
      conversationMessageViews.set(conversation, cache);
    }
    let view = message.id ? cache!.get(message.id) : messageViews.get(message);
    if (!view || view.role !== message.role) {
      view = createMessageView(conversation, message);
      if (message.id) cache!.set(message.id, view);
      else messageViews.set(message, view);
    }
    view.message = message;
    if (message.id && view.article.dataset.messageId !== message.id) {
      view.article.dataset.messageId = message.id;
    }
    if (view.role === 'user') {
      const attachmentsKey = JSON.stringify(message.attachments ?? []);
      if (view.attachmentsKey !== attachmentsKey) {
        view.attachmentsKey = attachmentsKey;
        view.attachments = message.attachments?.length
          ? attachmentDrafts.messageCards(message.attachments, file => {
            if (state.activeId !== conversation.id || state.busy(conversation)) return;
            attachmentDrafts.reference(conversation.id, file);
            if (!prompt.disabled) prompt.focus({ preventScroll: true });
          }) : undefined;
      }
      const parts: HTMLElement[] = [];
      if (view.attachments) parts.push(view.attachments);
      if (message.content) {
        if (view.bodyText !== message.content) view.content.textContent = message.content;
        view.bodyText = message.content;
        parts.push(view.content);
      }
      if (view.createdAt !== message.created_at) {
        view.createdAt = message.created_at;
        const sent = new Date(message.created_at ?? NaN);
        view.time.hidden = !Number.isFinite(sent.getTime());
        if (!view.time.hidden) {
          view.time.dateTime = sent.toISOString();
          view.time.title = sent.toLocaleString();
          view.time.textContent = sent.toLocaleTimeString(undefined, { hour: 'numeric', minute: '2-digit' });
        }
      }
      view.copy.hidden = !message.content;
      if (!view.time.hidden || !view.copy.hidden) parts.push(view.actions);
      syncChildren(view.article, parts);
      return view;
    }
    syncAssistantMessage(conversation, view, message);
    return view;
  }

  function buildStreamElement(): HTMLElement | null {
    const conversation = state.current();
    const flight = state.activity(state.activeId).flight;
    const hasBody = Boolean(flight?.text.trim());
    const hasReasoning = Boolean(flight?.reasoning.trim());
    if (flight && (hasBody || hasReasoning || flight.continueId)) {
      let view = streamViews.get(flight);
      if (!view) {
        const article = document.createElement('article');
        article.className = 'message assistant streaming';
        if (flight.continueId) article.dataset.messageId = flight.continueId;
        article.setAttribute('aria-label', 'AI 正在回复');
        const content = document.createElement('div');
        content.className = 'message-content';
        view = { article, content, text: '' };
        streamViews.set(flight, view);
      }
      const parts: HTMLElement[] = [];
      const messageId = flight.assistantId ?? flight.continueId;
      if (hasReasoning) {
        view.reasoning ??= createReasoningView(conversation, messageId, true);
        parts.push(syncReasoningView(view.reasoning, flight.reasoning, hasBody ? 'done' : 'thinking', conversation, messageId));
      }
      if (hasBody) {
        if (view.text !== flight.text) {
          renderContent(view.content, flight.text, true);
          view.text = flight.text;
        }
        parts.push(view.content);
      }
      syncChildren(view.article, parts);
      if (streamElement !== view.article) {
        const previous = streamElement;
        streamElement = view.article;
        if (previous?.parentElement) previous.replaceWith(streamElement);
      }
      return streamElement;
    }
    if (flight) {
      if (!streamElement?.classList.contains('pending')) {
        const previous = streamElement;
        const waiting = document.createElement('div');
        waiting.className = 'pending';
        const dot = document.createElement('span');
        dot.className = 'pending-dot';
        waiting.append(dot, document.createTextNode(!flight.assistantId && !flight.regenerate ? '正在发送并等待回复…' : '正在等待回复…'));
        streamElement = waiting;
        if (previous?.parentElement) previous.replaceWith(streamElement);
      }
      return streamElement;
    }
    streamElement?.remove();
    streamElement = null;
    return null;
  }

  function rememberReasoning(conversation: Conversation, flight: PendingReply) {
    if (flight.assistantId && flight.reasoning.trim()) {
      const shown = streamViews.get(flight)?.reasoning;
      const open = shown?.details.open ?? isReasoningExpanded(conversation, flight.assistantId, true);
      setReasoningExpanded(conversation, flight.assistantId, open);
    }
  }

  return { syncMessageView, buildStreamElement, rememberReasoning };
}
