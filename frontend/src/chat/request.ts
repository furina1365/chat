import type { ChatRequest, Message, PendingContinue, PendingRegenerate, PendingSend } from '../types';

export type ReplyRequest = PendingSend | PendingRegenerate | PendingContinue;

export function makeId() {
  const bytes = new Uint32Array(2);
  crypto.getRandomValues(bytes);
  return `${Date.now().toString(36)}-${Array.from(bytes, value => value.toString(36)).join('')}`;
}

export function withinContextLimit(messages: readonly Pick<Message, 'role' | 'content'>[]) {
  const encoder = new TextEncoder();
  let userBytes = 0;
  let assistantBytes = 0;
  for (const message of messages) {
    const bytes = encoder.encode(message.content).byteLength;
    if (message.role === 'user') userBytes += bytes;
    else assistantBytes += bytes;
  }
  return messages.length <= 200 && userBytes <= 240 * 1024 && assistantBytes <= 4 * 1024 * 1024;
}

export function chatRequest(id: string, request: ReplyRequest): ChatRequest {
  const base = { stream: true, conversation_id: id, request_id: request.requestId };
  const continuing = 'answerId' in request;
  return continuing
    ? { ...base, continue_message_id: request.answerId, continue_from: request.revision }
    : {
      ...base, provider: request.model.provider, model: request.model.model, reasoning_effort: request.reasoningEffort,
      ...('content' in request ? {
        content: request.content,
        attachments: request.attachments?.map(({ id, mode }) => ({ id, mode })),
      } : { regenerate_message_id: request.questionId }),
    };
}
