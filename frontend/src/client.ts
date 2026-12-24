import { ApiError, errorPayload, generationError } from './errors';
import type { Attachment, AuthenticatedSession, ChatRequest, GetResponses, PostContracts } from './types';

export type Client = ReturnType<typeof createClient>;

export function createClient(apiBase: string, onSignOut?: (message: string) => void) {
  let session: AuthenticatedSession | undefined;
  let epoch = 0;

  function setSession(next?: AuthenticatedSession) {
    session = next;
    ++epoch;
  }

  function apiHeaders(write: boolean, bindSession = true): Record<string, string> {
    const headers: Record<string, string> = write ? { 'Content-Type': 'application/json', 'X-Chat-Request': '1' } : {};
    if (bindSession && session?.session_id) headers['X-Chat-Session'] = session.session_id;
    return headers;
  }

  function handleSessionFailure(code: string | undefined) {
    if (!session) return;
    if (code === 'session_changed') onSignOut?.('登录会话已变化，请刷新页面以使用当前账号。');
    if (code === 'unauthenticated') onSignOut?.('登录已过期，请重新登录。');
  }

  function api<P extends keyof GetResponses>(path: P, body?: undefined, signal?: AbortSignal): Promise<GetResponses[P]>;
  function api<P extends keyof PostContracts>(path: P, body: PostContracts[P]['body'], signal?: AbortSignal): Promise<PostContracts[P]['response']>;
  async function api(path: string, body?: object, signal?: AbortSignal): Promise<unknown> {
    const headers = apiHeaders(body !== undefined, path !== '/api/auth/config');
    // 旧服务会忽略该请求头，继续返回完整思考。
    if (path.startsWith('/api/conversation?') || path === '/api/conversation/select') {
      headers['X-Chat-Reasoning'] = 'lazy';
    }
    return requestJson(path, {
      method: body === undefined ? 'GET' : 'POST',
      headers,
      body: body === undefined ? undefined : JSON.stringify(body),
      signal,
    });
  }

  async function requestJson(path: string, options: RequestInit): Promise<unknown> {
    const version = epoch;
    const response = await fetch(`${apiBase}${path}`, { ...options, credentials: 'include' });
    const data: unknown = await response.json().catch(() => ({}));
    if (path !== '/api/auth/config' && version !== epoch) throw new ApiError('账号已切换。', 'session_changed', response.status);
    if (!response.ok) {
      const failure = errorPayload(data);
      handleSessionFailure(failure.code);
      throw new ApiError(failure.error || '请求失败，请稍后重试。', failure.code || 'request_failed', response.status);
    }
    return data;
  }

  async function postChatRequest(body: ChatRequest, version: number, signal: AbortSignal) {
    if (version !== epoch) throw new ApiError('账号已切换。', 'session_changed');
    signal.throwIfAborted();
    const response = await fetch(`${apiBase}/api/chat`, {
      method: 'POST', credentials: 'include',
      headers: apiHeaders(true),
      body: JSON.stringify(body),
      signal,
    });
    if (version !== epoch) throw new ApiError('账号已切换。', 'session_changed', response.status);
    if (response.ok) return response;
    const data: unknown = await response.json().catch(() => null);
    if (version !== epoch) throw new ApiError('账号已切换。', 'session_changed', response.status);
    const error = generationError(data, response.status);
    handleSessionFailure(error.code);
    return error;
  }

  async function uploadAttachment(file: File, requestId: string, signal: AbortSignal) {
    const query = new URLSearchParams({ name: file.name, request_id: requestId });
    const result = await requestJson(`/api/chat/attachments?${query}`, {
      method: 'POST', body: file, signal,
      headers: { ...apiHeaders(true), 'Content-Type': 'application/octet-stream' },
    }) as { attachment: Attachment };
    return result.attachment;
  }

  return {
    api, apiBase, uploadAttachment, postChatRequest, handleSessionFailure, setSession,
    get session() { return session; },
    get epoch() { return epoch; },
  };
}
