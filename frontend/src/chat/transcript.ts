import { onPendingMarkdownLayout } from '../content';
import { $, syncChildren } from '../dom';
import type { Conversation, PendingReply } from '../types';
import { type createMessageRenderer, type MessageView, isNearEnd, scrollToEnd } from './messages';
import type { ReplyRequest } from './request';
import type { ChatState } from './state';
import { isGenerating } from './activity';

export function bindTranscript(
  state: ChatState, messages: ReturnType<typeof createMessageRenderer>, updateComposer: () => void,
) {
  const { syncMessageView, buildStreamElement } = messages;
  const messagesElement = $('#messages');

  let streamFrame: number | null = null;

  const scrollArea = $('#conversation-scroll');
  const jumpToLatestButton = $('#jump-to-latest');
  let latestReply: Element | undefined;

  const turnViews = new WeakMap<MessageView, HTMLDivElement>();
  interface ActiveTurnAnchor {
    userMessageId?: string;
    requestId?: string;
    element?: HTMLDivElement;
    scrolled?: boolean;
  }
  const activeTurnByConversation = new Map<string, ActiveTurnAnchor>();

  function renderMessages() {
    syncTurnMinHeight();
    const conversation = state.current();
    const anchor = conversation ? activeTurnByConversation.get(conversation.id) : undefined;
    const flight = state.activity(state.activeId).flight;
    const currentStream = buildStreamElement();
    const turns: { owner?: MessageView; userId?: string; articles: HTMLElement[] }[] = [];
    if (conversation) {
      const busy = state.busy(conversation);
      const last = conversation.messages.at(-1);
      const hiddenMessageId = flight?.continueId ?? (flight?.finished ? flight.assistantId : undefined);
      for (const message of conversation.messages) {
        if (hiddenMessageId && message.id === hiddenMessageId) continue;
        const view = syncMessageView(conversation, message);
        if (view.role === 'assistant') {
          view.regenerate.hidden = message !== last;
          view.regenerate.disabled = busy;
          if (view.continueButton) {
            view.continueButton.hidden = message !== last;
            view.continueButton.disabled = busy;
          }
          if (message.versions && message.versions.total > 1) {
            view.article.querySelector<HTMLButtonElement>('.reply-version-previous')!.disabled = busy || !message.versions.previous_id;
            view.article.querySelector<HTMLButtonElement>('.reply-version-next')!.disabled = busy || !message.versions.next_id;
          }
        }
        if (message.role === 'user' || !turns.length) {
          turns.push({ owner: view, userId: message.role === 'user' ? message.id : undefined, articles: [view.article] });
        } else {
          turns[turns.length - 1]!.articles.push(view.article);
        }
      }
    }
    const hasPendingTurn = Boolean(flight && anchor && anchor.requestId === flight.requestId && !anchor.userMessageId);
    const attachStreamToLastTurn = Boolean(currentStream && !hasPendingTurn && turns.length);
    const turnElements: HTMLDivElement[] = [];
    for (let index = 0; index < turns.length; ++index) {
      const turn = turns[index]!;
      let turnEl = turn.owner ? turnViews.get(turn.owner) : undefined;
      if (!turnEl) {
        if (anchor?.element && anchor.userMessageId && anchor.userMessageId === turn.userId) {
          turnEl = anchor.element;
        } else {
          turnEl = document.createElement('div');
          turnEl.className = 'chat-turn';
        }
        if (turn.owner) turnViews.set(turn.owner, turnEl);
      }
      const active = Boolean(anchor?.userMessageId && turn.userId && anchor.userMessageId === turn.userId);
      turnEl.classList.toggle('active-turn', active);
      if (active && anchor) anchor.element = turnEl;
      const children = attachStreamToLastTurn && index === turns.length - 1 && currentStream
        ? [...turn.articles, currentStream] : turn.articles;
      syncChildren(turnEl, children);
      turnElements.push(turnEl);
    }
    if (hasPendingTurn && anchor) {
      let pendingTurnEl = anchor.element;
      if (!pendingTurnEl || turnElements.includes(pendingTurnEl)) {
        pendingTurnEl = document.createElement('div');
        pendingTurnEl.className = 'chat-turn active-turn';
        anchor.element = pendingTurnEl;
      } else {
        pendingTurnEl.classList.add('active-turn');
      }
      syncChildren(pendingTurnEl, currentStream ? [currentStream] : []);
      turnElements.push(pendingTurnEl);
    } else if (currentStream && !attachStreamToLastTurn) {
      const fallbackTurn = document.createElement('div');
      fallbackTurn.className = 'chat-turn';
      fallbackTurn.append(currentStream);
      turnElements.push(fallbackTurn);
    }
    syncChildren(messagesElement, turnElements);
    trackLatestReply();
  }

  function renderPendingReply() {
    const nextStream = buildStreamElement();
    if (!nextStream) return;
    const lastTurn = messagesElement.lastElementChild;
    const target = lastTurn instanceof HTMLElement && lastTurn.classList.contains('chat-turn') ? lastTurn : messagesElement;
    if (nextStream.parentElement !== target || target.lastElementChild !== nextStream) {
      target.append(nextStream);
    }
    trackLatestReply();
  }

  function syncTurnMinHeight() {
    const style = getComputedStyle(messagesElement);
    const padY = (parseFloat(style.paddingTop) || 0) + (parseFloat(style.paddingBottom) || 0);
    const minHeight = Math.max(0, Math.floor(scrollArea.clientHeight - padY));
    if (style.getPropertyValue('--chat-turn-min-height') !== `${minHeight}px`) {
      messagesElement.style.setProperty('--chat-turn-min-height', `${minHeight}px`);
    }
  }

  function scrollTurnToTop(turnEl: HTMLElement | undefined, behavior: ScrollBehavior = 'smooth') {
    if (!turnEl || !turnEl.isConnected) return;
    const paddingTop = parseFloat(getComputedStyle(messagesElement).paddingTop) || 0;
    const offset = turnEl.getBoundingClientRect().top - scrollArea.getBoundingClientRect().top - paddingTop;
    if (Math.abs(offset) < 1) return;
    scrollArea.scrollTo({ top: scrollArea.scrollTop + offset, behavior });
  }

  function alignConversationView(id: string | null) {
    if (!id) return;
    const conversation = state.current();
    const anchor = activeTurnByConversation.get(id);
    if (anchor?.element) {
      scrollTurnToTop(anchor.element, 'instant');
      return;
    }
    if (conversation && isGenerating(conversation)) {
      const lastUser = [...conversation.messages].reverse().find((message) => message.role === 'user' && message.id);
      if (lastUser?.id) {
        activeTurnByConversation.set(id, { userMessageId: lastUser.id, scrolled: true });
        renderMessages();
        const updated = activeTurnByConversation.get(id);
        if (updated?.element) {
          scrollTurnToTop(updated.element, 'instant');
          return;
        }
      }
    }
    scrollToEnd(scrollArea);
    // 历史消息从纯文本切换到排版后的内容时，仅在用户仍停留在底部时跟随。
    onPendingMarkdownLayout(render => {
      const follow = state.activeId === id && !activeTurnByConversation.has(id) && isNearEnd(scrollArea, 4);
      render();
      if (follow) scrollToEnd(scrollArea);
    });
  }

  if (typeof ResizeObserver !== 'undefined') {
    new ResizeObserver(() => requestAnimationFrame(syncTurnMinHeight)).observe(scrollArea);
  }

  const latestReplyResize = typeof ResizeObserver !== 'undefined' ? new ResizeObserver(updateJumpToLatest) : undefined;
  latestReplyResize?.observe(scrollArea);
  latestReplyResize?.observe(messagesElement);
  scrollArea.addEventListener('scroll', updateJumpToLatest, { passive: true });
  jumpToLatestButton.addEventListener('click', () => {
    const distance = latestReplyDistance();
    if (distance <= 0) return;
    const padding = parseFloat(getComputedStyle(messagesElement).paddingBottom) || 0;
    scrollArea.focus({ preventScroll: true });
    scrollArea.scrollBy({ top: distance + padding, behavior: 'auto' });
  });

  function trackLatestReply() {
    const last = messagesElement.lastElementChild?.lastElementChild;
    const reply = last?.classList.contains('assistant') ? last : undefined;
    if (latestReply === reply) return;
    if (latestReply) latestReplyResize?.unobserve(latestReply);
    latestReply = reply;
    if (reply) latestReplyResize?.observe(reply);
    updateJumpToLatest();
  }

  function latestReplyDistance() {
    if (!latestReply || !scrollArea.clientHeight) return 0;
    const viewportBottom = scrollArea.getBoundingClientRect().top + scrollArea.clientHeight;
    return latestReply.getBoundingClientRect().bottom - viewportBottom;
  }

  function updateJumpToLatest() {
    jumpToLatestButton.hidden = latestReplyDistance() <= 2;
  }

  function paintStream(id: string) {
    if (state.activeId !== id || streamFrame !== null) return;
    streamFrame = requestAnimationFrame(() => {
      streamFrame = null;
      if (!state.activity(state.activeId).flight) return;
      renderPendingReply();
      updateComposer();
    });
  }

  function beginTurn(conversation: Conversation, request: ReplyRequest, retry: boolean) {
    const { id } = conversation;
    if ('content' in request) {
      const lastMessage = conversation.messages.at(-1);
      if (retry && lastMessage?.role === 'user' && lastMessage.id) {
        activeTurnByConversation.set(id, { userMessageId: lastMessage.id, requestId: request.requestId });
      } else if (!retry || !activeTurnByConversation.has(id)) {
        activeTurnByConversation.set(id, { requestId: request.requestId });
      }
    } else if ('questionId' in request) {
      activeTurnByConversation.set(id, { userMessageId: request.questionId });
    }
  }

  function scrollToTurn(id: string) {
    const anchor = activeTurnByConversation.get(id);
    if (anchor?.element && !anchor.scrolled) {
      anchor.scrolled = true;
      scrollTurnToTop(anchor.element, 'smooth');
    }
  }

  function confirmTurn(id: string, requestId: string, userId: string) {
    const anchor = activeTurnByConversation.get(id);
    if (anchor && anchor.requestId === requestId && !anchor.userMessageId) anchor.userMessageId = userId;
  }

  function endTurn(id: string, flight: PendingReply) {
    const anchor = activeTurnByConversation.get(id);
    if (anchor?.requestId === flight.requestId && !flight.assistantId && !anchor.userMessageId) {
      activeTurnByConversation.delete(id);
    }
  }

  function clear() {
    activeTurnByConversation.clear();
    if (streamFrame !== null) cancelAnimationFrame(streamFrame);
    streamFrame = null;
  }

  return {
    beginTurn, confirmTurn, endTurn, scrollToTurn, paintStream, clear,
    render: renderMessages, align: alignConversationView,
    forget: (id: string) => activeTurnByConversation.delete(id),
    nearEnd: () => isNearEnd(scrollArea), rememberReasoning: messages.rememberReasoning,
  };
}

export type Transcript = ReturnType<typeof bindTranscript>;
