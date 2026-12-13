import { type ApiError, requiresChatCredential } from '../errors';
import type { Conversation, PendingReply, PendingSend } from '../types';
import { selectionsKey } from './attachments';
import type { Reply } from './reply';
import type { ReplyRequest } from './request';
import { type ChatState, isGenerating, latestQuestionId } from './state';

export function reconcileUnconfirmedReply(
  state: ChatState, conversation: Conversation, request: ReplyRequest, error: ApiError,
  refreshed: boolean, retry: boolean, chatCredentialEnabled: boolean,
) {
  if (error.code === 'chat_request_in_progress') return;
  const activity = state.activity(conversation.id);
  // 开启校验时，队列拒绝会撤回历史占位。
  const queueRejected = !chatCredentialEnabled && error.status === 503 && error.code === 'unavailable'
    && error.message === '模型任务队列已满，请稍后重试。';
  const existingRequest = retry && error.status === 409 && error.code === 'conflict'
    && error.message === '该请求已处理或正在生成，请刷新历史后重试。';
  const recorded = queueRejected || existingRequest;
  const rejected = !retry && error.status !== undefined && error.status >= 400 && error.status < 500;
  if ('answerId' in request && ((refreshed && !isGenerating(conversation) && state.matchingAction(conversation) !== request)
    || (error.status === 409 && error.message === '当前回复已变化，请刷新历史后继续生成。')
    || (error.status === 400 && error.message === '此回复无法继续生成。'))) {
    activity.action = undefined;
    return;
  }
  if (!recorded && !rejected) return;
  if (recorded && (!refreshed || isGenerating(conversation))) return;

  const answer = conversation.messages.at(-1);
  if ('content' in request) {
    const question = conversation.messages.at(-2);
    const completedDuringRetry = existingRequest && answer?.state === 'completed';
    const saved = refreshed && question?.role === 'user' && question.id && question.content === request.content
      && selectionsKey(question.attachments) === selectionsKey(request.attachments)
      && question.parent_id === request.parentId && answer?.role === 'assistant' && answer.parent_id === question.id
      && (completedDuringRetry || answer.state === 'failed' || answer.state === 'interrupted');
    if (saved) {
      if (!completedDuringRetry) {
        activity.failure = existingRequest ? answer.error || '生成已结束，请重新生成。' : request.error;
      }
      return request;
    } else if (recorded) {
      activity.send = undefined;
      activity.notice = '原请求已结束，请在历史中查看。';
    } else {
      request.rejected = true;
    }
  } else {
    if ('answerId' in request) {
      if (state.matchingAction(conversation) === request) return;
      activity.action = undefined;
      if (!refreshed) activity.failure = request.error;
      return;
    }
    activity.action = undefined;
    const completedDuringRetry = existingRequest && answer?.role === 'assistant' && answer.state === 'completed'
      && answer.id !== request.previousAssistantId;
    if (!completedDuringRetry && latestQuestionId(conversation) === request.questionId) {
      activity.failure = existingRequest ? '生成已结束，请重新生成。' : request.error;
    }
  }
}

export function preservePartialReply(
  conversation: Conversation, flight: PendingReply, savedFlightError: string, quotaError: string, retry: boolean,
) {
  const continuing = Boolean(flight.continueId);
  const last = conversation.messages.at(-1);
  if (continuing && !quotaError && !flight.finished && flight.assistantId && last?.id === flight.continueId) {
    conversation.messages[conversation.messages.length - 1] = {
      ...last, role: 'assistant', content: flight.text, reasoning: flight.reasoning, state: 'interrupted',
      interrupted: true, error: savedFlightError, continue_from: undefined,
    };
  } else if (!continuing && !retry && !flight.regenerate && !flight.finished && flight.assistantId
    && (flight.text.trim() || flight.reasoning.trim())) {
    conversation.messages.push({ role: 'assistant', content: flight.text, reasoning: flight.reasoning, interrupted: true });
  }
}

interface ReplyOutcome {
  refreshed: boolean;
  chatCredentialEnabled: boolean;
  savedFlightError: string;
  quotaError: string;
  responseError?: ApiError;
}

// History can show a completed reply even after a local stop or a lost connection.
export function finishReply(state: ChatState, conversation: Conversation, reply: Reply, outcome: ReplyOutcome) {
  const { flight, request, retry } = reply;
  const { refreshed, chatCredentialEnabled, savedFlightError, quotaError, responseError } = outcome;
  const activity = state.activity(conversation.id);
  activity.flight = undefined;
  const continuing = 'answerId' in request;
  let confirmed: PendingSend | undefined;
  if (continuing && activity.action === request) {
    if (flight.finished || (refreshed && !isGenerating(conversation) && !state.matchingAction(conversation))) {
      activity.action = undefined;
    } else if (savedFlightError) {
      request.error = savedFlightError;
    }
  }
  if (quotaError) {
    if ('content' in request && !flight.assistantId) request.rejected = true;
    if (continuing) {
      const last = conversation.messages.at(-1);
      if (last?.id === request.answerId && last.continue_from === request.revision) activity.action = request;
      else activity.action = undefined;
    } else if (!('content' in request) && activity.action === request) activity.action = undefined;
    activity.failure = quotaError;
  } else if (responseError && !flight.stopped && !requiresChatCredential(responseError)) {
    confirmed = reconcileUnconfirmedReply(state, conversation, request, responseError, refreshed, retry, chatCredentialEnabled);
  }

  const saved = flight.assistantId ? conversation.messages.find((message) => message.id === flight.assistantId) : undefined;
  if (flight.stopped && saved?.state !== 'completed') {
    if (flight.verifying) activity.notice = 'content' in request ? '已取消发送。' : '已取消生成。';
    else activity.notice = flight.assistantId ? '已停止接收回复。' : '已停止接收，保存状态待确认，可使用原请求重试。';
  }
  if (savedFlightError && saved?.state !== 'completed' && !isGenerating(conversation) && !conversation.messages.at(-1)?.error) {
    activity.failure = savedFlightError;
  }
  return confirmed;
}
