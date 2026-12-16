import { type ApiError, requiresChatCredential } from '../errors';
import type { AttachmentSelection, Conversation, PendingContinue, PendingRegenerate, PendingReply, PendingSend } from '../types';
import type { Reply } from './reply';
import type { ReplyRequest } from './request';

function selectionsKey(files: readonly AttachmentSelection[] = []) {
  return files.map(({ id, mode }) => `${id}:${mode}`).join(',');
}

export function isGenerating(conversation: Conversation | undefined) {
  return Boolean(conversation?.active_message_id) || conversation?.messages.at(-1)?.state === 'generating';
}

export function latestQuestionId(conversation: Conversation): string | undefined {
  const last = conversation.messages.at(-1);
  const question = last?.role === 'assistant' ? conversation.messages.at(-2) : last;
  return question?.role === 'user' ? question.id : undefined;
}

interface ReplyOutcome {
  refreshed: boolean;
  chatCredentialEnabled: boolean;
  savedFlightError: string;
  quotaError: string;
  responseError?: ApiError;
}

export class ConversationActivity {
  flight?: PendingReply;
  send?: PendingSend;
  action?: PendingRegenerate | PendingContinue;
  selecting = false;
  failure?: string;
  notice?: string;
  loadError?: string;

  begin({ request, flight }: Reply) {
    request.error = '';
    if ('content' in request) this.send = request;
    else this.action = request;
    this.flight = flight;
    this.failure = undefined;
    this.notice = undefined;
    this.loadError = undefined;
  }

  confirm(request: ReplyRequest) {
    if (this.send === request) this.send = undefined;
    // 续写直到收到最终状态或刷新历史后，才知道原版本能否继续重试。
    if ('questionId' in request && this.action === request) this.action = undefined;
  }

  loaded(conversation: Conversation, selected = false) {
    this.loadError = undefined;
    this.failure = undefined;
    if (selected) this.notice = undefined;
    if (this.action && 'answerId' in this.action && !this.flight && !isGenerating(conversation)
      && !this.matchingAction(conversation)) this.action = undefined;
  }

  loadFailed(message: string) {
    this.loadError = message;
  }

  setSelecting(selecting: boolean) {
    this.selecting = selecting;
  }

  matchingSend(text: string, files: readonly AttachmentSelection[]) {
    return this.send && this.send.content === text && selectionsKey(this.send.attachments) === selectionsKey(files)
      ? this.send : undefined;
  }

  matchingAction(conversation: Conversation) {
    const request = this.action;
    if (!request) return;
    if ('questionId' in request) return request.questionId === latestQuestionId(conversation) ? request : undefined;
    const last = conversation.messages.at(-1);
    return request.answerId === last?.id && request.revision === last.continue_from ? request : undefined;
  }

  reconcileUnconfirmedReply(
    conversation: Conversation, request: ReplyRequest, error: ApiError,
    refreshed: boolean, retry: boolean, chatCredentialEnabled: boolean,
  ) {
    if (error.code === 'chat_request_in_progress') return;
    // 开启校验时，队列拒绝会撤回历史占位。
    const queueRejected = !chatCredentialEnabled && error.status === 503 && error.code === 'unavailable'
      && error.reason === 'model_queue_full';
    const existingRequest = retry && error.status === 409 && error.code === 'conflict'
      && error.reason === 'request_already_recorded';
    const recorded = queueRejected || existingRequest;
    const rejected = !retry && error.status !== undefined && error.status >= 400 && error.status < 500;
    if ('answerId' in request && ((refreshed && !isGenerating(conversation) && this.matchingAction(conversation) !== request)
      || (error.status === 409 && error.reason === 'reply_changed')
      || (error.status === 400 && error.reason === 'cannot_continue'))) {
      this.action = undefined;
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
          this.failure = existingRequest ? answer.error || '生成已结束，请重新生成。' : request.error;
        }
        return request;
      } else if (recorded) {
        this.send = undefined;
        this.notice = '原请求已结束，请在历史中查看。';
      } else {
        request.rejected = true;
      }
    } else {
      if ('answerId' in request) {
        if (this.matchingAction(conversation) === request) return;
        this.action = undefined;
        if (!refreshed) this.failure = request.error;
        return;
      }
      this.action = undefined;
      const completedDuringRetry = existingRequest && answer?.role === 'assistant' && answer.state === 'completed'
        && answer.id !== request.previousAssistantId;
      if (!completedDuringRetry && latestQuestionId(conversation) === request.questionId) {
        this.failure = existingRequest ? '生成已结束，请重新生成。' : request.error;
      }
    }
  }

  // History can show a completed reply even after a local stop or a lost connection.
  finishReply(conversation: Conversation, reply: Reply, outcome: ReplyOutcome) {
    const { flight, request, retry } = reply;
    const { refreshed, chatCredentialEnabled, savedFlightError, quotaError, responseError } = outcome;
    this.flight = undefined;
    const continuing = 'answerId' in request;
    let confirmed: PendingSend | undefined;
    if (continuing && this.action === request) {
      if (flight.finished || (refreshed && !isGenerating(conversation) && !this.matchingAction(conversation))) {
        this.action = undefined;
      } else if (savedFlightError) {
        request.error = savedFlightError;
      }
    }
    if (quotaError) {
      if ('content' in request && !flight.assistantId) request.rejected = true;
      if (continuing) {
        const last = conversation.messages.at(-1);
        if (last?.id === request.answerId && last.continue_from === request.revision) this.action = request;
        else this.action = undefined;
      } else if (!('content' in request) && this.action === request) this.action = undefined;
      this.failure = quotaError;
    } else if (responseError && !flight.stopped && !requiresChatCredential(responseError)) {
      confirmed = this.reconcileUnconfirmedReply(conversation, request, responseError, refreshed, retry, chatCredentialEnabled);
    }

    const saved = flight.assistantId ? conversation.messages.find((message) => message.id === flight.assistantId) : undefined;
    if (flight.stopped && saved?.state !== 'completed') {
      if (flight.verifying) this.notice = 'content' in request ? '已取消发送。' : '已取消生成。';
      else this.notice = flight.assistantId ? '已停止接收回复。' : '已停止接收，保存状态待确认，可使用原请求重试。';
    }
    if (savedFlightError && saved?.state !== 'completed' && !isGenerating(conversation) && !conversation.messages.at(-1)?.error) {
      this.failure = savedFlightError;
    }
    if (confirmed) this.confirm(confirmed);
    return confirmed;
  }
}
