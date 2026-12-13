import { $ } from '../dom';
import { failure, type LibraryClient, LibraryError, type LibrarySession, requestError, requireCurrent } from './client';
import { formatSize, itemIcon, libraryButton } from './display';
import { loadLibraryTools } from './tools';
import type { ItemKind, LibraryList } from './types';

interface Upload {
  kind: ItemKind;
  name: string;
  body: Blob;
  requestId: string;
}
type TransferPhase = 'uploading' | 'saving' | 'idle';
interface Transfer extends Upload {
  row: HTMLLIElement;
  progress: HTMLProgressElement;
  status: HTMLElement;
  cancel: HTMLButtonElement;
  retry: HTMLButtonElement;
  remove: HTMLButtonElement;
  phase: TransferPhase;
  request?: XMLHttpRequest;
}

export function bindUploads(client: LibraryClient, loadItems: () => void) {
  const { apiBase, reportError } = client;
  const page = $('#library-page');

  const status = $('#library-status');

  const files = $<HTMLInputElement>('#library-files');
  const transfersPanel = $('#library-transfers');
  const transfersList = $('#library-transfer-list');
  const dropzone = $('#library-dropzone');
  const textDialog = $<HTMLDialogElement>('#library-text-dialog');
  const textForm = $<HTMLFormElement>('#library-text-form');

  let limits: Pick<LibraryList, 'max_file_bytes' | 'max_text_bytes'> | undefined;

  let dragDepth = 0;

  let pdfOpening: object | undefined;
  let tools: Awaited<ReturnType<typeof loadLibraryTools>> | undefined;
  const transfers = new Set<Transfer>();

  function removeTransfer(transfer: Transfer) {
    const hadFocus = transfer.row.contains(document.activeElement);
    transfer.row.remove();
    transfers.delete(transfer);
    transfersPanel.hidden = transfers.size === 0;
    if (hadFocus && !page.hidden) $('#library-choose-files').focus({ preventScroll: true });
  }

  function updateTransfer(transfer: Transfer, phase: TransferPhase, message: string) {
    const focused = document.activeElement;
    const active = phase !== 'idle';
    transfer.phase = phase;
    transfer.progress.hidden = !active;
    transfer.cancel.hidden = phase !== 'uploading';
    transfer.retry.hidden = active;
    transfer.remove.hidden = active;
    transfer.status.textContent = message;
    if (!page.hidden && focused instanceof HTMLElement && focused.hidden && transfer.row.contains(focused)) {
      const target = phase === 'saving' ? transfer.status : active ? transfer.cancel : transfer.retry;
      target.focus({ preventScroll: true });
    }
  }

  function transferRequest(owner: LibrarySession, upload: Upload, request: XMLHttpRequest, progress?: (ratio: number) => void) {
    requireCurrent(owner);
    const { signal } = owner.controller;
    const abort = () => request.abort();
    return new Promise<void>((resolve, reject) => {
      const params = new URLSearchParams({ kind: upload.kind });
      if (upload.kind === 'file') params.set('name', upload.name);
      params.set('request_id', upload.requestId);
      request.open('POST', `${apiBase}/api/library/items?${params}`);
      request.withCredentials = true;
      request.responseType = 'json';
      request.setRequestHeader('Content-Type', 'application/octet-stream');
      request.setRequestHeader('X-Chat-Request', '1');
      request.setRequestHeader('X-Chat-Session', owner.id);
      if (progress) {
        request.upload.addEventListener('progress', (event) => {
          if (event.lengthComputable) progress(event.total ? event.loaded / event.total : 1);
        });
        request.upload.addEventListener('load', () => progress(1));
      }
      request.addEventListener('load', () => {
        if (request.status === 201) resolve();
        else reject(requestError(request.status, request.response));
      });
      request.addEventListener('error', () => reject(new LibraryError(0, undefined, '连接已断开，保存结果尚未确认，可以重试。')));
      request.addEventListener('abort', () => reject(new DOMException('Upload cancelled', 'AbortError')));
      signal.addEventListener('abort', abort, { once: true });
      request.send(upload.body);
    }).finally(() => signal.removeEventListener('abort', abort));
  }

  async function saveUpload(owner: LibrarySession, upload: Upload, request: XMLHttpRequest, progress?: (ratio: number) => void) {
    try {
      await transferRequest(owner, upload, request, progress);
      requireCurrent(owner);
      status.textContent = `已保存 ${upload.name}`;
      void loadItems();
    } catch (error) {
      if (owner === client.session) {
        const cancelled = error instanceof DOMException && error.name === 'AbortError';
        if (client.handleSessionError(error)) throw error;
        if (cancelled || (error instanceof LibraryError && (error.status === 0 || error.status >= 500))) {
          void loadItems();
        }
      }
      throw error;
    }
  }

  async function startTransfer(owner: LibrarySession, transfer: Transfer) {
    requireCurrent(owner);
    const request = new XMLHttpRequest();
    transfer.request = request;
    transfer.progress.removeAttribute('value');
    updateTransfer(transfer, 'uploading', '正在上传…');
    try {
      await saveUpload(owner, transfer, request, (ratio) => {
        if (owner !== client.session || transfer.phase !== 'uploading') return;
        transfer.progress.value = ratio;
        if (ratio >= 1) updateTransfer(transfer, 'saving', '正在保存…');
        else transfer.status.textContent = `${Math.floor(100 * ratio)}%`;
      });
      removeTransfer(transfer);
    } catch (error) {
      if (owner === client.session) {
        const cancelled = error instanceof DOMException && error.name === 'AbortError';
        updateTransfer(transfer, 'idle', cancelled ? '已取消上传，可以重试。' : failure(error));
      }
      throw error;
    } finally {
      transfer.request = undefined;
    }
  }

  function prepareUpload(owner: LibrarySession, kind: ItemKind, name: string, body: Blob): Upload {
    requireCurrent(owner);
    if (kind === 'file' && (!name.trim() || new TextEncoder().encode(name).byteLength > 255 || /[/\\\u0000-\u001f\u007f]/.test(name))) {
      throw new LibraryError(0, undefined, '名称不能为空，不得超过 255 字节或包含斜杠和控制字符。');
    }
    const limit = kind === 'file' ? limits?.max_file_bytes : limits?.max_text_bytes;
    if (limit !== undefined && body.size > limit) {
      throw new LibraryError(0, undefined, `${name} 超过 ${formatSize(limit)} 上限。`);
    }
    const requestId = Array.from(crypto.getRandomValues(new Uint8Array(16)), (byte) => byte.toString(16).padStart(2, '0')).join('');
    return { kind, name, body, requestId };
  }

  function queueTransfer(owner: LibrarySession, kind: ItemKind, name: string, body: Blob) {
    const upload = prepareUpload(owner, kind, name, body);
    const row = document.createElement('li');
    const label = document.createElement('strong');
    label.textContent = name;
    const progress = document.createElement('progress');
    progress.max = 1;
    progress.setAttribute('aria-label', `${name} 上传进度`);
    const state = document.createElement('span');
    state.className = 'library-muted';
    state.setAttribute('role', 'status');
    state.tabIndex = -1;
    const cancel = libraryButton('取消', 'text-button', () => {
      if (transfer.phase === 'uploading') transfer.request?.abort();
    });
    cancel.setAttribute('aria-label', `取消 ${name}`);
    const retry = libraryButton('重试', 'text-button', () => void startTransfer(owner, transfer).catch(() => {}));
    retry.setAttribute('aria-label', `重试 ${name}`);
    const remove = libraryButton('移除', 'text-button', () => removeTransfer(transfer));
    remove.setAttribute('aria-label', `移除 ${name}`);
    const actions = document.createElement('div');
    actions.className = 'library-item-actions';
    actions.append(cancel, retry, remove);
    const main = document.createElement('div');
    main.className = 'library-item-description';
    main.append(label, progress, state);
    row.append(itemIcon(kind), main, actions);
    const transfer: Transfer = { ...upload, row, progress, status: state, cancel, retry, remove, phase: 'idle' };
    transfers.add(transfer);
    transfersList.append(row);
    transfersPanel.hidden = false;
    return startTransfer(owner, transfer);
  }

  function queueFiles(selected: FileList | File[]) {
    const owner = client.session;
    if (!owner || page.hidden) return;
    status.textContent = '';
    for (const file of selected) {
      try {
        void queueTransfer(owner, 'file', file.name, file).catch(() => {});
      } catch (error) {
        reportError(owner, error);
      }
    }
  }

  async function addPdf(kind: 'image' | 'pdf') {
    const owner = client.session;
    if (!owner || page.hidden || pdfOpening) return;
    const action = {};
    pdfOpening = action;
    try {
      tools ??= await loadLibraryTools();
      if (owner !== client.session || page.hidden || pdfOpening !== action) return;
      const uploads = new WeakMap<File, Upload>();
      tools.openLibraryPdf(kind, async (file) => {
        const upload = uploads.get(file) ?? prepareUpload(owner, 'file', file.name, file);
        uploads.set(file, upload);
        await saveUpload(owner, upload, new XMLHttpRequest());
      });
    } catch (error) {
      reportError(owner, error);
    } finally {
      if (pdfOpening === action) pdfOpening = undefined;
    }
  }

  $('#library-choose-files').addEventListener('click', () => files.click());
  files.addEventListener('change', () => {
    if (files.files) queueFiles(files.files);
    files.value = '';
  });
  dropzone.addEventListener('dragenter', (event) => {
    if (!event.dataTransfer?.types.includes('Files')) return;
    event.preventDefault();
    ++dragDepth;
    dropzone.classList.add('is-dragging');
  });
  dropzone.addEventListener('dragover', (event) => {
    if (!event.dataTransfer?.types.includes('Files')) return;
    event.preventDefault();
    event.dataTransfer.dropEffect = 'copy';
  });
  dropzone.addEventListener('dragleave', () => {
    dragDepth = Math.max(0, dragDepth - 1);
    if (!dragDepth) dropzone.classList.remove('is-dragging');
  });
  dropzone.addEventListener('drop', (event) => {
    if (!event.dataTransfer?.types.includes('Files')) return;
    event.preventDefault();
    dragDepth = 0;
    dropzone.classList.remove('is-dragging');
    queueFiles(event.dataTransfer.files);
  });

  $('#library-save-text').addEventListener('click', () => {
    $('#library-text-status').textContent = '';
    textDialog.showModal();
  });
  textDialog.addEventListener('close', () => textForm.reset());
  textForm.addEventListener('submit', (event) => {
    event.preventDefault();
    const owner = client.session;
    if (!owner || page.hidden) return;
    const text = $<HTMLTextAreaElement>('#library-text-form textarea').value;
    if (!text.trim()) {
      $('#library-text-status').textContent = '请输入要保存的文本。';
      return;
    }
    try {
      void queueTransfer(owner, 'text', '文本', new Blob([text])).catch(() => {});
      textDialog.close();
    } catch (error) {
      reportError(owner, error, $('#library-text-status'));
    }
  });

  for (const button of page.querySelectorAll<HTMLButtonElement>('[data-library-pdf]')) {
    button.addEventListener('click', () => void addPdf(button.dataset.libraryPdf === 'image' ? 'image' : 'pdf'));
  }

  function close() {
    textDialog.close();
    textForm.reset();
    $('#library-text-status').textContent = '';
    pdfOpening = undefined;
    tools?.closeLibraryPdf();
    dragDepth = 0;
    dropzone.classList.remove('is-dragging');
  }

  function reset() {
    transfers.clear();
    transfersList.replaceChildren();
    transfersPanel.hidden = true;
    files.value = '';
    limits = undefined;
  }

  return {
    close, reset, hasTransfers: () => transfers.size > 0,
    setLimits(data: LibraryList) {
      limits = { max_file_bytes: data.max_file_bytes, max_text_bytes: data.max_text_bytes };
    },
  };
}
