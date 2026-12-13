import type { ChatCredentialGate } from '../auth/credential';
import type { Client } from '../client';
import { $ } from '../dom';
import { ApiError, errorCode, errorMessage, isQuotaRejection, requiresChatCredential, unsavedFailureMessage } from '../errors';
import type { Conversation, Message, PendingSend } from '../types';
import { readEvents } from './events';
import type { History } from './history';
import type { ModelPicker } from './models';
import { finishReply, preservePartialReply } from './recovery';
import { createReply, type Reply } from './reply';
import { makeId, type ReplyRequest, withinContextLimit } from './request';
import { type ChatState, isGenerating, latestQuestionId } from './state';
import type { Transcript } from './transcript';

export function bindReplies(
  client: Client, state: ChatState, credential: ChatCredentialGate, history: History, models: ModelPicker,
  transcript: Transcript, view: {
    clearConfirmedSend(id: string, send: PendingSend): void;
    render(): void;
    renderList(): void;
    renderReplyProgress(): void;
    updateComposer(): void;
    refreshTokenUsage(): void;
  },
) {
  const { api } = client;
  const { render, renderList, updateComposer, renderReplyProgress, refreshTokenUsage, clearConfirmedSend } = view;
  const stopButton = $('#stop');
  const prompt = $('#prompt');

  function validateChatContext(messages: readonly Pick<Message, 'role' | 'content'>[]) {
    if (withinContextLimit(messages)) return true;
    state.formError = '对话内容过长，请新建对话继续。';
    updateComposer();
    return false;
  }

  stopButton.addEventListener('click', async () => {
    const conversationId = state.activeId;
    if (!conversationId) return;
    const flight = state.activity(conversationId).flight;
    if (!flight || flight.stopped || flight.finished) return;
    flight.stopped = true;
    updateComposer();
    if (flight.verifying) {
      flight.controller.abort();
      return;
    }
    const timeout = new AbortController();
    const timer = window.setTimeout(() => timeout.abort(), 400);
    try {
      await api('/api/chat/stop', { conversation_id: conversationId, request_id: flight.requestId }, timeout.signal);
    } catch {
      // The stream abort also cancels a request that never registered or reached another instance.
    } finally {
      clearTimeout(timer);
      flight.controller.abort();
    }
  });

  function regenerateReply(conversation: Conversation) {
    const questionId = latestQuestionId(conversation);
    if (!questionId) return;
    const messages = conversation.messages;
    const last = messages.at(-1);
    const previousAnswer = last?.role === 'assistant' ? last : undefined;
    const previous = state.matchingAction(conversation);
    if (credential.enabled && previous && 'questionId' in previous
      && previous.previousAssistantId === previousAnswer?.id) return requestReply(conversation, previous, true);
    const context = previousAnswer ? messages.slice(0, -1) : messages;
    if (!validateChatContext(context)) return;
    const model = models.selectedModel(conversation);
    if (!model) {
      state.formError = '当前模型不可用，请切换模型后重试。';
      updateComposer();
      return;
    }
    return requestReply(conversation, {
      questionId, previousAssistantId: previousAnswer?.id, model,
      reasoningEffort: models.selectedReasoningEffort(model, conversation), requestId: makeId(), error: '',
    });
  }

  function continueReply(conversation: Conversation, message: Message) {
    if (!message.id || !message.continue_from || conversation.messages.at(-1) !== message) return;
    const previous = state.matchingAction(conversation);
    if (previous && 'answerId' in previous) return requestReply(conversation, previous, true);
    return requestReply(conversation, {
      answerId: message.id, revision: message.continue_from, requestId: makeId(), error: '',
    });
  }

  async function postWithCredential({ flight, body }: Reply, epoch: number) {
    const id = body.conversation_id;
    const { signal } = flight.controller;
    let response = await client.postChatRequest(body, epoch, signal);
    // A shared grant can be spent by another tab between the status read and the retry.
    for (let retries = 0; retries < 2 && response instanceof ApiError && requiresChatCredential(response) && !flight.stopped; retries++) {
      flight.verifying = true;
      if (state.activeId === id) updateComposer();
      await credential.verify(signal);
      flight.verifying = false;
      if (state.activeId === id) updateComposer();
      response = await client.postChatRequest(body, epoch, signal);
    }
    return response;
  }

  async function requestReply(conversation: Conversation, request: ReplyRequest, retry = false) {
    const id = conversation.id;
    if (state.busy(conversation)) return;
    const activity = state.activity(id);
    request.error = '';
    if ('content' in request) activity.send = request;
    else activity.action = request;
    const continuing = 'answerId' in request;
    const epoch = client.epoch;
    const reply = createReply(conversation, request, retry);
    const { flight, consume } = reply;
    activity.flight = flight;
    activity.failure = undefined;
    activity.notice = undefined;
    activity.loadError = undefined;
    if (state.activeId === id) state.formError = '';
    transcript.beginTurn(conversation, request, retry);
    if (state.activeId === id) {
      render();
      if (!continuing) transcript.scrollToTurn(id);
    } else renderList();

    const isCurrent = () => epoch === client.epoch && state.isCurrent(id, flight);
    let savedFlightError = '';
    let quotaError = '';
    let responseError: ApiError | undefined;
    try {
      const response = await postWithCredential(reply, epoch);
      if (response instanceof ApiError) {
        responseError = response;
        throw response;
      }
      credential.afterRequest();
      await readEvents(response, (event, data) => {
        if (!isCurrent()) return true;
        const progress = consume(event, data);
        if (progress.kind === 'meta') {
          if (progress.first && state.conversations[0] !== conversation) void history.refreshRecentOrder();
          if ('content' in request) {
            clearConfirmedSend(id, request);
            transcript.confirmTurn(id, flight.requestId, progress.userId);
          } else if (!continuing && activity.action === request) {
            activity.action = undefined;
          }
          if (state.activeId === id) renderReplyProgress();
        }
        if (progress.kind === 'delta') transcript.paintStream(id);
        if (progress.kind === 'done' && state.activeId === id) updateComposer();
        return flight.finished;
      });
    } catch (error) {
      if (!isCurrent()) return;
      if (!flight.stopped) {
        const code = errorCode(error);
        if (isQuotaRejection(code) || code === 'token_usage_unavailable') quotaError = errorMessage(error);
        if (flight.assistantId) savedFlightError = error instanceof TypeError ? '连接已断开，请刷新对话确认回复状态。' : errorMessage(error);
        else request.error = unsavedFailureMessage(error);
      }
    }

    if (!isCurrent()) return;
    transcript.rememberReasoning(conversation, flight);
    let refreshed = false;
    try { refreshed = (await history.refresh(conversation)) === true; }
    catch (error) {
      if (!isCurrent()) return;
      history.recordError(id, error);
      preservePartialReply(conversation, flight, savedFlightError, quotaError, retry);
    }
    if (!isCurrent()) return;
    transcript.endTurn(id, flight);
    const confirmed = finishReply(state, conversation, reply, {
      refreshed, savedFlightError, quotaError, responseError, chatCredentialEnabled: credential.enabled,
    });
    if (confirmed) clearConfirmedSend(id, confirmed);
    if (!isGenerating(conversation)) void refreshTokenUsage();
    history.poll(conversation);
    if (state.activeId === id) {
      const follow = transcript.nearEnd();
      renderReplyProgress();
      if (follow && !prompt.disabled && document.activeElement === document.body
        && window.getSelection()?.isCollapsed && $('#account-page').hidden) {
        prompt.focus({ preventScroll: true });
      }
    }
  }

  return { requestReply, regenerateReply, continueReply, validateChatContext };
}

export type Replies = ReturnType<typeof bindReplies>;
