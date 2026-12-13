import type { Client } from '../client';
import { $, icon, syncChildren } from '../dom';
import { errorMessage } from '../errors';
import type { Conversation } from '../types';
import type { HistoryPages } from './history-pages';
import type { ChatState } from './state';

export function bindConversationList(client: Client, state: ChatState, pages: HistoryPages, actions: {
  render(): void;
  updateComposer(): void;
  refreshRecentOrder(): void;
  switchConversation(id: string): void;
  forgetConversation(id: string): void;
}) {
  const { api } = client;
  const { render, updateComposer, refreshRecentOrder, switchConversation, forgetConversation } = actions;
  const list = $('#conversation-list');
  const section = $('.history-section');
  const empty = $('#history-empty');
  const more = $<HTMLButtonElement>('#more-history');
  const searchToggle = $('#search-history');
  const search = $<HTMLInputElement>('#history-search');
  let recentScroll = 0;

  function applySearch() {
    const query = search.value.trim();
    if (pages.current.query === query) return;
    if (!pages.current.query) recentScroll = section.scrollTop;
    pages.setQuery(query, renamingTarget?.id);
    section.scrollTop = query ? 0 : recentScroll;
  }

  function setSearch(open: boolean) {
    search.hidden = !open;
    searchToggle.setAttribute('aria-expanded', String(open));
    if (!open) {
      search.value = '';
      applySearch();
    }
  }

  searchToggle.addEventListener('click', () => {
    setSearch(Boolean(search.hidden));
    if (!search.hidden) search.focus();
  });
  more.addEventListener('click', pages.more);
  search.addEventListener('input', event => {
    if (!(event instanceof InputEvent && event.isComposing)) applySearch();
  });
  search.addEventListener('compositionend', applySearch);
  search.addEventListener('keydown', event => {
    if (event.key !== 'Escape' || event.isComposing) return;
    event.stopPropagation();
    event.preventDefault();
    setSearch(false);
    searchToggle.focus();
  });

  const touchInput = window.matchMedia('(pointer: coarse)');
  const deleteDialog = $<HTMLDialogElement>('#delete-conversation-dialog');

  const renameForm = $<HTMLFormElement>('#rename-form');
  const renameInput = $<HTMLInputElement>('#rename-input');
  const conversationTitleEl = $('#conversation-title');
  const titleEncoder = new TextEncoder();

  const sidebarRenameForm = document.createElement('form');
  sidebarRenameForm.className = 'sidebar-rename-form';
  const sidebarRenameInput = document.createElement('input');
  sidebarRenameInput.className = 'sidebar-rename-input';
  sidebarRenameInput.name = 'title';
  sidebarRenameInput.type = 'text';
  sidebarRenameInput.maxLength = 256;
  sidebarRenameInput.autocomplete = 'off';
  sidebarRenameInput.setAttribute('aria-label', '对话标题');
  sidebarRenameForm.append(sidebarRenameInput);

  type RenameSource = 'topbar' | 'sidebar';
  interface RenameState {
    id: string;
    source: RenameSource;
  }
  let renamingTarget: RenameState | null = null;
  let renameSaving = false;

  const sidebarRowViews = new WeakMap<Conversation, {
    row: HTMLDivElement;
    link: HTMLButtonElement;
    actions: HTMLDivElement;
    renameButton: HTMLButtonElement;
    removeButton: HTMLButtonElement;
  }>();

  function renameEditorControls(source: RenameSource) {
    return source === 'topbar'
      ? { form: renameForm, input: renameInput }
      : { form: sidebarRenameForm, input: sidebarRenameInput };
  }

  function syncRenameUi(conversation = state.current()) {
    const renamable = Boolean(conversation?.loaded);
    const topbarEditing = Boolean(renamable && renamingTarget?.source === 'topbar' && renamingTarget.id === conversation!.id);
    conversationTitleEl.hidden = topbarEditing;
    conversationTitleEl.dataset.renamable = String(renamable);
    conversationTitleEl.title = renamable ? '双击重命名对话' : '';
    renameForm.hidden = !topbarEditing;
    for (const controls of [renameEditorControls('topbar'), renameEditorControls('sidebar')]) {
      controls.input.disabled = renameSaving;
    }
  }

  function startRename(target: Conversation | undefined, source: RenameSource) {
    if (!target || renameSaving) return;
    if (source === 'topbar' && !target.loaded) return;
    renamingTarget = { id: target.id, source };
    const { input } = renameEditorControls(source);
    input.value = target.title;
    state.formError = '';
    render();
    input.focus({ preventScroll: true });
    input.select();
  }

  function cancelRename(restoreFocus = false) {
    if (!renamingTarget || renameSaving) return;
    const previous = renamingTarget;
    renamingTarget = null;
    state.formError = '';
    render();
    if (restoreFocus && previous.source === 'sidebar') {
      const conversation = state.conversations.find((item) => item.id === previous.id);
      const view = conversation ? sidebarRowViews.get(conversation) : undefined;
      view?.renameButton.focus({ preventScroll: true });
    }
  }

  async function submitRename(source: RenameSource, trigger: 'submit' | 'blur' = 'submit') {
    if (renameSaving || renamingTarget?.source !== source) return;
    const target = state.conversations.find((item) => item.id === renamingTarget!.id);
    if (!target) {
      cancelRename(false);
      return;
    }
    const { form, input } = renameEditorControls(source);
    const title = input.value.trim();
    if (!title) {
      if (trigger === 'blur') {
        cancelRename(false);
        return;
      }
      state.formError = '请输入对话标题。';
      updateComposer();
      input.focus({ preventScroll: true });
      return;
    }
    if (titleEncoder.encode(title).byteLength > 256) {
      state.formError = '对话标题须为 1–256 字节。';
      updateComposer();
      input.focus({ preventScroll: true });
      return;
    }
    if (title === target.title) {
      cancelRename(trigger === 'submit' && source === 'sidebar');
      return;
    }
    const epoch = client.epoch;
    renameSaving = true;
    state.formError = '';
    syncRenameUi();
    updateComposer();
    try {
      await api('/api/conversation/rename', { conversation_id: target.id, title });
      if (epoch !== client.epoch || !state.conversations.includes(target)) return;
      target.title = title;
      pages.markRecent(target);
      if (renamingTarget?.id === target.id && renamingTarget.source === source) {
        renamingTarget = null;
      }
      if (pages.current.query) pages.setQuery(pages.current.query);
      render();
      void refreshRecentOrder();
      if (trigger === 'submit' && source === 'sidebar') {
        sidebarRowViews.get(target)?.renameButton.focus({ preventScroll: true });
      }
    } catch (error) {
      if (epoch !== client.epoch || !state.conversations.includes(target)) return;
      state.formError = errorMessage(error);
      updateComposer();
    } finally {
      renameSaving = false;
      if (epoch === client.epoch) {
        syncRenameUi(state.current());
        if (renamingTarget?.source === source && !form.hidden && form.isConnected) {
          input.focus({ preventScroll: true });
          input.select();
        }
      }
    }
  }

  conversationTitleEl.addEventListener('dblclick', () => startRename(state.current(), 'topbar'));
  renameForm.addEventListener('submit', (event) => { event.preventDefault(); void submitRename('topbar', 'submit'); });
  sidebarRenameForm.addEventListener('submit', (event) => { event.preventDefault(); void submitRename('sidebar', 'submit'); });
  renameInput.addEventListener('blur', () => { void submitRename('topbar', 'blur'); });
  sidebarRenameInput.addEventListener('blur', () => { void submitRename('sidebar', 'blur'); });

  function confirmTouchDeletion(title: string): Promise<boolean> {
    if (deleteDialog.open) return Promise.resolve(false);
    $('#delete-conversation-name').textContent = `「${title}」将被删除。`;
    deleteDialog.returnValue = '';
    deleteDialog.showModal();
    return new Promise((resolve) => {
      deleteDialog.addEventListener('close', () => resolve(deleteDialog.returnValue === 'delete'), { once: true });
    });
  }

  function renderList() {
    state.conversations.sort((left, right) =>
      right.updated_at - left.updated_at || right.id.length - left.id.length || right.id.localeCompare(left.id));
    const rows: HTMLElement[] = [];
    for (const conversation of state.conversations) {
      if (!pages.includes(conversation)) continue;
      let view = sidebarRowViews.get(conversation);
      if (!view) {
        const row = document.createElement('div');
        const link = document.createElement('button');
        link.className = 'conversation-link';
        link.addEventListener('click', () => switchConversation(conversation.id));
        const actions = document.createElement('div');
        actions.className = 'conversation-actions';
        const renameButton = document.createElement('button');
        renameButton.type = 'button';
        renameButton.className = 'icon-button rename-conversation-item';
        renameButton.title = '重命名';
        renameButton.append(icon('edit'));
        renameButton.addEventListener('click', () => startRename(conversation, 'sidebar'));
        const removeButton = document.createElement('button');
        removeButton.type = 'button';
        removeButton.className = 'icon-button delete-conversation';
        removeButton.title = '删除对话';
        removeButton.append(icon('trash'));
        removeButton.addEventListener('click', async (event) => {
          const epoch = client.epoch;
          const touchClick = event instanceof PointerEvent && event.pointerType === 'touch';
          if ((touchClick || touchInput.matches) && !(await confirmTouchDeletion(conversation.title))) return;
          if (epoch !== client.epoch || !state.conversations.includes(conversation)) return;
          removeButton.disabled = true;
          try {
            await api('/api/conversation/delete', { conversation_id: conversation.id });
            forgetConversation(conversation.id);
          } catch (error) {
            if (epoch === client.epoch) {
              state.formError = errorMessage(error);
              updateComposer();
            }
          } finally {
            removeButton.disabled = false;
          }
        });
        actions.append(renameButton, removeButton);
        view = { row, link, actions, renameButton, removeButton };
        sidebarRowViews.set(conversation, view);
      }
      view.row.className = `conversation-item${conversation.id === state.activeId ? ' active' : ''}`;
      view.link.textContent = conversation.title;
      view.link.title = conversation.title;
      if (conversation.id === state.activeId) view.link.setAttribute('aria-current', 'page');
      else view.link.removeAttribute('aria-current');
      view.renameButton.setAttribute('aria-label', `重命名对话：${conversation.title}`);
      view.removeButton.setAttribute('aria-label', `删除对话：${conversation.title}`);
      const editingRow = renamingTarget?.source === 'sidebar' && renamingTarget.id === conversation.id;
      syncChildren(view.row, editingRow ? [sidebarRenameForm] : [view.link, view.actions]);
      rows.push(view.row);
    }
    syncChildren(list, rows);
    const { query, canLoadMore, loading, error } = pages.current;
    list.setAttribute('aria-busy', String(loading));
    empty.hidden = rows.length > 0 && !error;
    empty.textContent = error || (loading ? (query ? '正在搜索…' : '正在加载…')
      : (query ? '没有匹配的对话' : '还没有对话'));
    more.hidden = !canLoadMore;
    more.disabled = loading;
    more.textContent = error ? '重试' : loading ? '正在加载…' : '加载更多';
  }

  function renderTitle() {
    const conversation = state.current();
    const title = conversation?.title || (state.activeId === null ? '新对话' : '对话');
    if (renamingTarget && !state.conversations.some((item) => item.id === renamingTarget!.id)) {
      renamingTarget = null;
    }
    if (renamingTarget?.source === 'topbar' && renamingTarget.id !== conversation?.id) {
      renamingTarget = null;
    }
    conversationTitleEl.textContent = title;
    syncRenameUi(conversation);
    return title;
  }

  function clear() {
    setSearch(false);
    if (deleteDialog.open) deleteDialog.close();
    renamingTarget = null;
    renameSaving = false;
  }

  return {
    clear, renderTitle, renderList,
    dismiss: () => { renamingTarget = null; },
    cancel() {
      if (!renamingTarget) return false;
      cancelRename(true);
      return true;
    },
  };
}
