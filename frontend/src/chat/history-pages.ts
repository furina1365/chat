import type { Client } from '../client';
import { errorCode, errorMessage } from '../errors';
import type { Conversation, HistoryCursor } from '../types';
import type { ChatState } from './state';

class HistoryPage {
  next: HistoryCursor | null = null;
  loading = false;
  error = '';
  readonly invalid: boolean;
  readonly controller = new AbortController();
  readonly matches = new Set<string>();

  constructor(readonly query = '') {
    this.invalid = new TextEncoder().encode(query).byteLength > 256;
    if (this.invalid) this.error = '搜索词最多 256 字节，请缩短后重试。';
  }

  get canLoadMore() {
    return !this.invalid && Boolean(this.next || this.error);
  }
}

export function createHistoryPages(client: Client, state: ChatState, view: {
  render(): void;
  renderList(): void;
}) {
  let recent = new HistoryPage();
  let search: HistoryPage | undefined;
  let timer: ReturnType<typeof setTimeout> | undefined;
  // 共享已打开的对话和草稿，单独记录尚未翻到的搜索结果。
  const searchOnly = new WeakSet<Conversation>();

  async function load(page: HistoryPage) {
    if (!client.session) return;
    const { query, next } = page;
    const { signal } = page.controller;
    const params = new URLSearchParams();
    if (query) params.set('q', query);
    if (next) {
      params.set('before_updated_at', next.before_updated_at);
      params.set('before_id', next.before_id);
    }
    page.loading = true;
    page.error = '';
    view.renderList();
    let titleChanged = false;
    try {
      const data = await client.api(params.size ? `/api/conversations?${params}` : '/api/conversations', undefined, signal);
      if (signal.aborted) return;
      const existing = new Map(state.conversations.map(item => [item.id, item]));
      for (const item of data.items) {
        let conversation = existing.get(item.id);
        if (!conversation) {
          conversation = { ...item, loaded: false, messages: [] };
          state.conversations.push(conversation);
          existing.set(item.id, conversation);
          if (query) searchOnly.add(conversation);
        } else if (item.updated_at >= conversation.updated_at && item.title !== conversation.title) {
          // 其他窗口可能已改名。只同步标题和排序，保留本页的消息与生成状态。
          conversation.title = item.title;
          conversation.updated_at = item.updated_at;
          if (item.id === state.activeId) titleChanged = true;
          searchOnly.delete(conversation);
        }
        if (query) page.matches.add(item.id);
        else searchOnly.delete(conversation);
      }
      page.next = data.next;
    } catch (error) {
      if (signal.aborted || !client.session || errorCode(error) === 'session_changed') return;
      page.error = error instanceof TypeError ? '无法连接服务，请稍后重试。' : errorMessage(error);
    } finally {
      page.loading = false;
      if (!signal.aborted) {
        if (titleChanged) view.render();
        else view.renderList();
      }
    }
  }

  function setQuery(query: string, editingId?: string) {
    clearTimeout(timer);
    search?.controller.abort();
    if (search) {
      state.conversations = state.conversations.filter(item =>
        !searchOnly.has(item) || item.loaded || item.id === state.activeId || item.id === editingId);
    }
    search = query ? new HistoryPage(query) : undefined;
    if (search && !search.invalid) {
      const page = search;
      page.loading = true;
      timer = setTimeout(() => load(page), 180);
    }
    view.renderList();
  }

  return {
    get current() { return search ?? recent; },
    load: () => load(recent),
    more() {
      const page = search ?? recent;
      if (!page.loading && page.canLoadMore) void load(page);
    },
    setQuery,
    includes: (item: Conversation) => search ? search.matches.has(item.id) : !searchOnly.has(item),
    markRecent: (item: Conversation) => searchOnly.delete(item),
    clear() {
      clearTimeout(timer);
      search?.controller.abort();
      recent.controller.abort();
      search = undefined;
      recent = new HistoryPage();
    },
  };
}

export type HistoryPages = ReturnType<typeof createHistoryPages>;
