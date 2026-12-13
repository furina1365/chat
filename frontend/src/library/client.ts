export interface LibrarySession {
  id: string;
  controller: AbortController;
}

export class LibraryError extends Error {
  constructor(readonly status: number, readonly code?: string, message?: string) {
    super(message || '操作失败，请稍后重试。');
  }
}

export function requestError(status: number, body: unknown) {
  const data = body as { code?: string; error?: string } | null;
  return new LibraryError(status, data?.code, data?.error);
}

export function failure(error: unknown) {
  return error instanceof LibraryError ? error.message : '无法完成操作，请重试。';
}

export async function requireSuccess(response: Response) {
  if (!response.ok) throw requestError(response.status, await response.json().catch(() => null));
  return response;
}

export async function readText(response: Response) {
  return new TextDecoder('utf-8', { ignoreBOM: true }).decode(await response.arrayBuffer());
}

export function requireCurrent(owner: LibrarySession) {
  owner.controller.signal.throwIfAborted();
}

export function createLibraryClient(apiBase: string, onSessionFailure: (code?: string) => void, status: HTMLElement) {
  let session: LibrarySession | undefined;

  function setSession(id?: string) {
    session?.controller.abort();
    session = id ? { id, controller: new AbortController() } : undefined;
  }

  function handleSessionError(error: unknown) {
    if (!(error instanceof LibraryError) || !['session_changed', 'unauthenticated'].includes(error.code ?? '')) return false;
    onSessionFailure(error.code);
    return true;
  }

  function reportError(owner: LibrarySession, error: unknown, target = status) {
    if (owner === session && !handleSessionError(error)) target.textContent = failure(error);
  }

  async function ownerRequest(owner: LibrarySession, path: string, body?: object, signal = owner.controller.signal) {
    requireCurrent(owner);
    const headers: Record<string, string> = { 'X-Chat-Session': owner.id };
    if (body) {
      headers['Content-Type'] = 'application/json';
      headers['X-Chat-Request'] = '1';
    }
    const response = await fetch(`${apiBase}${path}`, {
      credentials: 'include', signal, headers,
      method: body ? 'POST' : 'GET', body: body ? JSON.stringify(body) : undefined,
    });
    requireCurrent(owner);
    return requireSuccess(response);
  }

  return { apiBase, setSession, handleSessionError, reportError, ownerRequest, get session() { return session; } };
}

export type LibraryClient = ReturnType<typeof createLibraryClient>;
