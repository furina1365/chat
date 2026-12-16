import { generationError } from '../errors';
import type { Conversation, Message, PendingReply } from '../types';
import { chatRequest, type ReplyRequest } from './request';

type Progress =
  | { kind: 'meta'; userId: string; first: boolean }
  | { kind: 'delta' | 'done' | 'snapshot' | 'ignored' };

// A response can be a replay of a request already saved on another branch.
// Only history can decide which branch to display in that case.
export function createReply(conversation: Conversation, request: ReplyRequest, retry = false) {
  const continuing = 'answerId' in request;
  const prefix = continuing ? conversation.messages.at(-1) : undefined;
  const flight: PendingReply = {
    controller: new AbortController(), requestId: request.requestId,
    text: prefix?.content || '', reasoning: prefix?.reasoning || '',
    regenerate: 'questionId' in request, continueId: continuing ? request.answerId : undefined,
    stopped: false, finished: false,
  };
  let userId: string | undefined;
  const manualVersion = conversation.modelManualVersion ?? 0;
  if (!retry && !continuing) {
    conversation.provider = request.model.provider;
    conversation.model = request.model.model;
    conversation.reasoningEffort = request.reasoningEffort;
  }

  function consume(event: string, data: Record<string, unknown>): Progress {
    if (event === 'error') throw generationError(data);
    if (event === 'meta') {
      if (typeof data.user_message_id !== 'string' || typeof data.assistant_message_id !== 'string') throw new Error('回复消息 ID 异常。');
      const firstMeta = flight.assistantId === undefined;
      if ((continuing && data.assistant_message_id !== request.answerId)
        || (!firstMeta && (flight.assistantId !== data.assistant_message_id || userId !== data.user_message_id))) {
        throw new Error('回复消息 ID 异常。');
      }
      userId = data.user_message_id;
      flight.assistantId = data.assistant_message_id;
      if (!continuing && !flight.regenerate && !retry && (conversation.modelManualVersion ?? 0) === manualVersion) {
        conversation.modelManual = false;
      }
      if ('content' in request) {
        if (!retry && !conversation.messages.some((message) => message.id === data.user_message_id)) {
          conversation.messages.push({ id: data.user_message_id, role: 'user', state: 'completed', content: request.content,
            created_at: typeof data.user_created_at === 'number' ? data.user_created_at : undefined,
            attachments: request.attachments });
        }
      }
      if (continuing && data.snapshot === true) {
        flight.finished = true;
        return { kind: 'snapshot' };
      }
      return { kind: 'meta', userId: data.user_message_id, first: firstMeta };
    }
    if (event === 'delta' || event === 'reasoning_delta') {
      if (typeof data.text !== 'string') throw new Error(event === 'delta' ? '回复格式异常。' : '思考内容格式异常。');
      if (event === 'delta') flight.text += data.text;
      else flight.reasoning += data.text;
      return { kind: 'delta' };
    }
    if (event !== 'done') return { kind: 'ignored' };
    if (typeof data.finish_reason !== 'string' || !['stop', 'length', 'refusal', 'other'].includes(data.finish_reason)) throw new Error('回复结束状态异常。');
    if (!flight.assistantId || data.assistant_message_id !== flight.assistantId) throw new Error('回复消息 ID 异常。');
    if (!flight.text.trim() && data.finish_reason !== 'refusal') throw new Error('没有收到有效回复，请重试。');
    flight.finished = true;
    if (flight.regenerate && !retry && (conversation.modelManualVersion ?? 0) === manualVersion) {
      conversation.modelManual = false;
    }
    if (!retry || continuing) {
      const reply: Message = {
        ...prefix, id: flight.assistantId, state: 'completed', role: 'assistant',
        content: flight.text, reasoning: flight.reasoning,
        finish_reason: data.finish_reason, truncated: data.truncated === true,
        error: '', interrupted: false, continue_from: undefined,
      };
      const last = conversation.messages.at(-1);
      if (continuing) {
        if (last?.id === flight.continueId) conversation.messages[conversation.messages.length - 1] = reply;
      } else if (flight.regenerate && last?.role === 'assistant') conversation.messages[conversation.messages.length - 1] = reply;
      else conversation.messages.push(reply);
    }
    return { kind: 'done' };
  }

  return { flight, request, retry, body: chatRequest(conversation.id, request), consume };
}

export type Reply = ReturnType<typeof createReply>;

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
