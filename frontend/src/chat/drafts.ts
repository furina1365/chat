const draftStoragePrefix = 'chat:draft:';

function draftSessionPrefix(sessionId: string) {
  return `${draftStoragePrefix}${sessionId}:`;
}

export function clearStoredDrafts(keepSessionId?: string) {
  try {
    const storage = sessionStorage;
    const keepPrefix = keepSessionId ? draftSessionPrefix(keepSessionId) : undefined;
    for (let i = storage.length - 1; i >= 0; i -= 1) {
      const key = storage.key(i);
      if (key?.startsWith(draftStoragePrefix) && (!keepPrefix || !key.startsWith(keepPrefix))) storage.removeItem(key);
    }
  } catch { /* 浏览器存储不可用。 */ }
}

export function createDrafts() {
  let currentSessionId: string | undefined;
  const drafts = new Map<string | null, string>();

  function readDraft(id: string | null) {
    const cached = drafts.get(id);
    if (cached !== undefined || !currentSessionId) return cached ?? '';
    try {
      return sessionStorage.getItem(draftSessionPrefix(currentSessionId) + (id ?? 'new')) ?? '';
    } catch {
      return '';
    }
  }

  function writeDraft(id: string | null, text: string) {
    if (text && drafts.get(id) === text) return;
    drafts.set(id, text);
    try {
      if (currentSessionId) {
        const key = draftSessionPrefix(currentSessionId) + (id ?? 'new');
        // 存储空间不足时保留内存中的编辑，并避免刷新恢复旧文本。
        sessionStorage.removeItem(key);
        if (text) sessionStorage.setItem(key, text);
      }
      if (!text) drafts.delete(id);
    } catch { /* 浏览器存储不可用时仍可在当前页面编辑。 */ }
  }

  function setSession(id?: string) {
    if (id !== currentSessionId) drafts.clear();
    currentSessionId = id;
    clearStoredDrafts(id);
  }

  // A deep link needs a successful history read before restoring its saved draft.
  function restore(id: string) {
    const draft = readDraft(id);
    if (draft) drafts.set(id, draft);
    return draft;
  }

  return {
    setSession, restore, write: writeDraft,
    visible: (id: string | null) => id === null ? readDraft(null) : drafts.get(id) ?? '',
    confirm(id: string, raw: string) {
      if (readDraft(id) === raw) writeDraft(id, '');
    },
  };
}

export type Drafts = ReturnType<typeof createDrafts>;
