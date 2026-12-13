import { AttachmentDrafts, selectionsKey } from './attachments';
import type { Client } from '../client';
import { $ } from '../dom';
import { errorCode, errorMessage } from '../errors';
import type { PendingSend } from '../types';
import type { Drafts } from './drafts';
import type { ModelPicker } from './models';
import { bindPrompt } from './prompt';
import type { Replies } from './replies';
import { makeId } from './request';
import { updateConversationUrl } from './route';
import { type ChatState, isGenerating } from './state';

export function bindComposer(
  client: Client, state: ChatState, models: ModelPicker, drafts: Drafts,
  actions: Pick<Replies, 'requestReply' | 'regenerateReply' | 'validateChatContext'> & {
    switchConversation(id: string | null, replace?: boolean): void;
  },
) {
  const { api, apiBase } = client;
  const { requestReply, regenerateReply, validateChatContext, switchConversation } = actions;
  const messagesElement = $('#messages');
  const prompt = $('#prompt');
  const defaultPlaceholder = prompt.placeholder;
  const maxPromptLength = 20_000;
  const sendButton = $('#send');
  const resizePrompt = bindPrompt(prompt, sendButton);
  const examples = $('#chat-examples');
  const dropZone = $('#chat-form .composer-box');
  const dropHint = $('#chat-drop-hint');
  const filePicker = $<HTMLInputElement>('#chat-file-picker');
  const addFilesButton = $<HTMLButtonElement>('#chat-add-files');
  const attachmentDrafts = new AttachmentDrafts($('#chat-attachments'), $('#chat-attachment-notice'), {
    upload: client.uploadAttachment,
    async extract(id, signal) {
      return (await api('/api/chat/attachments/extract', { id }, signal)).attachment;
    },
    async discard(id) { await api('/api/chat/attachments/discard', { id }); },
    url: id => `${apiBase}/api/chat/attachments/content?${new URLSearchParams({ id })}`,
  }, makeId, () => updateComposer());
  const status = $('#status');
  const toolbar = $('.composer-toolbar');
  const retryButton = $('#retry');
  const stopButton = $('#stop');

  let creatingConversation: { draftVersion: number } | null = null;
  let newDraftVersion = 0;
  let createError = '';

  function matchingPendingSend(id: string | null, text = prompt.value.trim()): PendingSend | undefined {
    if (!id) return undefined;
    const { send } = state.activity(id);
    return send && send.content === text && selectionsKey(send.attachments) === selectionsKey(attachmentDrafts.items(id))
      ? send : undefined;
  }

  function clearConfirmedSend(id: string, send: PendingSend) {
    const activity = state.activity(id);
    if (activity.send === send) activity.send = undefined;
    attachmentDrafts.confirmed(id, send.attachments);
    drafts.confirm(id, send.raw);
    if (state.activeId === id && prompt.value === send.raw) {
      prompt.value = '';
      resizePrompt();
    }
  }

  function updateComposer() {
    const conversation = state.current();
    const creating = state.activeId === null && creatingConversation !== null;
    const loading = state.conversationLoad !== null;
    const { flight, loadError: detailError, failure, notice, selecting = false } = state.activity(state.activeId);
    const unloaded = state.activeId !== null && !conversation?.loaded;
    const waiting = Boolean(flight);
    const thinking = flight?.reasoning.trim() && !flight.text.trim();
    const saving = Boolean(flight && !flight.assistantId && !flight.regenerate && !flight.continueId);
    const unanswered = conversation?.messages.at(-1)?.role === 'user';
    const remote = isGenerating(conversation);
    const activeUnsent = matchingPendingSend(state.activeId);
    const uncertainSend = activeUnsent?.rejected ? undefined : activeUnsent;
    const activeReplyAction = !activeUnsent && conversation ? state.matchingAction(conversation) : undefined;
    const verifying = Boolean(flight?.verifying);
    const promptTooLong = prompt.value.length > maxPromptLength;
    prompt.setAttribute('aria-invalid', String(promptTooLong));
    prompt.disabled = !client.session || loading || unloaded || creating || (waiting && !verifying) || remote || selecting || Boolean(unanswered);
    prompt.placeholder = loading || unloaded ? '等待对话加载' : thinking ? '正在思考…' : creating ? '正在创建对话…' : saving ? '正在发送…' : waiting ? '正在等待回复…' : unanswered ? '重试上一条消息，或新建对话' : defaultPlaceholder;
    const chosen = models.selectedModel();
    const supportsImages = chosen?.supports_image_input === true;
    const hasFiles = attachmentDrafts.hasFiles(state.activeId);
    examples.hidden = state.activeId !== null || prompt.disabled || hasFiles || Boolean(prompt.value);
    addFilesButton.disabled = prompt.disabled || waiting || Boolean(uncertainSend);
    if (addFilesButton.disabled) dropHint.hidden = true;
    attachmentDrafts.render(state.activeId, supportsImages, addFilesButton.disabled);
    sendButton.hidden = waiting;
    stopButton.hidden = !waiting;
    stopButton.disabled = Boolean(flight?.stopped || flight?.finished);
    const replyAction = Boolean(flight?.regenerate || flight?.continueId);
    const stopLabel = verifying ? (replyAction ? '取消生成' : '取消发送') : '停止生成';
    stopButton.title = stopLabel;
    stopButton.setAttribute('aria-label', stopLabel);
    sendButton.disabled = waiting || prompt.disabled || promptTooLong || (!prompt.value.trim() && !hasFiles) ||
      !chosen || !attachmentDrafts.ready(state.activeId, supportsImages) || Boolean(uncertainSend);
    models.disable(loading || unloaded || creating || selecting);
    messagesElement.setAttribute('aria-busy', String(waiting || remote || loading || (unloaded && !detailError)));
    const canRetryCreate = state.activeId === null && Boolean(createError && (prompt.value.trim() || hasFiles));
    const canRetryLoad = Boolean(detailError);
    const canRetrySaved = !activeUnsent && (unanswered || (failure !== undefined && Boolean(conversation?.messages.at(-1))));
    const canResendDraft = activeUnsent?.rejected && chosen && !remote;
    const canRetrySend = !remote && (uncertainSend || canResendDraft || activeReplyAction || canRetryCreate || canRetrySaved);
    retryButton.hidden = loading || creating || waiting || selecting || !(canRetryLoad || canRetrySend);
    const originalRequest = canRetrySend ? uncertainSend ?? activeReplyAction : undefined;
    const retryModel = originalRequest && 'model' in originalRequest ? originalRequest.model : undefined;
    retryButton.textContent = originalRequest ? '重试原请求' : canRetryLoad && !canResendDraft ? '刷新对话' : '重试';
    retryButton.title = retryModel ? `使用原请求重试（${retryModel.provider} / ${retryModel.model}）` : '';
    const lengthError = promptTooLong ? `消息最多可输入 ${maxPromptLength.toLocaleString('en-US')} 个字符，请缩短内容后发送。` : '';
    const error = lengthError || state.formError || activeUnsent?.error || activeReplyAction?.error || failure
      || (state.activeId === null ? createError : detailError) || models.error || state.historyError;
    status.classList.toggle('error', Boolean(error));
    status.textContent = error || notice || (loading || unloaded ? '正在加载对话…' : '')
      || (remote && !waiting ? '回复仍在生成，历史会自动更新。' : '')
      || (flight?.stopped || flight?.finished ? '正在更新对话…' : '')
      || (verifying ? (replyAction ? '人机验证通过后生成。' : '人机验证通过后发送。') : '')
      || (creating ? '正在创建对话…' : thinking ? '正在思考，可以随时停止。' : saving ? '正在发送消息…' : waiting ? '正在生成，可以随时停止。' : '')
      || (unanswered && !waiting ? '上一条消息还未收到回复，可以重试。' : '');
    toolbar.hidden = !status.textContent && retryButton.hidden;
  }

  addFilesButton.addEventListener('click', () => filePicker.click());
  filePicker.addEventListener('change', () => {
    if (!addFilesButton.disabled && filePicker.files?.length) attachmentDrafts.add(state.activeId, filePicker.files);
    filePicker.value = '';
  });

  function showFileDrop(event: DragEvent) {
    if (!event.dataTransfer?.types.includes('Files')) return;
    event.preventDefault();
    event.dataTransfer.dropEffect = addFilesButton.disabled ? 'none' : 'copy';
    dropHint.hidden = addFilesButton.disabled;
  }

  dropZone.addEventListener('dragenter', showFileDrop);
  dropZone.addEventListener('dragover', showFileDrop);
  dropZone.addEventListener('dragleave', (event) => {
    if (event.relatedTarget instanceof Node && dropZone.contains(event.relatedTarget)) return;
    dropHint.hidden = true;
  });
  dropZone.addEventListener('drop', (event) => {
    dropHint.hidden = true;
    const transfer = event.dataTransfer;
    if (!transfer?.types.includes('Files')) return;
    event.preventDefault();
    if (!addFilesButton.disabled && transfer.files.length) attachmentDrafts.add(state.activeId, transfer.files);
  });

  $('#chat-form').addEventListener('paste', (event) => {
    const clipboard = event.clipboardData;
    if (addFilesButton.disabled || !clipboard) return;
    const files = clipboard.files.length ? Array.from(clipboard.files) :
      Array.from(clipboard.items, item => item.getAsFile()).filter((file): file is File => file !== null);
    const images = files.filter(file => file.type.startsWith('image/') || (!file.type && /\.(png|jpe?g)$/i.test(file.name)))
      .map(file => file.name ? file : new File([file], '剪贴板图片', { type: file.type }));
    if (!images.length) return;
    if (!clipboard.getData('text/plain')) event.preventDefault();
    attachmentDrafts.add(state.activeId, images);
  });

  $('#chat-form').addEventListener('submit', async (event) => {
    event.preventDefault();
    const raw = prompt.value;
    const text = raw.trim();
    let conversation = state.current();
    const existing = matchingPendingSend(conversation?.id ?? null, text);
    const model = models.selectedModel(conversation);
    const attachments = attachmentDrafts.items(state.activeId);
    if ((!text && !attachments.length) || !attachmentDrafts.ready(state.activeId, model?.supports_image_input === true) ||
      raw.length > maxPromptLength || prompt.disabled || !model || (existing && !existing.rejected) || (conversation && state.busy(conversation))
      || (!conversation && (state.activeId !== null || creatingConversation))) return;
    if (!validateChatContext([...(conversation?.messages || []), { role: 'user', content: text }])) return;
    const reasoningEffort = models.selectedReasoningEffort(model, conversation);
    const epoch = client.epoch;
    if (!conversation) {
      const creation = { draftVersion: newDraftVersion };
      creatingConversation = creation;
      state.formError = '';
      createError = '';
      updateComposer();
      try {
        const title = Array.from((text || attachments[0]?.name || '附件').replace(/\s+/g, ' ')).slice(0, 28).join('');
        const data = await api('/api/conversations', { title });
        if (epoch !== client.epoch || !client.session) return;
        conversation = {
          ...data.conversation, messages: [], loaded: true,
          provider: model.provider, model: model.model, reasoningEffort, modelManual: true,
        };
      } catch (error) {
        if (epoch === client.epoch && creation.draftVersion === newDraftVersion && errorCode(error) !== 'session_changed') {
          createError = error instanceof TypeError ? '连接失败，请确认后端服务可用。' : errorMessage(error);
        }
        return;
      } finally {
        if (creatingConversation === creation) {
          creatingConversation = null;
          updateComposer();
        }
      }
      state.conversations.unshift(conversation);
      attachmentDrafts.moveToConversation(conversation.id, attachments);
      if (creation.draftVersion === newDraftVersion) {
        models.resetChoice();
        drafts.write(null, '');
        if (state.activeId === null) {
          state.activeId = conversation.id;
          updateConversationUrl(state.activeId);
        }
      }
    }
    const send: PendingSend = {
      content: text, raw, model, reasoningEffort, requestId: makeId(), error: '',
      attachments: attachments.length ? attachments : undefined,
      parentId: conversation.messages.at(-1)?.id ?? conversation.current_message_id,
    };
    drafts.write(conversation.id, raw);
    requestReply(conversation, send);
  });

  prompt.addEventListener('input', () => {
    state.formError = '';
    if (state.activeId === null) createError = '';
    drafts.write(state.activeId, prompt.value);
    resizePrompt();
    updateComposer();
  });
  retryButton.addEventListener('click', () => {
    const conversation = state.current();
    if (state.activeId !== null && !conversation?.loaded && state.activity(state.activeId).loadError) {
      void switchConversation(state.activeId, true);
      return;
    }
    if (state.activeId === null || !conversation) {
      if (state.activeId === null && createError && (prompt.value.trim() || attachmentDrafts.hasFiles(null))) $('#chat-form').requestSubmit();
      return;
    }
    if (!state.busy(conversation)) {
      const unsent = matchingPendingSend(conversation.id);
      if (unsent) {
        if (unsent.rejected) {
          $('#chat-form').requestSubmit();
          return;
        }
        unsent.raw = prompt.value;
        drafts.write(conversation.id, prompt.value);
        void requestReply(conversation, unsent, true);
        return;
      }
      const action = state.matchingAction(conversation);
      if (action) {
        void requestReply(conversation, action, true);
        return;
      }
    }
    if (state.activity(conversation.id).loadError) {
      void switchConversation(conversation.id, true);
      return;
    }
    void regenerateReply(conversation);
  });

  function newConversation() {
    ++newDraftVersion;
    attachmentDrafts.clear(null);
    drafts.write(null, '');
    createError = '';
    models.resetChoice();
    if (state.activeId === null) prompt.value = '';
    switchConversation(null);
  }

  $('#new-chat').addEventListener('click', newConversation);

  $('#brand').addEventListener('click', (event) => { event.preventDefault(); newConversation(); });

  function clear() {
    dropHint.hidden = true;
    attachmentDrafts.clearAll();
    creatingConversation = null;
    createError = '';
    prompt.value = '';
  }

  return { clear, attachmentDrafts, clearConfirmedSend, resize: resizePrompt, render: updateComposer };
}
