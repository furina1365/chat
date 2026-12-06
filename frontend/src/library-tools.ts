import { PDFDocument, PageSizes } from 'pdf-lib';
import { toDataURL } from 'qrcode';

type PdfSource = { file: File; previewUrl?: string };
type PdfKind = 'image' | 'pdf';

const maxFiles = 50;
const maxMebibytes = 100;
const maxBytes = maxMebibytes * 1024 ** 2;

let disposePdf: (() => void) | undefined;

export function makeLibraryQrCode(url: string): Promise<string> {
  return toDataURL(url, { width: 256, margin: 4, errorCorrectionLevel: 'M' });
}

async function addImagePage(pdf: PDFDocument, file: File, url: string, fitImage: boolean) {
  const image = new Image();
  image.src = url;
  try {
    await image.decode();
  } catch {
    throw new Error(`无法读取「${file.name}」，请移除或更换图片后重试`);
  }

  const factor = Math.min(1, 2560 / Math.max(image.naturalWidth, image.naturalHeight));
  const canvas = document.createElement('canvas');
  canvas.width = Math.max(1, Math.round(image.naturalWidth * factor));
  canvas.height = Math.max(1, Math.round(image.naturalHeight * factor));
  try {
    const context = canvas.getContext('2d');
    if (!context) throw new Error('浏览器无法处理图片，请更换浏览器重试');
    context.fillStyle = '#ffffff';
    context.fillRect(0, 0, canvas.width, canvas.height);
    context.drawImage(image, 0, 0, canvas.width, canvas.height);
    const jpeg = await new Promise<Blob>((resolve, reject) => {
      canvas.toBlob(blob => {
        if (blob) resolve(blob);
        else reject(new Error('图片处理失败，请缩小图片后重试'));
      }, 'image/jpeg', 0.95);
    });
    const embedded = await pdf.embedJpg(await jpeg.arrayBuffer());
    const dimensions: [number, number] = fitImage
      ? [image.naturalWidth * factor * 0.75, image.naturalHeight * factor * 0.75]
      : image.naturalWidth > image.naturalHeight ? [PageSizes.A4[1], PageSizes.A4[0]] : PageSizes.A4;
    const page = pdf.addPage(dimensions);
    const margin = fitImage ? 0 : 24;
    const scale = Math.min((page.getWidth() - margin * 2) / embedded.width, (page.getHeight() - margin * 2) / embedded.height);
    const width = embedded.width * scale;
    const height = embedded.height * scale;
    page.drawImage(embedded, { x: (page.getWidth() - width) / 2, y: (page.getHeight() - height) / 2, width, height });
  } finally {
    canvas.width = 0;
    canvas.height = 0;
  }
}

async function addPdfPages(pdf: PDFDocument, file: File) {
  try {
    const source = await PDFDocument.load(await file.arrayBuffer(), {
      ignoreEncryption: true,
      throwOnInvalidObject: true,
      updateMetadata: false,
    });
    if (!source.isEncrypted) {
      const indices = source.getPageIndices();
      if (!indices.length) throw new Error('PDF has no pages');
      for (const page of await pdf.copyPages(source, indices)) pdf.addPage(page);
      return;
    }
  } catch {
    throw new Error(`无法读取「${file.name}」的页面，请移除或更换文件后重试`);
  }
  throw new Error(`「${file.name}」已加密，请先解密后重新添加`);
}

export function closeLibraryPdf(): void {
  disposePdf?.();
}

export function openLibraryPdf(kind: PdfKind, save: (file: File) => Promise<void>): void {
  closeLibraryPdf();

  const isImage = kind === 'image';
  const title = isImage ? '图片转 PDF' : '合并 PDF';
  const fileType = isImage ? '图片' : 'PDF';
  const unit = isImage ? '张' : '个';
  const item = isImage ? '张图片' : '个 PDF';
  const defaultName = isImage ? '图片文档' : '合并文档';
  const minFiles = isImage ? 1 : 2;
  const formats = isImage ? 'JPG、PNG、WebP、BMP' : 'PDF';
  const accept = isImage ? '.jpg,.jpeg,.png,.webp,.bmp' : '.pdf';
  const extension = isImage ? /\.(jpe?g|png|webp|bmp)$/i : /\.pdf$/i;
  const dialog = document.createElement('dialog');
  dialog.className = 'auth-dialog library-pdf-dialog';
  dialog.setAttribute('aria-labelledby', 'library-pdf-title');
  dialog.innerHTML = `
    <div class="auth-card">
      <div class="auth-header library-pdf-heading">
        <div>
          <h2 id="library-pdf-title">${title}</h2>
          <p class="auth-intro">${isImage ? '每张图片生成一页，按列表顺序排列。' : '按列表顺序合并 PDF 页面。'}文件在浏览器内处理。</p>
        </div>
        <button class="icon-button" type="button" id="library-pdf-close" aria-label="关闭${title}" title="关闭">
          <svg aria-hidden="true"><use href="#icon-close" /></svg>
        </button>
      </div>
      <div class="library-pdf-dropzone" id="library-pdf-dropzone">
        <button class="secondary-button" type="button" id="library-pdf-add" autofocus>选择${isImage ? '图片' : ' PDF'}</button>
        <p>也可拖入${fileType}文件</p>
        <p>${formats} · 最多 ${maxFiles} ${unit}，合计不超过 ${maxMebibytes} MiB</p>
        <input id="library-pdf-input" type="file" accept="${accept}" multiple aria-label="选择${fileType}文件" hidden>
      </div>
      <div class="library-pdf-files-header">
        <span id="library-pdf-count"></span>
        <button class="text-button" type="button" id="library-pdf-clear">清空</button>
      </div>
      <ol class="library-pdf-files" id="library-pdf-files" role="list" aria-label="${fileType}排列顺序"></ol>
      <div class="library-pdf-settings">
        <label>文件名<input id="library-pdf-name" type="text" value="${defaultName}" maxlength="80"></label>
        ${isImage ? `<label>页面大小<select id="library-pdf-page-size">
          <option value="a4">A4，自动横竖向</option>
          <option value="image">适应图片比例</option>
        </select></label>` : ''}
      </div>
      <p class="library-pdf-error" id="library-pdf-error" role="alert" hidden></p>
      <p class="library-pdf-status" id="library-pdf-status" role="status"></p>
      <div class="library-pdf-actions">
        <button class="primary-button" type="button" id="library-pdf-generate">${isImage ? '生成 PDF' : title}</button>
        <div class="library-pdf-result" id="library-pdf-result" hidden>
          <a class="secondary-button" id="library-pdf-download">下载 PDF</a>
          <button class="primary-button" type="button" id="library-pdf-save">保存到资料库</button>
        </div>
      </div>
    </div>`;

  const get = <T extends HTMLElement>(id: string) => dialog.querySelector<T>(`#library-pdf-${id}`)!;
  const close = get<HTMLButtonElement>('close');
  const add = get<HTMLButtonElement>('add');
  const dropzone = get('dropzone');
  const input = get<HTMLInputElement>('input');
  const count = get('count');
  const clear = get<HTMLButtonElement>('clear');
  const list = get<HTMLOListElement>('files');
  const name = get<HTMLInputElement>('name');
  const pageSize = dialog.querySelector<HTMLSelectElement>('#library-pdf-page-size');
  const error = get('error');
  const status = get('status');
  const generate = get<HTMLButtonElement>('generate');
  const resultActions = get('result');
  const download = get<HTMLAnchorElement>('download');
  const saveButton = get<HTMLButtonElement>('save');
  const sources: PdfSource[] = [];
  const resultFiles = new Map<string, File>();
  let closed = false;
  let busy = false;
  let result: Blob | undefined;
  let resultUrl = '';

  function showError(message = '') {
    error.textContent = message;
    error.hidden = !message;
  }

  function filename() {
    const base = name.value.trim().replace(/[\\/:*?"<>|\u0000-\u001f\u007f]/g, '_').replace(/\.pdf$/i, '').trim();
    return `${base || defaultName}.pdf`;
  }

  function clearSources() {
    for (const source of sources) {
      if (source.previewUrl) URL.revokeObjectURL(source.previewUrl);
    }
    sources.length = 0;
    input.value = '';
  }

  function clearResult() {
    if (resultUrl) URL.revokeObjectURL(resultUrl);
    resultUrl = '';
    result = undefined;
    resultFiles.clear();
    download.removeAttribute('href');
    resultActions.hidden = true;
    generate.hidden = false;
    status.textContent = '';
    showError();
  }

  function dispose() {
    if (closed) return;
    closed = true;
    if (disposePdf === dispose) disposePdf = undefined;
    clearSources();
    clearResult();
    list.replaceChildren();
    dialog.close();
    dialog.remove();
  }

  function render() {
    list.replaceChildren();
    sources.forEach((source, index) => {
      const row = document.createElement('li');
      row.className = 'library-pdf-file';
      if (source.previewUrl) {
        const image = document.createElement('img');
        image.src = source.previewUrl;
        image.alt = '';
        image.loading = 'lazy';
        row.append(image);
      }
      const label = document.createElement('span');
      label.className = 'library-pdf-file-name';
      label.textContent = source.file.name;
      label.title = source.file.name;
      row.append(label);
      const actions = document.createElement('div');
      actions.className = 'library-pdf-file-actions';
      for (const [action, symbol, offset] of [['上移', '↑', -1], ['下移', '↓', 1], ['移除', '×', 0]] as const) {
        const button = document.createElement('button');
        button.type = 'button';
        button.className = 'icon-button';
        button.textContent = symbol;
        button.setAttribute('aria-label', `${action}第 ${index + 1} ${item}`);
        button.title = action;
        const target = index + offset;
        button.disabled = busy || target < 0 || target >= sources.length;
        button.onclick = () => {
          if (offset === 0) {
            if (source.previewUrl) URL.revokeObjectURL(source.previewUrl);
            sources.splice(index, 1);
          } else {
            sources.splice(index, 1);
            sources.splice(target, 0, source);
          }
          clearResult();
          render();
          const nextRow = list.children[Math.min(target, sources.length - 1)];
          (nextRow?.querySelector<HTMLButtonElement>('button:not(:disabled)') ?? add).focus();
        };
        actions.append(button);
      }
      row.append(actions);
      list.append(row);
    });
    count.textContent = isImage
      ? `已选 ${sources.length} 张图片`
      : `已选 ${sources.length} 个 PDF${sources.length < minFiles ? '，至少需要 2 个' : ''}`;
    add.disabled = busy;
    input.disabled = busy;
    clear.disabled = busy || sources.length === 0;
    generate.disabled = busy || sources.length < minFiles;
    name.disabled = busy;
    saveButton.disabled = busy;
    if (pageSize) pageSize.disabled = busy;
  }

  function addFiles(files: FileList) {
    if (busy || !files.length) return;
    let total = sources.reduce((sum, source) => sum + source.file.size, 0);
    const rejected: string[] = [];
    const previousLength = sources.length;
    for (const file of files) {
      if (!extension.test(file.name)) {
        rejected.push(`「${file.name}」格式不支持，请使用 ${formats}`);
        continue;
      }
      if (sources.length >= maxFiles || total + file.size > maxBytes) {
        rejected.push(`最多选择 ${maxFiles} ${item}，总大小不能超过 ${maxMebibytes} MiB`);
        break;
      }
      sources.push({ file, previewUrl: isImage ? URL.createObjectURL(file) : undefined });
      total += file.size;
    }
    if (previousLength !== sources.length) {
      clearResult();
      render();
    }
    input.value = '';
    showError(rejected.join('。'));
  }

  close.onclick = dispose;
  dialog.addEventListener('cancel', event => {
    event.preventDefault();
    dispose();
  });
  dialog.addEventListener('close', dispose);
  add.onclick = () => input.click();
  input.onchange = () => { if (input.files) addFiles(input.files); };
  clear.onclick = () => {
    clearSources();
    clearResult();
    render();
    add.focus();
  };
  if (pageSize) pageSize.onchange = clearResult;
  name.oninput = () => { download.download = filename(); };

  dropzone.ondragover = event => {
    event.preventDefault();
    if (!busy) dropzone.classList.add('is-dragging');
  };
  dropzone.ondragleave = () => dropzone.classList.remove('is-dragging');
  dropzone.ondrop = event => {
    event.preventDefault();
    dropzone.classList.remove('is-dragging');
    if (event.dataTransfer?.files) addFiles(event.dataTransfer.files);
  };

  generate.onclick = async () => {
    if (busy || sources.length < minFiles) return;
    busy = true;
    clearResult();
    render();
    close.focus();
    try {
      const pdf = await PDFDocument.create();
      const fitImage = pageSize?.value === 'image';
      for (const [index, source] of sources.entries()) {
        status.textContent = `正在${isImage ? '转换' : '合并'} ${index + 1} / ${sources.length}…`;
        await new Promise(resolve => window.setTimeout(resolve, 0));
        if (closed) return;
        if (source.previewUrl) await addImagePage(pdf, source.file, source.previewUrl, fitImage);
        else await addPdfPages(pdf, source.file);
      }
      if (closed) return;
      const bytes = await pdf.save();
      if (closed) return;
      result = new Blob([new Uint8Array(bytes)], { type: 'application/pdf' });
      resultUrl = URL.createObjectURL(result);
      download.href = resultUrl;
      download.download = filename();
      const size = result.size >= 1024 ** 2
        ? `${(result.size / 1024 ** 2).toFixed(1)} MiB`
        : `${(result.size / 1024).toFixed(1)} KiB`;
      status.textContent = `PDF 已生成，共 ${pdf.getPageCount()} 页 · ${size}`;
      resultActions.hidden = false;
      generate.hidden = true;
    } catch (cause) {
      if (closed) return;
      status.textContent = '';
      showError(cause instanceof Error ? cause.message : '生成失败，请减少文件后重试');
    } finally {
      if (!closed) {
        busy = false;
        render();
        (result ? download : generate).focus();
      }
    }
  };

  saveButton.onclick = async () => {
    if (closed || busy || !result) return;
    busy = true;
    showError();
    status.textContent = '正在保存 PDF…';
    render();
    close.focus();
    try {
      const target = filename();
      const file = resultFiles.get(target) ?? new File([result], target, { type: 'application/pdf' });
      resultFiles.set(target, file);
      await save(file);
      dispose();
    } catch (cause) {
      if (closed) return;
      busy = false;
      status.textContent = '';
      showError(cause instanceof Error && cause.message ? cause.message : '保存失败，请重试');
      render();
      saveButton.focus();
    }
  };

  render();
  document.body.append(dialog);
  dialog.showModal();
  disposePdf = dispose;
}
