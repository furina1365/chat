export class ApiError extends Error {
  constructor(message: string, readonly code: string, readonly status?: number, readonly reason?: string) { super(message); }
}
export function errorCode(error: unknown): string | undefined {
  return error instanceof ApiError ? error.code : undefined;
}
export function errorMessage(error: unknown): string {
  return error instanceof Error ? error.message : '请求失败，请稍后重试。';
}
export function errorPayload(data: unknown): { code?: string; error?: string; reason?: string; recoverAt?: number } {
  if (typeof data !== 'object' || data === null) return {};
  return {
    code: 'code' in data && typeof data.code === 'string' ? data.code : undefined,
    reason: 'reason' in data && typeof data.reason === 'string' ? data.reason : undefined,
    error: 'error' in data && typeof data.error === 'string' ? data.error : undefined,
    recoverAt: 'recover_at' in data && typeof data.recover_at === 'number' ? data.recover_at : undefined,
  };
}

const quotaTimeFormat = new Intl.DateTimeFormat('zh-CN', {
  month: 'numeric', day: 'numeric', hour: '2-digit', minute: '2-digit', hourCycle: 'h23', timeZone: 'Asia/Singapore',
});
export function quotaRecovery(recoverAt: number) {
  return `预计 ${quotaTimeFormat.format(recoverAt)} 恢复（新加坡时间）`;
}
export function isQuotaRejection(code: string | undefined) {
  return code === 'personal_token_quota_exceeded' || code === 'site_token_quota_exceeded';
}
export function generationError(data: unknown, status?: number) {
  const { code, error, reason, recoverAt } = errorPayload(data);
  let message = error || '生成失败，请重试。';
  if (isQuotaRejection(code) && recoverAt !== undefined) message += quotaRecovery(recoverAt) + '。';
  return new ApiError(message, code || 'generation_failed', status, reason);
}
export function requiresChatCredential(error: ApiError) {
  return error.status === 403 && error.code === 'chat_credential_required';
}

export function unsavedFailureMessage(error: unknown): string {
  if (error instanceof TypeError || errorCode(error) === 'stream_incomplete') {
    return '连接已断开，保存结果尚未确认，可用原请求重试。';
  }
  return errorMessage(error);
}
