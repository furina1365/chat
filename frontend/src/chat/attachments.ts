import type { Attachment, AttachmentMode, AttachmentSelection, MessageAttachment } from '../types';

type DraftId = string | null;
interface Entry {
  requestId: string;
  file?: File;
  item?: Attachment;
  mode?: AttachmentMode;
  reference?: boolean;
  preview?: string;
  operation?: 'upload' | 'extract';
  controller?: AbortController;
  error?: string;
}

interface Transport {
  upload(file: File, requestId: string, signal: AbortSignal): Promise<Attachment>;
  extract(id: string, signal: AbortSignal): Promise<Attachment>;
  discard(id: string): Promise<void>;
  url(id: string): string;
}

const maxFiles = 4;
const maxFileBytes = 5 * 1024 * 1024;
const maxImageBytes = 12 * 1024 * 1024;

function isImage(type: string) { return type === 'image/png' || type === 'image/jpeg'; }

function attachmentName(name: string) {
  const title = document.createElement('span');
  title.className = 'chat-attachment-name';
  title.title = name;
  title.textContent = name;
  return title;
}

function imageSummary(name: string, preview: string, showsRecognizedText = false) {
  const thumbnail = document.createElement('summary');
  thumbnail.className = 'attachment-thumbnail';
  thumbnail.title = name;
  thumbnail.setAttribute('aria-label', showsRecognizedText ? `附件详情 ${name}，识别文字` : `附件详情 ${name}`);
  const image = document.createElement('img');
  image.src = preview;
  image.alt = '';
  thumbnail.append(image);
  if (showsRecognizedText) {
    const badge = document.createElement('span');
    badge.className = 'chat-draft-mode';
    badge.textContent = '识别文字';
    thumbnail.append(badge);
  }
  return thumbnail;
}

function button(label: string, action: () => void, disabled = false) {
  const control = document.createElement('button');
  control.type = 'button';
  control.textContent = label;
  control.disabled = disabled;
  control.addEventListener('click', action);
  return control;
}

export function selectionsKey(files: readonly AttachmentSelection[] = []) {
  return files.map(({ id, mode }) => `${id}:${mode}`).join(',');
}

export class AttachmentDrafts {
  private readonly byConversation = new Map<DraftId, Entry[]>();
  private readonly notices = new Map<DraftId, string>();
  private revision = 0;
  private lastRender = '';

  constructor(
    private readonly list: HTMLElement,
    private readonly notice: HTMLElement,
    private readonly transport: Transport,
    private readonly makeId: () => string,
    private readonly redraw: () => void,
  ) {}

  private entries(id: DraftId) { return this.byConversation.get(id) ?? []; }

  private changed() {
    this.revision += 1;
    this.redraw();
  }

  private release(entry: Entry) {
    entry.controller?.abort();
    if (entry.preview) URL.revokeObjectURL(entry.preview);
  }

  clear(id: DraftId) {
    this.entries(id).forEach(entry => this.release(entry));
    this.byConversation.delete(id);
    this.notices.delete(id);
    this.revision += 1;
  }

  clearAll() {
    for (const id of this.byConversation.keys()) this.clear(id);
    this.notices.clear();
    this.revision += 1;
  }

  moveToConversation(id: string, files: readonly MessageAttachment[]) {
    if (!files.length) return;
    const entries = this.entries(null);
    const moving = new Set(files.map(file => file.id));
    this.byConversation.set(id, files.map(file => entries.find(entry => entry.item?.id === file.id) ??
      { requestId: file.id, item: file, mode: file.mode }));
    this.byConversation.set(null, entries.filter(entry => !entry.item || !moving.has(entry.item.id)));
    this.notices.delete(null);
    this.revision += 1;
  }

  confirmed(id: string, files: readonly MessageAttachment[] = []) {
    if (!files.length) return;
    const sent = new Set(files.map(file => file.id));
    const entries = this.entries(id);
    for (const entry of entries) {
      if (entry.item && sent.has(entry.item.id)) this.release(entry);
    }
    this.byConversation.set(id, entries.filter(entry => !entry.item || !sent.has(entry.item.id)));
    this.notices.delete(id);
    this.revision += 1;
  }

  items(id: DraftId): MessageAttachment[] {
    return this.entries(id).flatMap(entry => entry.item && entry.mode ? [{ ...entry.item, mode: entry.mode }] : []);
  }

  hasFiles(id: DraftId) { return this.entries(id).length > 0; }

  private issue(entry: Entry, supported: boolean) {
    if (entry.operation === 'upload') return '正在上传…';
    if (entry.operation === 'extract') return '正在提取文字…';
    if (entry.error) return entry.error;
    if (!entry.mode) return '请先提取文字。';
    if (entry.mode === 'image' && !supported) return '当前模型仅支持文字。';
    return '';
  }

  ready(id: DraftId, supported: boolean) {
    const entries = this.entries(id);
    return entries.every(entry => !this.issue(entry, supported)) &&
      entries.reduce((total, entry) => total + (entry.mode === 'image' ? entry.item?.size ?? 0 : 0), 0) <= maxImageBytes;
  }

  add(id: DraftId, files: Iterable<File>) {
    const entries = [...this.entries(id)];
    this.notices.delete(id);
    for (const file of files) {
      if (entries.length >= maxFiles) {
        this.notices.set(id, '每条消息最多添加四个附件。');
        break;
      }
      const entry: Entry = { file, requestId: this.makeId() };
      if (file.size > maxFileBytes) entry.error = '单个附件最多 5 MiB。';
      else if (isImage(file.type)) entry.preview = URL.createObjectURL(file);
      entries.push(entry);
      if (!entry.error) void this.upload(entry);
    }
    this.byConversation.set(id, entries);
    this.changed();
  }

  reference(id: string, file: MessageAttachment) {
    const entries = this.entries(id);
    if (entries.some(entry => entry.item?.id === file.id)) return;
    if (entries.length >= maxFiles) {
      this.notices.set(id, '每条消息最多添加四个附件。');
    } else {
      this.byConversation.set(id, [...entries, { requestId: file.id, item: file, mode: file.mode, reference: true }]);
      this.notices.delete(id);
    }
    this.changed();
  }

  private async perform(entry: Entry, operation: 'upload' | 'extract',
                        call: (signal: AbortSignal) => Promise<Attachment>) {
    const controller = new AbortController();
    entry.controller = controller;
    entry.operation = operation;
    entry.error = undefined;
    this.changed();
    try {
      const item = await call(controller.signal);
      if (controller.signal.aborted) return;
      entry.item = item;
      entry.mode = item.text_available ? 'text' : isImage(item.mime_type) ? 'image' : undefined;
    } catch (error) {
      if (!controller.signal.aborted) entry.error = error instanceof TypeError ? '连接失败，请重试。' :
        error instanceof Error ? error.message : '处理附件失败，请重试。';
    } finally {
      if (!controller.signal.aborted) {
        entry.operation = undefined;
        entry.controller = undefined;
        this.changed();
      }
    }
  }

  private upload(entry: Entry) {
    const file = entry.file;
    if (file) return this.perform(entry, 'upload', signal => this.transport.upload(file, entry.requestId, signal));
  }

  private remove(id: DraftId, entry: Entry) {
    this.release(entry);
    this.byConversation.set(id, this.entries(id).filter(item => item !== entry));
    this.notices.delete(id);
    this.changed();
    if (entry.item && !entry.reference) {
      void this.transport.discard(entry.item.id).catch(() => {}); // Draft expiry also handles interrupted requests.
    }
  }

  private draftRow(id: DraftId, entry: Entry, supported: boolean, disabled: boolean) {
    const { item } = entry;
    const name = item?.name ?? entry.file?.name ?? '附件';
    const preview = entry.preview ?? (item && isImage(item.mime_type) ? this.transport.url(item.id) : undefined);
    const issue = this.issue(entry, supported);
    const actions = document.createElement('div');
    actions.className = 'attachment-actions';
    if (!entry.operation) {
      if (item && (entry.mode !== 'text' || entry.error)) {
        actions.append(button(item.text_available ? '使用文字' : '提取文字', () => {
          if (item.text_available) { entry.mode = 'text'; entry.error = undefined; this.changed(); }
          else void this.perform(entry, 'extract', signal => this.transport.extract(item.id, signal));
        }, disabled));
      }
      if (item && isImage(item.mime_type) && supported && (entry.mode !== 'image' || entry.error)) {
        actions.append(button('使用原图', () => { entry.mode = 'image'; entry.error = undefined; this.changed(); }, disabled));
      }
      if (!item && entry.error && entry.file && entry.file.size <= maxFileBytes)
        actions.append(button('重试', () => void this.upload(entry), disabled));
    }

    const row = document.createElement('li');
    row.className = preview ? 'chat-draft chat-draft-image' : 'chat-draft';
    const filename = attachmentName(name);
    const remove = button('', () => this.remove(id, entry), disabled);
    remove.className = 'icon-button chat-draft-remove';
    remove.title = '移除附件';
    remove.setAttribute('aria-label', `移除 ${name}`);
    remove.innerHTML = '<svg aria-hidden="true"><use href="#icon-close" /></svg>';
    const tile = document.createElement('div');
    tile.className = 'chat-draft-tile';
    row.append(tile);

    if (preview) {
      const details = document.createElement('details');
      const thumbnail = imageSummary(name, preview, !issue && entry.mode === 'text');
      const info = document.createElement('div');
      info.className = 'attachment-info';
      info.append(filename);
      if (!issue && actions.childElementCount) info.append(actions);
      details.append(thumbnail, info);
      tile.append(details);
    } else {
      const file = document.createElement('div');
      file.className = 'attachment-file chat-draft-file';
      file.innerHTML = '<svg aria-hidden="true"><use href="#icon-file" /></svg>';
      file.append(filename);
      tile.append(file);
    }
    tile.append(remove);

    if (issue) {
      const feedback = document.createElement('div');
      feedback.className = 'chat-draft-feedback';
      const state = document.createElement('span');
      state.className = 'chat-attachment-state';
      state.classList.toggle('is-error', Boolean(entry.error));
      state.textContent = issue;
      feedback.append(state);
      if (actions.childElementCount) feedback.append(actions);
      row.append(feedback);
    }
    return row;
  }

  render(id: DraftId, supported: boolean, disabled: boolean) {
    const key = JSON.stringify([id, supported, disabled, this.revision]);
    if (key === this.lastRender) return;
    this.lastRender = key;
    const entries = this.entries(id);
    const rows = entries.map(entry => this.draftRow(id, entry, supported, disabled));
    this.list.replaceChildren(...rows);
    this.list.hidden = rows.length === 0;
    const imageBytes = entries.reduce((total, entry) => total + (entry.mode === 'image' ? entry.item?.size ?? 0 : 0), 0);
    const message = imageBytes > maxImageBytes ? '这条消息的图片合计超过 12 MiB，请分开发送。' : this.notices.get(id) ?? '';
    this.notice.textContent = message;
    this.notice.hidden = !message;
  }

  messageCards(files: readonly MessageAttachment[], reference: (file: MessageAttachment) => void) {
    const list = document.createElement('ul');
    list.className = 'message-attachments';
    list.setAttribute('aria-label', '已发送的附件');
    for (const file of files) {
      const url = this.transport.url(file.id);
      const image = isImage(file.mime_type);
      const row = document.createElement('li');
      row.className = image ? 'message-attachment message-attachment-image' : 'message-attachment';
      const details = document.createElement('details');
      const summary = image ? imageSummary(file.name, url) : document.createElement('summary');
      if (!image) {
        summary.className = 'attachment-file';
        summary.innerHTML = '<svg aria-hidden="true"><use href="#icon-file" /></svg>';
        summary.append(attachmentName(file.name));
      }
      const info = document.createElement('div');
      info.className = 'attachment-info';
      const link = document.createElement('a');
      link.className = 'chat-attachment-name';
      link.href = url;
      link.target = '_blank';
      link.rel = 'noopener';
      link.textContent = image ? file.name : '打开文件';
      info.append(link);
      if (image && file.mode === 'text') {
        const mode = document.createElement('span');
        mode.className = 'chat-attachment-state';
        mode.textContent = '按识别文字发送';
        info.append(mode);
      }
      const actions = document.createElement('div');
      actions.className = 'attachment-actions';
      const followup = button('追问', () => {
        details.open = false;
        reference(file);
      });
      followup.setAttribute('aria-label', `追问 ${file.name}`);
      actions.append(followup);
      info.append(actions);
      details.append(summary, info);
      row.append(details);
      list.append(row);
    }
    return list;
  }
}
