import type { ChatCredentialGate } from '../auth/credential';
import type { Client } from '../client';
import { $ } from '../dom';
import { bindComposer } from './composer';
import { createDrafts } from './drafts';
import { bindHistory } from './history';
import { createMessageRenderer } from './messages';
import { bindModels } from './models';
import { bindReplies } from './replies';
import { conversationIdFromUrl, updateConversationUrl } from './route';
import { bindConversationList } from './sidebar';
import { ChatState } from './state';
import { bindTranscript } from './transcript';

export function bindChat(client: Client, credential: ChatCredentialGate, shell: {
  showWorkspace(): void;
  libraryOpen(): boolean;
  refreshTokenUsage(): void;
}) {
  const prompt = $('#prompt');
  const workspace = $('#workspace');
  const state = new ChatState();
  const drafts = createDrafts();
  const models = bindModels(client, state, render, updateComposer);
  const composer = bindComposer(client, state, models, drafts, {
    switchConversation,
    requestReply: (...args) => replies.requestReply(...args),
    regenerateReply: conversation => replies.regenerateReply(conversation),
    validateChatContext: messages => replies.validateChatContext(messages),
  });
  const history = bindHistory(client, state, drafts, {
    render, renderReplyProgress, resizePrompt: composer.resize, refreshTokenUsage: shell.refreshTokenUsage,
    renderList: () => sidebar.renderList(),
  });
  const sidebar = bindConversationList(client, state, history.pages, {
    render, updateComposer, switchConversation, forgetConversation, refreshRecentOrder: history.refreshRecentOrder,
  });
  const messages = createMessageRenderer(state, composer.attachmentDrafts, {
    selectReply: history.selectReply,
    loadReasoning: history.loadReasoning,
    regenerateReply: conversation => replies.regenerateReply(conversation),
    continueReply: (conversation, message) => replies.continueReply(conversation, message),
  });
  const transcript = bindTranscript(state, messages, updateComposer);
  const replies = bindReplies(client, state, credential, history, models, transcript, {
    render, renderReplyProgress, updateComposer, renderList: sidebar.renderList,
    clearConfirmedSend: composer.clearConfirmedSend, refreshTokenUsage: shell.refreshTokenUsage,
  });

  function updateComposer() {
    composer.render();
  }

  function renderReplyProgress() {
    models.render();
    transcript.render();
    composer.render();
  }

  function render() {
    workspace.classList.toggle('empty', state.activeId === null);
    const title = sidebar.renderTitle();
    document.title = shell.libraryOpen() ? 'Chat · Library' : `Chat · ${title}`;
    sidebar.renderList();
    renderReplyProgress();
  }

  function forgetConversation(id: string, message = '') {
    composer.attachmentDrafts.clear(id);
    drafts.write(id, '');
    history.forget(id);
    transcript.forget(id);
    state.forget(id);
    if (state.activeId === id) {
      state.activeId = null;
      state.conversationLoad = null;
      updateConversationUrl(null, true);
      prompt.value = drafts.visible(null);
      state.formError = message;
    }
    render();
    composer.resize();
  }

  async function switchConversation(id: string | null, replace = false) {
    shell.showWorkspace();
    if (!state.activeId || state.current()?.loaded) drafts.write(state.activeId, prompt.value);
    if (state.activeId && state.activeId !== id && !state.activity(state.activeId).flight) transcript.forget(state.activeId);
    if (state.activeId !== id) sidebar.dismiss();
    state.activeId = id;
    const load = id && !state.activity(id).flight ? { id } : null;
    state.conversationLoad = load;
    state.formError = '';
    prompt.value = drafts.visible(id);
    updateConversationUrl(id, replace);
    const hadLoadedMessages = Boolean(state.current()?.messages.length);
    render();
    composer.resize();
    transcript.align(id);
    if (load) {
      const result = await history.loadDetail(load);
      if (state.conversationLoad !== load) return;
      if (result === 'missing') {
        forgetConversation(load.id, '对话不存在或已删除。');
        return;
      }
      state.conversationLoad = null;
      const follow = !hadLoadedMessages || transcript.nearEnd();
      render();
      if (follow) transcript.align(id);
    }
    if (!prompt.disabled && (document.activeElement === document.body || document.activeElement === prompt)) {
      prompt.focus({ preventScroll: true });
    }
  }

  async function enter() {
    const epoch = client.epoch;
    const initialId = conversationIdFromUrl();
    state.activeId = initialId;
    prompt.value = drafts.visible(initialId);
    render();
    composer.resize();
    await Promise.all([models.load(), history.pages.load().then(() => {
      if (epoch === client.epoch && initialId && state.activeId === initialId && !state.current()?.loaded && !state.conversationLoad) {
        return switchConversation(initialId, true);
      }
    })]);
  }

  function setSession(id?: string, draft = '') {
    drafts.setSession(id);
    if (draft.trim()) {
      drafts.write(null, draft);
      updateConversationUrl(null, true);
    }
    state.reset();
    history.clear();
    transcript.clear();
    sidebar.clear();
    composer.clear();
    models.clear();
    render();
  }

  window.addEventListener('resize', () => { models.close(); composer.resize(); });

  return {
    enter, setSession, render, resize: composer.resize,
    dismissRename: sidebar.dismiss, cancelRename: sidebar.cancel, closeModelMenu: models.close,
    followLocation: () => switchConversation(conversationIdFromUrl(), true),
  };
}
