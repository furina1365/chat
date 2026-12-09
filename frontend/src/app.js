// Generated from TypeScript by npm run build; edit src/*.ts.
"use strict";
(() => {
  var __defProp = Object.defineProperty;
  var __defNormalProp = (obj, key, value) => key in obj ? __defProp(obj, key, { enumerable: true, configurable: true, writable: true, value }) : obj[key] = value;
  var __publicField = (obj, key, value) => __defNormalProp(obj, typeof key !== "symbol" ? key + "" : key, value);

  // src/dom.ts
  function $(selector) {
    const element = document.querySelector(selector);
    if (!(element instanceof HTMLElement)) throw new Error(`\u9875\u9762\u7F3A\u5C11\u5143\u7D20\uFF1A${selector}`);
    return element;
  }
  function formInput(form, name) {
    const input = form.elements.namedItem(name);
    if (!(input instanceof HTMLInputElement)) throw new Error(`\u8868\u5355\u7F3A\u5C11\u8F93\u5165\u6846\uFF1A${name}`);
    return input;
  }

  // src/chat-attachments.ts
  var maxFiles = 4;
  var maxFileBytes = 5 * 1024 * 1024;
  var maxImageBytes = 12 * 1024 * 1024;
  function isImage(type) {
    return type === "image/png" || type === "image/jpeg";
  }
  function attachmentName(name) {
    const title = document.createElement("span");
    title.className = "chat-attachment-name";
    title.title = name;
    title.textContent = name;
    return title;
  }
  function imageSummary(name, preview, showsRecognizedText = false) {
    const thumbnail = document.createElement("summary");
    thumbnail.className = "attachment-thumbnail";
    thumbnail.title = name;
    thumbnail.setAttribute("aria-label", showsRecognizedText ? `\u9644\u4EF6\u8BE6\u60C5 ${name}\uFF0C\u8BC6\u522B\u6587\u5B57` : `\u9644\u4EF6\u8BE6\u60C5 ${name}`);
    const image = document.createElement("img");
    image.src = preview;
    image.alt = "";
    thumbnail.append(image);
    if (showsRecognizedText) {
      const badge = document.createElement("span");
      badge.className = "chat-draft-mode";
      badge.textContent = "\u8BC6\u522B\u6587\u5B57";
      thumbnail.append(badge);
    }
    return thumbnail;
  }
  function button(label, action, disabled = false) {
    const control = document.createElement("button");
    control.type = "button";
    control.textContent = label;
    control.disabled = disabled;
    control.addEventListener("click", action);
    return control;
  }
  function selectionsKey(files = []) {
    return files.map(({ id, mode }) => `${id}:${mode}`).join(",");
  }
  var AttachmentDrafts = class {
    constructor(list2, notice, transport, makeId2, redraw) {
      __publicField(this, "list", list2);
      __publicField(this, "notice", notice);
      __publicField(this, "transport", transport);
      __publicField(this, "makeId", makeId2);
      __publicField(this, "redraw", redraw);
      __publicField(this, "byConversation", /* @__PURE__ */ new Map());
      __publicField(this, "notices", /* @__PURE__ */ new Map());
      __publicField(this, "revision", 0);
      __publicField(this, "lastRender", "");
    }
    entries(id) {
      return this.byConversation.get(id) ?? [];
    }
    changed() {
      this.revision += 1;
      this.redraw();
    }
    release(entry) {
      entry.controller?.abort();
      if (entry.preview) URL.revokeObjectURL(entry.preview);
    }
    clear(id) {
      this.entries(id).forEach((entry) => this.release(entry));
      this.byConversation.delete(id);
      this.notices.delete(id);
      this.revision += 1;
    }
    clearAll() {
      for (const id of this.byConversation.keys()) this.clear(id);
      this.notices.clear();
      this.revision += 1;
    }
    moveToConversation(id, files) {
      if (!files.length) return;
      const entries = this.entries(null);
      const moving = new Set(files.map((file) => file.id));
      this.byConversation.set(id, files.map((file) => entries.find((entry) => entry.item?.id === file.id) ?? { requestId: file.id, item: file, mode: file.mode }));
      this.byConversation.set(null, entries.filter((entry) => !entry.item || !moving.has(entry.item.id)));
      this.notices.delete(null);
      this.revision += 1;
    }
    confirmed(id, files = []) {
      if (!files.length) return;
      const sent = new Set(files.map((file) => file.id));
      const entries = this.entries(id);
      for (const entry of entries) {
        if (entry.item && sent.has(entry.item.id)) this.release(entry);
      }
      this.byConversation.set(id, entries.filter((entry) => !entry.item || !sent.has(entry.item.id)));
      this.notices.delete(id);
      this.revision += 1;
    }
    items(id) {
      return this.entries(id).flatMap((entry) => entry.item && entry.mode ? [{ ...entry.item, mode: entry.mode }] : []);
    }
    hasFiles(id) {
      return this.entries(id).length > 0;
    }
    issue(entry, supported) {
      if (entry.operation === "upload") return "\u6B63\u5728\u4E0A\u4F20\u2026";
      if (entry.operation === "extract") return "\u6B63\u5728\u63D0\u53D6\u6587\u5B57\u2026";
      if (entry.error) return entry.error;
      if (!entry.mode) return "\u8BF7\u5148\u63D0\u53D6\u6587\u5B57\u3002";
      if (entry.mode === "image" && !supported) return "\u5F53\u524D\u6A21\u578B\u4EC5\u652F\u6301\u6587\u5B57\u3002";
      return "";
    }
    ready(id, supported) {
      const entries = this.entries(id);
      return entries.every((entry) => !this.issue(entry, supported)) && entries.reduce((total, entry) => total + (entry.mode === "image" ? entry.item?.size ?? 0 : 0), 0) <= maxImageBytes;
    }
    add(id, files) {
      const entries = [...this.entries(id)];
      this.notices.delete(id);
      for (const file of files) {
        if (entries.length >= maxFiles) {
          this.notices.set(id, "\u6BCF\u6761\u6D88\u606F\u6700\u591A\u6DFB\u52A0\u56DB\u4E2A\u9644\u4EF6\u3002");
          break;
        }
        const entry = { file, requestId: this.makeId() };
        if (file.size > maxFileBytes) entry.error = "\u5355\u4E2A\u9644\u4EF6\u6700\u591A 5 MiB\u3002";
        else if (isImage(file.type)) entry.preview = URL.createObjectURL(file);
        entries.push(entry);
        if (!entry.error) void this.upload(entry);
      }
      this.byConversation.set(id, entries);
      this.changed();
    }
    reference(id, file) {
      const entries = this.entries(id);
      if (entries.some((entry) => entry.item?.id === file.id)) return;
      if (entries.length >= maxFiles) {
        this.notices.set(id, "\u6BCF\u6761\u6D88\u606F\u6700\u591A\u6DFB\u52A0\u56DB\u4E2A\u9644\u4EF6\u3002");
      } else {
        this.byConversation.set(id, [...entries, { requestId: file.id, item: file, mode: file.mode, reference: true }]);
        this.notices.delete(id);
      }
      this.changed();
    }
    async perform(entry, operation, call) {
      const controller = new AbortController();
      entry.controller = controller;
      entry.operation = operation;
      entry.error = void 0;
      this.changed();
      try {
        const item = await call(controller.signal);
        if (controller.signal.aborted) return;
        entry.item = item;
        entry.mode = item.text_available ? "text" : isImage(item.mime_type) ? "image" : void 0;
      } catch (error) {
        if (!controller.signal.aborted) entry.error = error instanceof TypeError ? "\u8FDE\u63A5\u5931\u8D25\uFF0C\u8BF7\u91CD\u8BD5\u3002" : error instanceof Error ? error.message : "\u5904\u7406\u9644\u4EF6\u5931\u8D25\uFF0C\u8BF7\u91CD\u8BD5\u3002";
      } finally {
        if (!controller.signal.aborted) {
          entry.operation = void 0;
          entry.controller = void 0;
          this.changed();
        }
      }
    }
    upload(entry) {
      const file = entry.file;
      if (file) return this.perform(entry, "upload", (signal) => this.transport.upload(file, entry.requestId, signal));
    }
    remove(id, entry) {
      this.release(entry);
      this.byConversation.set(id, this.entries(id).filter((item) => item !== entry));
      this.notices.delete(id);
      this.changed();
      if (entry.item && !entry.reference) {
        void this.transport.discard(entry.item.id).catch(() => {
        });
      }
    }
    draftRow(id, entry, supported, disabled) {
      const { item } = entry;
      const name = item?.name ?? entry.file?.name ?? "\u9644\u4EF6";
      const preview = entry.preview ?? (item && isImage(item.mime_type) ? this.transport.url(item.id) : void 0);
      const issue = this.issue(entry, supported);
      const actions = document.createElement("div");
      actions.className = "attachment-actions";
      if (!entry.operation) {
        if (item && (entry.mode !== "text" || entry.error)) {
          actions.append(button(item.text_available ? "\u4F7F\u7528\u6587\u5B57" : "\u63D0\u53D6\u6587\u5B57", () => {
            if (item.text_available) {
              entry.mode = "text";
              entry.error = void 0;
              this.changed();
            } else void this.perform(entry, "extract", (signal) => this.transport.extract(item.id, signal));
          }, disabled));
        }
        if (item && isImage(item.mime_type) && supported && (entry.mode !== "image" || entry.error)) {
          actions.append(button("\u4F7F\u7528\u539F\u56FE", () => {
            entry.mode = "image";
            entry.error = void 0;
            this.changed();
          }, disabled));
        }
        if (!item && entry.error && entry.file && entry.file.size <= maxFileBytes)
          actions.append(button("\u91CD\u8BD5", () => void this.upload(entry), disabled));
      }
      const row = document.createElement("li");
      row.className = preview ? "chat-draft chat-draft-image" : "chat-draft";
      const filename = attachmentName(name);
      const remove = button("", () => this.remove(id, entry), disabled);
      remove.className = "icon-button chat-draft-remove";
      remove.title = "\u79FB\u9664\u9644\u4EF6";
      remove.setAttribute("aria-label", `\u79FB\u9664 ${name}`);
      remove.innerHTML = '<svg aria-hidden="true"><use href="#icon-close" /></svg>';
      const tile = document.createElement("div");
      tile.className = "chat-draft-tile";
      row.append(tile);
      if (preview) {
        const details = document.createElement("details");
        const thumbnail = imageSummary(name, preview, !issue && entry.mode === "text");
        const info = document.createElement("div");
        info.className = "attachment-info";
        info.append(filename);
        if (!issue && actions.childElementCount) info.append(actions);
        details.append(thumbnail, info);
        tile.append(details);
      } else {
        const file = document.createElement("div");
        file.className = "attachment-file chat-draft-file";
        file.innerHTML = '<svg aria-hidden="true"><use href="#icon-file" /></svg>';
        file.append(filename);
        tile.append(file);
      }
      tile.append(remove);
      if (issue) {
        const feedback2 = document.createElement("div");
        feedback2.className = "chat-draft-feedback";
        const state = document.createElement("span");
        state.className = "chat-attachment-state";
        state.classList.toggle("is-error", Boolean(entry.error));
        state.textContent = issue;
        feedback2.append(state);
        if (actions.childElementCount) feedback2.append(actions);
        row.append(feedback2);
      }
      return row;
    }
    render(id, supported, disabled) {
      const key = JSON.stringify([id, supported, disabled, this.revision]);
      if (key === this.lastRender) return;
      this.lastRender = key;
      const entries = this.entries(id);
      const rows = entries.map((entry) => this.draftRow(id, entry, supported, disabled));
      this.list.replaceChildren(...rows);
      this.list.hidden = rows.length === 0;
      const imageBytes = entries.reduce((total, entry) => total + (entry.mode === "image" ? entry.item?.size ?? 0 : 0), 0);
      const message = imageBytes > maxImageBytes ? "\u8FD9\u6761\u6D88\u606F\u7684\u56FE\u7247\u5408\u8BA1\u8D85\u8FC7 12 MiB\uFF0C\u8BF7\u5206\u5F00\u53D1\u9001\u3002" : this.notices.get(id) ?? "";
      this.notice.textContent = message;
      this.notice.hidden = !message;
    }
    messageCards(files, reference) {
      const list2 = document.createElement("ul");
      list2.className = "message-attachments";
      list2.setAttribute("aria-label", "\u5DF2\u53D1\u9001\u7684\u9644\u4EF6");
      for (const file of files) {
        const url = this.transport.url(file.id);
        const image = isImage(file.mime_type);
        const row = document.createElement("li");
        row.className = image ? "message-attachment message-attachment-image" : "message-attachment";
        const details = document.createElement("details");
        const summary = image ? imageSummary(file.name, url) : document.createElement("summary");
        if (!image) {
          summary.className = "attachment-file";
          summary.innerHTML = '<svg aria-hidden="true"><use href="#icon-file" /></svg>';
          summary.append(attachmentName(file.name));
        }
        const info = document.createElement("div");
        info.className = "attachment-info";
        const link = document.createElement("a");
        link.className = "chat-attachment-name";
        link.href = url;
        link.target = "_blank";
        link.rel = "noopener";
        link.textContent = image ? file.name : "\u6253\u5F00\u6587\u4EF6";
        info.append(link);
        if (image && file.mode === "text") {
          const mode = document.createElement("span");
          mode.className = "chat-attachment-state";
          mode.textContent = "\u6309\u8BC6\u522B\u6587\u5B57\u53D1\u9001";
          info.append(mode);
        }
        const actions = document.createElement("div");
        actions.className = "attachment-actions";
        const followup = button("\u8FFD\u95EE", () => {
          details.open = false;
          reference(file);
        });
        followup.setAttribute("aria-label", `\u8FFD\u95EE ${file.name}`);
        actions.append(followup);
        info.append(actions);
        details.append(summary, info);
        row.append(details);
        list2.append(row);
      }
      return list2;
    }
  };

  // src/library.ts
  var dateFormat = new Intl.DateTimeFormat("zh-CN", { dateStyle: "medium", timeStyle: "short" });
  var sizeFormat = new Intl.NumberFormat("zh-CN", { maximumFractionDigits: 1 });
  var sharedPrefix = "#library-share=";
  var toolsPath = "/vendor/library-tools.js";
  var LibraryError = class extends Error {
    constructor(status2, code, message) {
      super(message || "\u64CD\u4F5C\u5931\u8D25\uFF0C\u8BF7\u7A0D\u540E\u91CD\u8BD5\u3002");
      __publicField(this, "status", status2);
      __publicField(this, "code", code);
    }
  };
  function requestError(status2, body) {
    const data = body;
    return new LibraryError(status2, data?.code, data?.error);
  }
  function failure(error) {
    return error instanceof LibraryError ? error.message : "\u65E0\u6CD5\u5B8C\u6210\u64CD\u4F5C\uFF0C\u8BF7\u91CD\u8BD5\u3002";
  }
  function formatSize(bytes) {
    if (bytes < 1024) return `${bytes} B`;
    if (bytes < 1024 ** 2) return `${sizeFormat.format(bytes / 1024)} KiB`;
    if (bytes < 1024 ** 3) return `${sizeFormat.format(bytes / 1024 ** 2)} MiB`;
    return `${sizeFormat.format(bytes / 1024 ** 3)} GiB`;
  }
  function itemDetails(item) {
    return `${item.kind === "file" ? "\u6587\u4EF6" : "\u6587\u672C"} \xB7 ${formatSize(item.size)}`;
  }
  function serverClock(serverNow) {
    const start = performance.now();
    const anchor = typeof serverNow === "number" && Number.isFinite(serverNow) ? serverNow : Date.now();
    return () => anchor + (performance.now() - start);
  }
  function formatCountdown(ms) {
    const seconds = Math.max(0, Math.ceil(ms / 1e3));
    const days = Math.floor(seconds / 86400);
    const hours = Math.floor(seconds / 3600) % 24;
    const pad = (unit) => String(unit).padStart(2, "0");
    const time = `${pad(Math.floor(seconds / 60) % 60)}:${pad(seconds % 60)}`;
    return `${days ? `${days} \u5929 ` : ""}${days || hours ? `${pad(hours)}:` : ""}${time}`;
  }
  function formatRemaining(ms) {
    return ms <= 0 ? "\u5DF2\u5230\u671F" : `\u5269\u4F59 ${formatCountdown(ms)}`;
  }
  function retentionDescription(seconds) {
    if (!seconds) return "\u65B0\u6761\u76EE\u957F\u671F\u4FDD\u7559";
    const units = [[86400, "\u5929"], [3600, "\u5C0F\u65F6"], [60, "\u5206\u949F"], [1, "\u79D2"]];
    const parts = units.map(([divisor, label]) => {
      const count = Math.floor(seconds / divisor);
      seconds %= divisor;
      return count ? `${count} ${label}` : "";
    }).filter(Boolean);
    return `\u65B0\u6761\u76EE\u5728 ${parts.join(" ")}\u540E\u81EA\u52A8\u6E05\u7406`;
  }
  function accessLabel(access) {
    return access === "public" ? "\u77E5\u9053\u94FE\u63A5\u7684\u4EBA" : "\u4EC5\u81EA\u5DF1";
  }
  function countdown(update) {
    let timer;
    const tick = () => {
      if (update()) timer = window.setTimeout(tick, 1e3);
    };
    tick();
    return () => window.clearTimeout(timer);
  }
  function remainingTime(expiresAt, serverNow) {
    const now = serverClock(serverNow);
    const remaining = () => expiresAt - now();
    if (serverNow === void 0 && remaining() <= 0) return void 0;
    return remaining;
  }
  function httpOrigin(value) {
    if (!value) return void 0;
    try {
      const url = new URL(value);
      if ((url.protocol === "http:" || url.protocol === "https:") && !url.username && !url.password && url.href === `${url.origin}/`) return url;
    } catch {
      return void 0;
    }
  }
  function localShareOrigin(url) {
    const host2 = url.hostname.replace(/\.$/, "");
    return host2 === "localhost" || host2.endsWith(".localhost") || /^127(?:\.\d{1,3}){3}$/.test(host2) || host2 === "0.0.0.0" || host2 === "[::]" || host2 === "[::1]" || /^\[::ffff:(?:0:0|7f[\da-f]{2}:[\da-f]{1,4})\]$/.test(host2);
  }
  function shareOrigins(share, apiBase2) {
    const configured = httpOrigin(share.share_base_url);
    if (configured) return [configured];
    const current = httpOrigin(location.origin) ?? httpOrigin(apiBase2);
    if (current && !localShareOrigin(current)) return [current];
    const lan = /* @__PURE__ */ new Map();
    for (const value of share.lan_origins ?? []) {
      const origin = httpOrigin(value);
      if (origin && !localShareOrigin(origin)) lan.set(origin.origin, origin);
    }
    if (lan.size) return [...lan.values()];
    if (!current) return [];
    if (current.hostname === "0.0.0.0") current.hostname = "127.0.0.1";
    if (current.hostname === "[::]") current.hostname = "[::1]";
    return [current];
  }
  async function requireSuccess(response) {
    if (!response.ok) throw requestError(response.status, await response.json().catch(() => null));
    return response;
  }
  async function readText(response) {
    return new TextDecoder("utf-8", { ignoreBOM: true }).decode(await response.arrayBuffer());
  }
  function clipboardText(text) {
    if (typeof text !== "string" && navigator.clipboard?.write && typeof ClipboardItem !== "undefined") {
      const data = text.then((value) => new Blob([value], { type: "text/plain" }));
      const writing = navigator.clipboard.write([new ClipboardItem({ "text/plain": data })]);
      return Promise.all([text, writing]).then(() => {
      });
    }
    if (typeof text === "string") return writeClipboardText(text);
    return text.then(writeClipboardText);
  }
  async function writeClipboardText(text) {
    if (navigator.clipboard?.writeText) {
      await navigator.clipboard.writeText(text);
      return;
    }
    const field = document.createElement("textarea");
    field.value = text;
    field.readOnly = true;
    field.className = "library-copy-field";
    const focused = document.activeElement;
    (document.querySelector("dialog[open]") ?? document.body).append(field);
    try {
      field.select();
      if (!document.execCommand("copy")) throw new Error("copy failed");
    } finally {
      field.remove();
      if (focused instanceof HTMLElement) focused.focus({ preventScroll: true });
    }
  }
  function downloadBlob(blob, filename) {
    const objectUrl = URL.createObjectURL(blob);
    const link = document.createElement("a");
    link.href = objectUrl;
    link.download = filename;
    link.click();
    window.setTimeout(() => URL.revokeObjectURL(objectUrl), 1e3);
  }
  function libraryButton(label, className, run) {
    const button2 = document.createElement("button");
    button2.type = "button";
    button2.className = className;
    button2.textContent = label;
    button2.addEventListener("click", run);
    return button2;
  }
  function libraryIcon(name) {
    const icon2 = document.createElementNS("http://www.w3.org/2000/svg", "svg");
    const use = document.createElementNS(icon2.namespaceURI, "use");
    use.setAttribute("href", `#icon-${name}`);
    icon2.append(use);
    icon2.setAttribute("aria-hidden", "true");
    return icon2;
  }
  function itemIcon(kind) {
    const tile = document.createElement("span");
    tile.className = "library-file-icon";
    tile.append(libraryIcon(kind));
    return tile;
  }
  function bindLibrary(apiBase2, onSessionFailure) {
    const page = $("#library-page");
    const title = $("#library-title");
    const navigation = $("#open-library");
    const search = $("#library-search");
    const list2 = $("#library-item-list");
    const listMessage = $("#library-list-message");
    const status2 = $("#library-status");
    const quota = $("#library-quota");
    const retention = $("#library-retention");
    const permissions = $("#library-permissions");
    const retryList = $("#library-retry-list");
    const more = $("#library-more");
    const files = $("#library-files");
    const transfersPanel = $("#library-transfers");
    const transfersList = $("#library-transfer-list");
    const dropzone = $("#library-dropzone");
    const textDialog = $("#library-text-dialog");
    const textForm = $("#library-text-form");
    const previewDialog = $("#library-preview-dialog");
    const previewTitle = $("#library-preview-title");
    const previewStatus = $("#library-preview-status");
    const previewContent = $("#library-preview-content");
    const permissionDialog = $("#library-permission-dialog");
    const permissionForm = $("#library-permission-form");
    const permissionAccess = $("#library-permission-access");
    const permissionSave = $("#library-permission-save");
    const permissionStatus = $("#library-permission-status");
    const shareDialog = $("#library-share-dialog");
    const shareSave = $("#library-share-save");
    const shareContent = $("#library-share-content");
    const shareOriginsField = $("#library-share-origins");
    const shareOriginSelect = $("#library-share-origin");
    const shareLink = $("#library-share-link");
    const shareCode = $("#library-share-code");
    const shareLocal = $("#library-share-local");
    const shareQrStatus = $("#library-share-qr-status");
    const shareStatus = $("#library-share-status");
    const shareExpiration = $("#library-share-expiration");
    const copyShareLink = $("#library-copy-link");
    const deleteDialog2 = $("#library-delete-dialog");
    const deleteForm = $("#library-delete-form");
    const fileLimit = $("#library-file-limit");
    const textLimit = $("#library-text-limit");
    let session;
    let limits;
    let listRequest;
    let previewRequest;
    let searchTimer;
    let next = null;
    let listLength = 0;
    let dragDepth = 0;
    let shareRequest;
    let permissionTarget;
    let defaultAccess;
    let usedBytes = 0;
    let quotaBytes = 0;
    let shareVersion = 0;
    let shareTime;
    let stopShareCountdown;
    let copyingShare = false;
    let listNow = serverClock();
    let stopListCountdown;
    const itemExpirations = /* @__PURE__ */ new Map();
    let deleting;
    let deleteRequest;
    let pdfOpening;
    let tools;
    const transfers = /* @__PURE__ */ new Set();
    function requireCurrent(owner) {
      owner.controller.signal.throwIfAborted();
    }
    function reportError(owner, error, target = status2) {
      if (owner !== session) return;
      if (error instanceof LibraryError && ["session_changed", "unauthenticated"].includes(error.code ?? "")) {
        onSessionFailure(error.code);
      } else {
        target.textContent = failure(error);
      }
    }
    async function ownerRequest(owner, path, body, signal = owner.controller.signal) {
      requireCurrent(owner);
      const headers = { "X-Chat-Session": owner.id };
      if (body) {
        headers["Content-Type"] = "application/json";
        headers["X-Chat-Request"] = "1";
      }
      const response = await fetch(`${apiBase2}${path}`, {
        credentials: "include",
        signal,
        headers,
        method: body ? "POST" : "GET",
        body: body ? JSON.stringify(body) : void 0
      });
      requireCurrent(owner);
      return requireSuccess(response);
    }
    async function readOwnerItem(item, button2, hasExpired) {
      const owner = session;
      if (!owner || page.hidden || hasExpired()) return;
      button2.disabled = true;
      status2.textContent = "";
      const content = ownerRequest(owner, `/api/library/content?id=${item.id}`);
      try {
        if (item.kind === "text") {
          await clipboardText(content.then(readText).then((text) => {
            requireCurrent(owner);
            return text;
          }));
          if (owner === session) status2.textContent = "\u5DF2\u590D\u5236\u6587\u672C\u3002";
        } else {
          const blob = await (await content).blob();
          requireCurrent(owner);
          downloadBlob(blob, item.name);
        }
      } catch (error) {
        reportError(owner, error);
      } finally {
        button2.disabled = hasExpired();
      }
    }
    function clearPreview() {
      previewRequest?.abort();
      previewRequest = void 0;
      previewTitle.textContent = "";
      previewStatus.textContent = "";
      previewContent.textContent = "";
      previewContent.hidden = true;
    }
    async function previewText(item) {
      const owner = session;
      if (!owner || page.hidden || previewDialog.open) return;
      clearPreview();
      const controller = new AbortController();
      previewRequest = controller;
      previewTitle.textContent = item.name;
      previewStatus.textContent = "\u6B63\u5728\u52A0\u8F7D\u2026";
      previewDialog.showModal();
      try {
        const response = await ownerRequest(owner, `/api/library/content?id=${item.id}`, void 0, controller.signal);
        const text = await readText(response);
        if (previewRequest !== controller || !previewDialog.open) return;
        previewContent.textContent = text;
        previewContent.hidden = false;
        previewContent.scrollTop = 0;
        previewStatus.textContent = "";
      } catch (error) {
        if (previewRequest === controller && previewDialog.open) reportError(owner, error, previewStatus);
      }
    }
    function displayItem(item) {
      const row = document.createElement("li");
      const description = document.createElement("div");
      description.className = "library-item-description";
      const expiresAt = item.expires_at;
      const hasExpired = () => typeof expiresAt === "number" && expiresAt <= listNow();
      const name = item.kind === "text" ? libraryButton(item.name, "library-item-preview", () => {
        if (!hasExpired()) void previewText(item);
      }) : document.createElement("strong");
      if (name instanceof HTMLButtonElement) name.setAttribute("aria-haspopup", "dialog");
      else name.textContent = item.name;
      name.title = item.name;
      const metadata = document.createElement("span");
      metadata.className = "library-muted";
      metadata.textContent = itemDetails(item);
      description.append(name, metadata);
      const info = document.createElement("div");
      info.className = "library-item-info";
      info.append(itemIcon(item.kind), description);
      const actions = document.createElement("div");
      actions.className = "library-item-actions";
      const lifetime = document.createElement("div");
      lifetime.className = "library-item-lifetime";
      const timeLabel = document.createElement("span");
      timeLabel.className = "library-time-label";
      timeLabel.textContent = "\u5269\u4F59\u65F6\u95F4";
      timeLabel.setAttribute("aria-hidden", "true");
      const time = document.createElement("span");
      lifetime.append(timeLabel, time);
      const read = libraryButton(item.kind === "file" ? "\u4E0B\u8F7D" : "\u590D\u5236\u6587\u672C", "text-button", () => void readOwnerItem(item, read, hasExpired));
      const share = libraryButton("\u5206\u4EAB", "text-button", () => {
        if (!hasExpired()) void shareItem(item);
      });
      if (typeof expiresAt === "number" && Number.isFinite(expiresAt)) {
        lifetime.classList.add("is-timed");
        lifetime.setAttribute("role", "timer");
        lifetime.setAttribute("aria-label", "\u5269\u4F59\u65F6\u95F4");
        lifetime.title = `${dateFormat.format(expiresAt)} \u5230\u671F`;
        lifetime.insertBefore(libraryIcon("clock"), time);
        itemExpirations.set(item, { expiresAt, row, label: time });
      } else {
        time.textContent = "\u957F\u671F\u4FDD\u7559";
      }
      actions.append(
        read,
        share,
        libraryButton("\u6743\u9650", "text-button", () => showPermissions(item)),
        libraryButton("\u5220\u9664", "text-button danger-text", () => showDelete(item))
      );
      row.append(info, lifetime, actions);
      return row;
    }
    function updateQuota() {
      quota.textContent = `\u5DF2\u7528 ${formatSize(usedBytes)} / ${formatSize(quotaBytes)}`;
    }
    function updateListCountdown() {
      const now = listNow();
      let removed = false;
      for (const [item, { expiresAt, row, label }] of itemExpirations) {
        const remaining = expiresAt - now;
        if (remaining <= 0) {
          removed = true;
          usedBytes = Math.max(0, usedBytes - item.size);
          itemExpirations.delete(item);
          const focused = row.contains(document.activeElement);
          row.remove();
          if (focused && !document.querySelector("dialog[open]")) search.focus({ preventScroll: true });
          continue;
        }
        const text = formatCountdown(remaining);
        if (label.textContent !== text) label.textContent = text;
        row.querySelector(".library-item-lifetime")?.classList.toggle("is-expiring", remaining <= 6e4);
      }
      if (removed) {
        updateQuota();
        listLength = list2.childElementCount;
        if (!listLength) listMessage.textContent = search.value.trim() ? "\u6CA1\u6709\u5339\u914D\u7684\u9879\u76EE\u3002" : "\u8FD8\u6CA1\u6709\u4FDD\u5B58\u9879\u76EE\u3002";
      }
      return itemExpirations.size > 0;
    }
    async function loadItems(append = false) {
      const owner = session;
      if (!owner || page.hidden || append && !next) return;
      window.clearTimeout(searchTimer);
      listRequest?.abort();
      const controller = new AbortController();
      listRequest = controller;
      const params = new URLSearchParams();
      const query = search.value.trim();
      if (query) params.set("q", query);
      if (append && next) params.set("before", next);
      list2.setAttribute("aria-busy", "true");
      retryList.hidden = true;
      more.disabled = true;
      listMessage.textContent = listLength ? "" : "\u6B63\u5728\u52A0\u8F7D\u2026";
      try {
        const response = await ownerRequest(owner, `/api/library/items${params.size ? `?${params}` : ""}`, void 0, controller.signal);
        const data = await response.json();
        if (listRequest !== controller || owner !== session) return;
        stopListCountdown?.();
        if (!append) itemExpirations.clear();
        if (!append || data.server_now !== void 0) listNow = serverClock(data.server_now);
        const rows = data.items.map(displayItem);
        if (append) list2.append(...rows);
        else list2.replaceChildren(...rows);
        usedBytes = data.used_bytes;
        quotaBytes = data.quota_bytes;
        updateQuota();
        quota.hidden = false;
        stopListCountdown = countdown(updateListCountdown);
        listLength = list2.childElementCount;
        listMessage.textContent = listLength ? "" : query ? "\u6CA1\u6709\u5339\u914D\u7684\u9879\u76EE\u3002" : "\u8FD8\u6CA1\u6709\u4FDD\u5B58\u9879\u76EE\u3002";
        next = data.next_before;
        more.hidden = !next;
        limits = { max_file_bytes: data.max_file_bytes, max_text_bytes: data.max_text_bytes };
        defaultAccess = data.default_access;
        permissions.disabled = !defaultAccess;
        if (data.retention_seconds !== void 0) {
          retention.textContent = retentionDescription(data.retention_seconds);
          retention.hidden = false;
        }
        fileLimit.textContent = `\u5355\u4E2A\u6587\u4EF6\u4E0A\u9650 ${formatSize(data.max_file_bytes)}`;
        fileLimit.hidden = false;
        textLimit.textContent = `\u5355\u6761\u6587\u672C\u4E0A\u9650 ${formatSize(data.max_text_bytes)}`;
        textLimit.hidden = false;
      } catch (error) {
        if (listRequest !== controller || owner !== session) return;
        reportError(owner, error, listMessage);
        if (owner === session) {
          retryList.hidden = append;
          if (append) more.hidden = false;
        }
      } finally {
        if (listRequest === controller) {
          listRequest = void 0;
          list2.removeAttribute("aria-busy");
          more.disabled = false;
        }
      }
    }
    function removeTransfer(transfer) {
      const hadFocus = transfer.row.contains(document.activeElement);
      transfer.row.remove();
      transfers.delete(transfer);
      transfersPanel.hidden = transfers.size === 0;
      if (hadFocus && !page.hidden) $("#library-choose-files").focus({ preventScroll: true });
    }
    function updateTransfer(transfer, phase, message) {
      const focused = document.activeElement;
      const active = phase !== "idle";
      transfer.phase = phase;
      transfer.progress.hidden = !active;
      transfer.cancel.hidden = phase !== "uploading";
      transfer.retry.hidden = active;
      transfer.remove.hidden = active;
      transfer.status.textContent = message;
      if (!page.hidden && focused instanceof HTMLElement && focused.hidden && transfer.row.contains(focused)) {
        const target = phase === "saving" ? transfer.status : active ? transfer.cancel : transfer.retry;
        target.focus({ preventScroll: true });
      }
    }
    function transferRequest(owner, upload, request, progress) {
      requireCurrent(owner);
      const { signal } = owner.controller;
      const abort = () => request.abort();
      return new Promise((resolve, reject) => {
        const params = new URLSearchParams({ kind: upload.kind });
        if (upload.kind === "file") params.set("name", upload.name);
        params.set("request_id", upload.requestId);
        request.open("POST", `${apiBase2}/api/library/items?${params}`);
        request.withCredentials = true;
        request.responseType = "json";
        request.setRequestHeader("Content-Type", "application/octet-stream");
        request.setRequestHeader("X-Chat-Request", "1");
        request.setRequestHeader("X-Chat-Session", owner.id);
        if (progress) {
          request.upload.addEventListener("progress", (event) => {
            if (event.lengthComputable) progress(event.total ? event.loaded / event.total : 1);
          });
          request.upload.addEventListener("load", () => progress(1));
        }
        request.addEventListener("load", () => {
          if (request.status === 201) resolve();
          else reject(requestError(request.status, request.response));
        });
        request.addEventListener("error", () => reject(new LibraryError(0, void 0, "\u8FDE\u63A5\u5DF2\u65AD\u5F00\uFF0C\u4FDD\u5B58\u7ED3\u679C\u5C1A\u672A\u786E\u8BA4\uFF0C\u53EF\u4EE5\u91CD\u8BD5\u3002")));
        request.addEventListener("abort", () => reject(new DOMException("Upload cancelled", "AbortError")));
        signal.addEventListener("abort", abort, { once: true });
        request.send(upload.body);
      }).finally(() => signal.removeEventListener("abort", abort));
    }
    async function saveUpload(owner, upload, request, progress) {
      try {
        await transferRequest(owner, upload, request, progress);
        requireCurrent(owner);
        status2.textContent = `\u5DF2\u4FDD\u5B58 ${upload.name}`;
        void loadItems();
      } catch (error) {
        if (owner === session) {
          const cancelled = error instanceof DOMException && error.name === "AbortError";
          if (error instanceof LibraryError && ["session_changed", "unauthenticated"].includes(error.code ?? "")) {
            onSessionFailure(error.code);
          } else if (cancelled || error instanceof LibraryError && (error.status === 0 || error.status >= 500)) {
            void loadItems();
          }
        }
        throw error;
      }
    }
    async function startTransfer(owner, transfer) {
      requireCurrent(owner);
      const request = new XMLHttpRequest();
      transfer.request = request;
      transfer.progress.removeAttribute("value");
      updateTransfer(transfer, "uploading", "\u6B63\u5728\u4E0A\u4F20\u2026");
      try {
        await saveUpload(owner, transfer, request, (ratio) => {
          if (owner !== session || transfer.phase !== "uploading") return;
          transfer.progress.value = ratio;
          if (ratio >= 1) updateTransfer(transfer, "saving", "\u6B63\u5728\u4FDD\u5B58\u2026");
          else transfer.status.textContent = `${Math.floor(100 * ratio)}%`;
        });
        removeTransfer(transfer);
      } catch (error) {
        if (owner === session) {
          const cancelled = error instanceof DOMException && error.name === "AbortError";
          updateTransfer(transfer, "idle", cancelled ? "\u5DF2\u53D6\u6D88\u4E0A\u4F20\uFF0C\u53EF\u4EE5\u91CD\u8BD5\u3002" : failure(error));
        }
        throw error;
      } finally {
        transfer.request = void 0;
      }
    }
    function prepareUpload(owner, kind, name, body) {
      requireCurrent(owner);
      if (kind === "file" && (!name.trim() || new TextEncoder().encode(name).byteLength > 255 || /[/\\\u0000-\u001f\u007f]/.test(name))) {
        throw new LibraryError(0, void 0, "\u540D\u79F0\u4E0D\u80FD\u4E3A\u7A7A\uFF0C\u4E0D\u5F97\u8D85\u8FC7 255 \u5B57\u8282\u6216\u5305\u542B\u659C\u6760\u548C\u63A7\u5236\u5B57\u7B26\u3002");
      }
      const limit = kind === "file" ? limits?.max_file_bytes : limits?.max_text_bytes;
      if (limit !== void 0 && body.size > limit) {
        throw new LibraryError(0, void 0, `${name} \u8D85\u8FC7 ${formatSize(limit)} \u4E0A\u9650\u3002`);
      }
      const requestId = Array.from(crypto.getRandomValues(new Uint8Array(16)), (byte) => byte.toString(16).padStart(2, "0")).join("");
      return { kind, name, body, requestId };
    }
    function queueTransfer(owner, kind, name, body) {
      const upload = prepareUpload(owner, kind, name, body);
      const row = document.createElement("li");
      const label = document.createElement("strong");
      label.textContent = name;
      const progress = document.createElement("progress");
      progress.max = 1;
      progress.setAttribute("aria-label", `${name} \u4E0A\u4F20\u8FDB\u5EA6`);
      const state = document.createElement("span");
      state.className = "library-muted";
      state.setAttribute("role", "status");
      state.tabIndex = -1;
      const cancel = libraryButton("\u53D6\u6D88", "text-button", () => {
        if (transfer.phase === "uploading") transfer.request?.abort();
      });
      cancel.setAttribute("aria-label", `\u53D6\u6D88 ${name}`);
      const retry = libraryButton("\u91CD\u8BD5", "text-button", () => void startTransfer(owner, transfer).catch(() => {
      }));
      retry.setAttribute("aria-label", `\u91CD\u8BD5 ${name}`);
      const remove = libraryButton("\u79FB\u9664", "text-button", () => removeTransfer(transfer));
      remove.setAttribute("aria-label", `\u79FB\u9664 ${name}`);
      const actions = document.createElement("div");
      actions.className = "library-item-actions";
      actions.append(cancel, retry, remove);
      const main = document.createElement("div");
      main.className = "library-item-description";
      main.append(label, progress, state);
      row.append(itemIcon(kind), main, actions);
      const transfer = { ...upload, row, progress, status: state, cancel, retry, remove, phase: "idle" };
      transfers.add(transfer);
      transfersList.append(row);
      transfersPanel.hidden = false;
      return startTransfer(owner, transfer);
    }
    function queueFiles(selected) {
      const owner = session;
      if (!owner || page.hidden) return;
      status2.textContent = "";
      for (const file of selected) {
        try {
          void queueTransfer(owner, "file", file.name, file).catch(() => {
          });
        } catch (error) {
          reportError(owner, error);
        }
      }
    }
    async function shareItem(item) {
      const owner = session;
      if (!owner || page.hidden || shareDialog.open) return;
      clearShare();
      const action = { owner, item };
      shareRequest = action;
      $("#library-share-name").textContent = item.name;
      const effective = item.access_override ?? defaultAccess;
      $("#library-share-access-hint").textContent = effective ? `\u8BBF\u95EE\u8303\u56F4\uFF1A${accessLabel(effective)}` : "";
      shareStatus.textContent = "\u6B63\u5728\u8BFB\u53D6\u5206\u4EAB\u94FE\u63A5\u2026";
      shareDialog.showModal();
      try {
        const response = await ownerRequest(owner, `/api/library/share?${new URLSearchParams({ id: item.id })}`);
        const { share } = await response.json();
        if (shareRequest !== action || !shareDialog.open) return;
        shareStatus.textContent = "";
        if (share) useSavedShare(share);
        shareSave.disabled = false;
      } catch (error) {
        if (shareRequest === action && shareDialog.open) reportError(owner, error, shareStatus);
      }
    }
    async function createShareLink() {
      const action = shareRequest;
      if (!action || shareSave.disabled) return;
      const { owner, item } = action;
      shareSave.disabled = true;
      shareStatus.textContent = "\u6B63\u5728\u751F\u6210\u5206\u4EAB\u94FE\u63A5\u2026";
      try {
        const response = await ownerRequest(owner, "/api/library/share", { id: item.id });
        const share = await response.json();
        if (shareRequest !== action || !shareDialog.open) return;
        useSavedShare(share);
      } catch (error) {
        if (shareRequest === action && shareDialog.open) reportError(owner, error, shareStatus);
      } finally {
        if (shareRequest === action && shareDialog.open) shareSave.disabled = false;
      }
    }
    function useSavedShare(shared) {
      clearShareLink();
      $("#library-share-access-hint").textContent = `\u8BBF\u95EE\u8303\u56F4\uFF1A${accessLabel(shared.access)}`;
      const origins = shareOrigins(shared, apiBase2);
      const initial = origins[0];
      if (!initial) {
        shareStatus.textContent = "\u65E0\u6CD5\u786E\u5B9A\u5206\u4EAB\u5730\u5740\u3002\u8BF7\u4ECE\u53EF\u8BBF\u95EE\u7684 Library \u7F51\u7AD9\u91CD\u65B0\u5206\u4EAB\u3002";
        return;
      }
      shareOriginSelect.replaceChildren(...origins.map((origin) => new Option(origin.origin, origin.origin)));
      shareOriginsField.hidden = origins.length < 2;
      shareOriginSelect.onchange = () => {
        const selected = origins.find((origin) => origin.origin === shareOriginSelect.value);
        if (selected) void setShareLink(selected, shared.token);
      };
      shareExpiration.title = `${dateFormat.format(shared.expires_at)} \u5230\u671F`;
      shareTime = remainingTime(shared.expires_at, shared.server_now);
      shareExpiration.textContent = shareExpiration.title;
      shareOriginSelect.disabled = false;
      shareLink.disabled = false;
      copyShareLink.disabled = copyingShare;
      shareContent.hidden = false;
      shareSave.hidden = true;
      if (shareTime) {
        stopShareCountdown = countdown(() => {
          if (!shareDialog.open || !shareTime) return false;
          const remaining = shareTime();
          shareExpiration.textContent = formatRemaining(remaining);
          if (remaining > 0) return true;
          expireShare();
          return false;
        });
      }
      void setShareLink(initial, shared.token);
    }
    function expireShare() {
      ++shareVersion;
      stopShareCountdown?.();
      shareExpiration.textContent = "\u5DF2\u5230\u671F";
      shareOriginSelect.disabled = true;
      shareLink.disabled = true;
      copyShareLink.disabled = true;
      shareCode.hidden = true;
      shareCode.removeAttribute("src");
      shareQrStatus.textContent = "";
      shareStatus.textContent = "\u5206\u4EAB\u94FE\u63A5\u5DF2\u5230\u671F\u3002";
      shareSave.textContent = "\u91CD\u65B0\u751F\u6210\u94FE\u63A5";
      shareSave.hidden = false;
    }
    async function setShareLink(origin, token) {
      if (shareTime && shareTime() <= 0) {
        expireShare();
        return;
      }
      const version = ++shareVersion;
      const url = new URL(`/${sharedPrefix}${token}`, origin).href;
      shareLink.value = url;
      shareStatus.textContent = "";
      shareQrStatus.textContent = "";
      shareCode.hidden = true;
      shareCode.removeAttribute("src");
      shareLocal.hidden = !localShareOrigin(origin);
      if (!shareLocal.hidden) return;
      try {
        tools ?? (tools = await import(toolsPath));
        const code = await tools.makeLibraryQrCode(url);
        if (shareVersion !== version || !shareDialog.open) return;
        if (shareTime && shareTime() <= 0) {
          expireShare();
          return;
        }
        shareCode.src = code;
        shareCode.hidden = false;
      } catch {
        if (shareVersion === version && shareDialog.open) shareQrStatus.textContent = "\u65E0\u6CD5\u751F\u6210\u4E8C\u7EF4\u7801\uFF0C\u53EF\u4EE5\u76F4\u63A5\u590D\u5236\u94FE\u63A5\u3002";
      }
    }
    function clearShareLink() {
      ++shareVersion;
      stopShareCountdown?.();
      stopShareCountdown = void 0;
      shareTime = void 0;
      shareContent.hidden = true;
      shareOriginsField.hidden = true;
      shareOriginSelect.replaceChildren();
      shareOriginSelect.onchange = null;
      shareCode.hidden = true;
      shareCode.removeAttribute("src");
      shareLocal.hidden = true;
      shareLink.value = "";
      shareStatus.textContent = "";
      shareQrStatus.textContent = "";
      shareExpiration.textContent = "";
      shareExpiration.removeAttribute("title");
    }
    function clearShare() {
      shareRequest = void 0;
      clearShareLink();
      shareSave.textContent = "\u751F\u6210\u94FE\u63A5";
      shareSave.disabled = true;
      shareSave.hidden = false;
      $("#library-share-name").textContent = "";
      $("#library-share-access-hint").textContent = "";
    }
    function showPermissions(item) {
      const owner = session;
      if (!owner || !defaultAccess || page.hidden || permissionDialog.open) return;
      permissionTarget = { owner, item };
      $("#library-permission-title").textContent = item ? "\u9879\u76EE\u6743\u9650" : "\u6743\u9650\u8BBE\u7F6E";
      const name = $("#library-permission-item");
      name.textContent = item?.name ?? "";
      name.hidden = !item;
      $("#library-permission-label").textContent = item ? "\u8BBF\u95EE\u8303\u56F4" : "\u9ED8\u8BA4\u8BBF\u95EE\u8303\u56F4";
      const choices = [new Option(accessLabel("owner"), "owner"), new Option(accessLabel("public"), "public")];
      if (item) choices.unshift(new Option(`\u8DDF\u968F Library \u9ED8\u8BA4\u6743\u9650\uFF08${accessLabel(defaultAccess)}\uFF09`, "default"));
      permissionAccess.replaceChildren(...choices);
      permissionAccess.value = item ? item.access_override ?? "default" : defaultAccess;
      permissionAccess.disabled = false;
      permissionSave.disabled = false;
      permissionStatus.textContent = "";
      $("#library-permission-hint").textContent = item ? "\u8BBF\u95EE\u8303\u56F4\u6539\u53D8\u540E\uFF0C\u6B64\u9879\u76EE\u4E4B\u524D\u7684\u94FE\u63A5\u4F1A\u5931\u6548\u3002" : "\u9ED8\u8BA4\u6743\u9650\u9002\u7528\u4E8E\u672A\u5355\u72EC\u8BBE\u7F6E\u7684\u9879\u76EE\u3002\u8BBF\u95EE\u8303\u56F4\u6539\u53D8\u540E\uFF0C\u8FD9\u4E9B\u9879\u76EE\u4E4B\u524D\u7684\u94FE\u63A5\u4F1A\u5931\u6548\u3002";
      permissionDialog.showModal();
    }
    async function savePermissions() {
      const target = permissionTarget;
      if (!target || permissionSave.disabled) return;
      const { owner, item } = target;
      const access = permissionAccess.value === "default" ? null : permissionAccess.value;
      permissionAccess.disabled = permissionSave.disabled = true;
      permissionStatus.textContent = "\u6B63\u5728\u4FDD\u5B58\u2026";
      try {
        if (item) {
          const result = await ownerRequest(owner, "/api/library/item/access", { id: item.id, access });
          const { access_override } = await result.json();
          if (permissionTarget !== target || !permissionDialog.open) return;
          item.access_override = access_override;
        } else {
          const result = await ownerRequest(owner, "/api/library/settings", { default_access: access });
          const data = await result.json();
          if (permissionTarget !== target || !permissionDialog.open) return;
          defaultAccess = data.default_access;
        }
        permissionDialog.close();
        status2.textContent = "\u6743\u9650\u8BBE\u7F6E\u5DF2\u4FDD\u5B58\u3002";
        if (listRequest) void loadItems();
      } catch (error) {
        if (permissionTarget === target && permissionDialog.open) reportError(owner, error, permissionStatus);
      } finally {
        if (permissionTarget === target && permissionDialog.open) permissionAccess.disabled = permissionSave.disabled = false;
      }
    }
    function showDelete(item) {
      if (!session || page.hidden || deleteDialog2.open || deleteRequest) return;
      deleting = item;
      $("#library-delete-name").textContent = item.name;
      $("#library-delete-status").textContent = "";
      deleteDialog2.showModal();
    }
    async function addPdf(kind) {
      const owner = session;
      if (!owner || page.hidden || pdfOpening) return;
      const action = {};
      pdfOpening = action;
      try {
        tools ?? (tools = await import(toolsPath));
        if (owner !== session || page.hidden || pdfOpening !== action) return;
        const uploads = /* @__PURE__ */ new WeakMap();
        tools.openLibraryPdf(kind, async (file) => {
          const upload = uploads.get(file) ?? prepareUpload(owner, "file", file.name, file);
          uploads.set(file, upload);
          await saveUpload(owner, upload, new XMLHttpRequest());
        });
      } catch (error) {
        reportError(owner, error);
      } finally {
        if (pdfOpening === action) pdfOpening = void 0;
      }
    }
    function clearList() {
      listRequest?.abort();
      listRequest = void 0;
      window.clearTimeout(searchTimer);
      stopListCountdown?.();
      stopListCountdown = void 0;
      itemExpirations.clear();
      list2.replaceChildren();
      list2.removeAttribute("aria-busy");
      listMessage.textContent = "";
      more.hidden = true;
      retryList.hidden = true;
      listLength = 0;
      next = null;
    }
    function close() {
      page.hidden = true;
      navigation.removeAttribute("aria-current");
      clearList();
      shareDialog.close();
      clearShare();
      permissionDialog.close();
      permissionTarget = void 0;
      $("#library-permission-item").textContent = "";
      permissionStatus.textContent = "";
      deleteDialog2.close();
      deleting = void 0;
      $("#library-delete-name").textContent = "";
      $("#library-delete-status").textContent = "";
      textDialog.close();
      textForm.reset();
      $("#library-text-status").textContent = "";
      previewDialog.close();
      clearPreview();
      pdfOpening = void 0;
      tools?.closeLibraryPdf();
      dragDepth = 0;
      dropzone.classList.remove("is-dragging");
    }
    function setSession(id) {
      session?.controller.abort();
      session = id ? { id, controller: new AbortController() } : void 0;
      transfers.clear();
      transfersList.replaceChildren();
      transfersPanel.hidden = true;
      files.value = "";
      search.value = "";
      status2.textContent = "";
      limits = void 0;
      defaultAccess = void 0;
      permissions.disabled = true;
      retention.textContent = "";
      retention.hidden = true;
      quota.textContent = "";
      quota.hidden = true;
      fileLimit.textContent = "";
      fileLimit.hidden = true;
      textLimit.textContent = "";
      textLimit.hidden = true;
      deleteRequest = void 0;
      $('#library-delete-form button[type="submit"]').disabled = false;
      close();
    }
    $("#library-choose-files").addEventListener("click", () => files.click());
    files.addEventListener("change", () => {
      if (files.files) queueFiles(files.files);
      files.value = "";
    });
    dropzone.addEventListener("dragenter", (event) => {
      if (!event.dataTransfer?.types.includes("Files")) return;
      event.preventDefault();
      ++dragDepth;
      dropzone.classList.add("is-dragging");
    });
    dropzone.addEventListener("dragover", (event) => {
      if (!event.dataTransfer?.types.includes("Files")) return;
      event.preventDefault();
      event.dataTransfer.dropEffect = "copy";
    });
    dropzone.addEventListener("dragleave", () => {
      dragDepth = Math.max(0, dragDepth - 1);
      if (!dragDepth) dropzone.classList.remove("is-dragging");
    });
    dropzone.addEventListener("drop", (event) => {
      if (!event.dataTransfer?.types.includes("Files")) return;
      event.preventDefault();
      dragDepth = 0;
      dropzone.classList.remove("is-dragging");
      queueFiles(event.dataTransfer.files);
    });
    search.addEventListener("input", () => {
      clearList();
      searchTimer = window.setTimeout(() => void loadItems(), 180);
    });
    retryList.addEventListener("click", () => void loadItems());
    more.addEventListener("click", () => void loadItems(true));
    for (const dialog of [textDialog, previewDialog, shareDialog, deleteDialog2, permissionDialog]) {
      dialog.querySelector("[data-library-close]")?.addEventListener("click", () => dialog.close());
    }
    previewDialog.addEventListener("close", () => {
      if (!previewDialog.open) clearPreview();
    });
    $("#library-save-text").addEventListener("click", () => {
      $("#library-text-status").textContent = "";
      textDialog.showModal();
    });
    textDialog.addEventListener("close", () => textForm.reset());
    textForm.addEventListener("submit", (event) => {
      event.preventDefault();
      const owner = session;
      if (!owner || page.hidden) return;
      const text = $("#library-text-form textarea").value;
      if (!text.trim()) {
        $("#library-text-status").textContent = "\u8BF7\u8F93\u5165\u8981\u4FDD\u5B58\u7684\u6587\u672C\u3002";
        return;
      }
      try {
        void queueTransfer(owner, "text", "\u6587\u672C", new Blob([text])).catch(() => {
        });
        textDialog.close();
      } catch (error) {
        reportError(owner, error, $("#library-text-status"));
      }
    });
    shareDialog.addEventListener("close", () => {
      if (!shareDialog.open) clearShare();
    });
    shareSave.addEventListener("click", () => void createShareLink());
    permissions.addEventListener("click", () => showPermissions());
    permissionDialog.addEventListener("close", () => {
      if (!permissionDialog.open) permissionTarget = void 0;
    });
    permissionForm.addEventListener("submit", (event) => {
      event.preventDefault();
      void savePermissions();
    });
    copyShareLink.addEventListener("click", async () => {
      const version = shareVersion;
      if (copyShareLink.disabled || !shareLink.value) return;
      if (shareTime && shareTime() <= 0) {
        expireShare();
        return;
      }
      copyingShare = copyShareLink.disabled = true;
      try {
        await clipboardText(shareLink.value);
        if (shareVersion === version && shareDialog.open) shareStatus.textContent = "\u5DF2\u590D\u5236\u94FE\u63A5\u3002";
      } catch {
        if (shareVersion !== version || !shareDialog.open) return;
        shareStatus.textContent = "\u65E0\u6CD5\u8BBF\u95EE\u526A\u8D34\u677F\uFF0C\u8BF7\u9009\u62E9\u94FE\u63A5\u590D\u5236\u3002";
        shareLink.select();
      } finally {
        copyingShare = false;
        copyShareLink.disabled = !!shareTime && shareTime() <= 0;
      }
    });
    deleteForm.addEventListener("submit", async (event) => {
      event.preventDefault();
      const owner = session;
      const item = deleting;
      if (!owner || page.hidden || !item || deleteRequest) return;
      const button2 = $('#library-delete-form button[type="submit"]');
      const action = {};
      deleteRequest = action;
      button2.disabled = true;
      const feedback2 = $("#library-delete-status");
      feedback2.textContent = "\u6B63\u5728\u5220\u9664\u2026";
      try {
        await ownerRequest(owner, "/api/library/delete", { id: item.id });
        requireCurrent(owner);
        deleteDialog2.close();
        status2.textContent = `\u5DF2\u5220\u9664 ${item.name}`;
        await loadItems();
        if (owner === session && !page.hidden) search.focus({ preventScroll: true });
      } catch (error) {
        if (owner !== session) return;
        reportError(owner, error, deleteDialog2.open ? feedback2 : status2);
      } finally {
        if (deleteRequest === action) {
          deleteRequest = void 0;
          button2.disabled = false;
        }
      }
    });
    for (const button2 of page.querySelectorAll("[data-library-pdf]")) {
      button2.addEventListener("click", () => void addPdf(button2.dataset.libraryPdf === "image" ? "image" : "pdf"));
    }
    return {
      open() {
        if (!session || !page.hidden) return;
        page.hidden = false;
        navigation.setAttribute("aria-current", "page");
        title.focus({ preventScroll: true });
        $("#library-scroll").scrollTop = 0;
        void loadItems();
      },
      close,
      setSession,
      isOpen: () => !page.hidden,
      hasActivity: () => !page.hidden || transfers.size > 0
    };
  }
  function isLibraryShareLocation() {
    return location.pathname === "/" && location.hash.startsWith(sharedPrefix);
  }
  function openLibraryReceiver(apiBase2, openLogin) {
    const page = $("#library-receiver");
    const title = $("#library-receiver-title");
    const details = $("#library-receiver-details");
    const status2 = $("#library-receiver-status");
    const action = $("#library-receiver-action");
    const login = $("#library-receiver-login");
    const token = location.hash.slice(sharedPrefix.length);
    const access = new AbortController();
    const expiry = document.createElement("span");
    let stopCountdown;
    page.hidden = false;
    document.title = "Chat \xB7 Library \u5206\u4EAB";
    login.addEventListener("click", openLogin);
    const expire = () => {
      stopCountdown?.();
      access.abort();
      expiry.textContent = "\u5DF2\u5230\u671F";
      status2.textContent = "\u5206\u4EAB\u94FE\u63A5\u5DF2\u5931\u6548\u3002";
      action.disabled = true;
    };
    const showError = (error) => {
      if (error instanceof LibraryError && (error.code === "share_login_required" || error.code === "share_access_denied")) {
        stopCountdown?.();
        access.abort();
        title.textContent = "Library \u5206\u4EAB";
        details.replaceChildren();
        details.hidden = true;
        action.hidden = true;
        const denied = error.code === "share_access_denied";
        status2.textContent = denied ? "\u5F53\u524D\u8D26\u53F7\u65E0\u6743\u67E5\u770B\u6B64\u5206\u4EAB\u3002" : "\u8BF7\u767B\u5F55\u6709\u8BBF\u95EE\u6743\u9650\u7684 Chat \u8D26\u53F7\u3002";
        login.textContent = denied ? "\u5207\u6362\u8D26\u53F7" : "\u767B\u5F55";
        login.hidden = false;
      } else if (error instanceof LibraryError && error.status === 404) {
        expire();
      } else {
        status2.textContent = failure(error);
      }
    };
    if (!/^[a-f0-9]{64}$/.test(token)) {
      showError(new LibraryError(404));
      return;
    }
    const base = `${apiBase2}/api/library/shared?token=${token}`;
    const readShare = (content) => fetch(content ? `${base}&download=1` : base, {
      credentials: "include",
      cache: "no-store",
      signal: access.signal
    }).then(requireSuccess);
    status2.textContent = "\u6B63\u5728\u8BFB\u53D6\u5206\u4EAB\u2026";
    void readShare(false).then((response) => response.json()).then(({ item, expires_at, server_now }) => {
      title.textContent = item.name;
      expiry.title = `${dateFormat.format(expires_at)} \u5230\u671F`;
      expiry.textContent = expiry.title;
      details.replaceChildren(`${itemDetails(item)} \xB7 `, expiry);
      details.hidden = false;
      status2.textContent = "";
      action.textContent = item.kind === "file" ? "\u4E0B\u8F7D\u6587\u4EF6" : "\u590D\u5236\u6587\u672C";
      action.hidden = false;
      const remaining = remainingTime(expires_at, server_now);
      const isExpired = () => !!remaining && remaining() <= 0;
      if (remaining) {
        stopCountdown = countdown(() => {
          const left = remaining();
          if (left <= 0) {
            expire();
            return false;
          }
          expiry.textContent = formatRemaining(left);
          return true;
        });
      }
      const requireUnexpired = () => {
        if (isExpired()) expire();
        access.signal.throwIfAborted();
      };
      action.addEventListener("click", async () => {
        if (isExpired()) expire();
        if (access.signal.aborted) return;
        status2.textContent = "";
        action.disabled = true;
        const content = readShare(true);
        try {
          if (item.kind === "file") {
            const blob = await (await content).blob();
            requireUnexpired();
            downloadBlob(blob, item.name);
          } else {
            await clipboardText(content.then(readText).then((text) => {
              requireUnexpired();
              return text;
            }));
            if (!access.signal.aborted) status2.textContent = "\u5DF2\u590D\u5236\u6587\u672C\u3002";
          }
        } catch (error) {
          if (!access.signal.aborted) showError(error);
        } finally {
          action.disabled = access.signal.aborted;
        }
      });
    }).catch(showError);
  }

  // src/theme.ts
  var THEME_KEY = "chat:theme";
  function readStoredTheme() {
    try {
      return localStorage.getItem(THEME_KEY) === "dark" ? "dark" : "light";
    } catch {
      return "light";
    }
  }
  function applyTheme(theme, instant = false) {
    if (instant) document.documentElement.classList.add("theme-switching");
    document.documentElement.dataset.theme = theme;
    const meta = document.querySelector('meta[name="theme-color"]');
    if (meta) meta.content = theme === "dark" ? "#0f1012" : "#ffffff";
    if (instant) {
      void document.documentElement.offsetHeight;
      document.documentElement.classList.remove("theme-switching");
    }
  }
  function syncToggleLabel(button2, theme) {
    const label = theme === "dark" ? "\u5207\u6362\u6D45\u8272\u6A21\u5F0F" : "\u5207\u6362\u6DF1\u8272\u6A21\u5F0F";
    button2.title = label;
    button2.setAttribute("aria-label", label);
    button2.setAttribute("aria-pressed", String(theme === "dark"));
  }
  function initTheme() {
    const theme = readStoredTheme();
    applyTheme(theme);
    return theme;
  }
  function bindThemeToggle(...buttons) {
    let theme = initTheme();
    const syncAll = () => {
      for (const button2 of buttons) syncToggleLabel(button2, theme);
    };
    syncAll();
    for (const button2 of buttons) {
      button2.addEventListener("click", () => {
        theme = theme === "dark" ? "light" : "dark";
        applyTheme(theme, true);
        syncAll();
        try {
          localStorage.setItem(THEME_KEY, theme);
        } catch {
        }
      });
    }
  }

  // src/turnstile.ts
  var loading;
  function loadTurnstile() {
    loading ?? (loading = new Promise((resolve, reject) => {
      const script = document.createElement("script");
      const failed = () => {
        clearTimeout(timeout);
        script.remove();
        reject(new Error("\u65E0\u6CD5\u52A0\u8F7D\u4EBA\u673A\u9A8C\u8BC1\uFF0C\u8BF7\u91CD\u8BD5\u3002"));
      };
      const timeout = window.setTimeout(failed, 1e4);
      const ready = () => {
        const api2 = window.turnstile;
        if (!api2 || typeof api2.render !== "function") {
          failed();
          return;
        }
        clearTimeout(timeout);
        resolve(api2);
      };
      if (window.turnstile && typeof window.turnstile.render === "function") {
        ready();
        return;
      }
      script.src = "https://challenges.cloudflare.com/turnstile/v0/api.js?render=explicit";
      script.async = true;
      script.onload = ready;
      script.onerror = failed;
      document.head.append(script);
    }).catch((error) => {
      loading = void 0;
      throw error;
    }));
    return loading;
  }

  // src/app.ts
  var host = window.location.hostname || "localhost";
  var localAssetPreview = location.protocol === "http:" && location.port === "8000" && ["localhost", "127.0.0.1", "[::1]"].includes(host);
  var apiBase = location.protocol !== "file:" && !localAssetPreview ? location.origin : `http://${host.includes(":") ? `[${host.replace(/^\[|\]$/g, "")}]` : host}:53411`;
  var library = bindLibrary(apiBase, handleSessionFailure);
  var librarySessionUpdates = typeof BroadcastChannel === "function" ? new BroadcastChannel("chat:library-session") : void 0;
  var shell = $(".app-shell");
  var workspace = $("#workspace");
  var list = $("#conversation-list");
  var messagesElement = $("#messages");
  var prompt = $("#prompt");
  var maxPromptLength = 2e4;
  var touchInput = window.matchMedia("(pointer: coarse)");
  var deleteDialog = $("#delete-conversation-dialog");
  var authDialog = $("#auth-dialog");
  var sendButton = $("#send");
  var filePicker = $("#chat-file-picker");
  var addFilesButton = $("#chat-add-files");
  var attachmentDrafts = new AttachmentDrafts($("#chat-attachments"), $("#chat-attachment-notice"), {
    async upload(file, requestId, signal) {
      const query = new URLSearchParams({ name: file.name, request_id: requestId });
      const result = await requestJson(`/api/chat/attachments?${query}`, {
        method: "POST",
        body: file,
        signal,
        headers: { ...apiHeaders(true), "Content-Type": "application/octet-stream" }
      });
      return result.attachment;
    },
    async extract(id, signal) {
      return (await api("/api/chat/attachments/extract", { id }, signal)).attachment;
    },
    async discard(id) {
      await api("/api/chat/attachments/discard", { id });
    },
    url: (id) => `${apiBase}/api/chat/attachments/content?${new URLSearchParams({ id })}`
  }, makeId, () => updateComposer());
  var status = $("#status");
  var retryButton = $("#retry");
  var modelSelect = $("#model-select");
  var modelMenu = $("#model-menu");
  var modelOptions = $("#model-options");
  var modelOptionsToggle = $("#model-options-toggle");
  var effortOptions = $("#effort-options");
  var effortControl = $("#effort-control");
  var effortSlider = $("#effort-slider");
  var stopButton = $("#stop");
  var models = [];
  var modelError = "";
  var defaultModel = null;
  var defaultReasoningEffort;
  var choosingModel = false;
  var streamFrame = null;
  var streamElement = null;
  var scrollArea = $("#conversation-scroll");
  var jumpToLatestButton = $("#jump-to-latest");
  var latestReply;
  var pending = /* @__PURE__ */ new Map();
  var pendingSends = /* @__PURE__ */ new Map();
  var pendingReplyActions = /* @__PURE__ */ new Map();
  var selectingBranches = /* @__PURE__ */ new Set();
  var failures = /* @__PURE__ */ new Map();
  var notices = /* @__PURE__ */ new Map();
  var drafts = /* @__PURE__ */ new Map();
  var draftStoragePrefix = "chat:draft:";
  var messageViews = /* @__PURE__ */ new WeakMap();
  var conversationMessageViews = /* @__PURE__ */ new WeakMap();
  var streamViews = /* @__PURE__ */ new WeakMap();
  var turnViews = /* @__PURE__ */ new WeakMap();
  var activeTurnByConversation = /* @__PURE__ */ new Map();
  var expandedReasoning = /* @__PURE__ */ new WeakMap();
  var conversations = [];
  var activeId = null;
  var historyError = "";
  var currentUser = null;
  var currentSessionId;
  var authEpoch = 0;
  var tokenUsageRequest = 0;
  var authMode = "login";
  var nextHistory = null;
  var polling = /* @__PURE__ */ new Map();
  var conversationErrors = /* @__PURE__ */ new Map();
  var latestRefresh = /* @__PURE__ */ new WeakMap();
  var conversationLoad = null;
  var formError = "";
  var creatingConversation = null;
  var newDraftVersion = 0;
  var createError = "";
  var accountView = "home";
  var accountViewVersion = 0;
  var logoutAllReturnView = "home";
  var selectedDevice = null;
  var deviceSessions = [];
  var devicesCursor = "0";
  var devicesLoading = false;
  var emailVerifiedUntil = 0;
  var emailVerificationTimer;
  function icon(name) {
    const svg = document.createElementNS("http://www.w3.org/2000/svg", "svg");
    svg.setAttribute("aria-hidden", "true");
    const use = document.createElementNS("http://www.w3.org/2000/svg", "use");
    use.setAttribute("href", `#icon-${name}`);
    svg.append(use);
    return svg;
  }
  var ApiError = class extends Error {
    constructor(message, code, status2) {
      super(message);
      __publicField(this, "code", code);
      __publicField(this, "status", status2);
    }
  };
  function errorCode(error) {
    return error instanceof ApiError ? error.code : void 0;
  }
  function errorMessage(error) {
    return error instanceof Error ? error.message : "\u8BF7\u6C42\u5931\u8D25\uFF0C\u8BF7\u7A0D\u540E\u91CD\u8BD5\u3002";
  }
  function errorPayload(data) {
    if (typeof data !== "object" || data === null) return {};
    return {
      code: "code" in data && typeof data.code === "string" ? data.code : void 0,
      error: "error" in data && typeof data.error === "string" ? data.error : void 0,
      recoverAt: "recover_at" in data && typeof data.recover_at === "number" ? data.recover_at : void 0
    };
  }
  var numberFormat = new Intl.NumberFormat("zh-CN");
  var quotaTimeFormat = new Intl.DateTimeFormat("zh-CN", {
    month: "numeric",
    day: "numeric",
    hour: "2-digit",
    minute: "2-digit",
    hourCycle: "h23",
    timeZone: "Asia/Singapore"
  });
  function quotaRecovery(recoverAt) {
    return `\u9884\u8BA1 ${quotaTimeFormat.format(recoverAt)} \u6062\u590D\uFF08\u65B0\u52A0\u5761\u65F6\u95F4\uFF09`;
  }
  function isQuotaRejection(code) {
    return code === "personal_token_quota_exceeded" || code === "site_token_quota_exceeded";
  }
  function generationError(data, status2) {
    const { code, error, recoverAt } = errorPayload(data);
    let message = error || "\u751F\u6210\u5931\u8D25\uFF0C\u8BF7\u91CD\u8BD5\u3002";
    if (isQuotaRejection(code) && recoverAt !== void 0) message += quotaRecovery(recoverAt) + "\u3002";
    return new ApiError(message, code || "generation_failed", status2);
  }
  function requiresChatCredential(error) {
    return error.status === 403 && error.code === "chat_credential_required";
  }
  function renderTokenUsage(snapshot, placeholder) {
    for (const scope of ["personal", "site"]) {
      const usage = snapshot?.[scope];
      $(`#${scope}-token-usage`).textContent = usage ? `${numberFormat.format(usage.confirmed_tokens)} / ${numberFormat.format(usage.limit)}` : placeholder;
      const bar = document.querySelector(`#${scope}-token-bar`);
      if (bar) {
        const ratio = usage && usage.limit > 0 ? Math.min(1, Math.max(0, usage.confirmed_tokens / usage.limit)) : 0;
        bar.style.width = `${Math.round(ratio * 100)}%`;
        bar.classList.toggle("is-warn", ratio >= 0.8 && ratio < 1);
        bar.classList.toggle("is-full", ratio >= 1);
      }
      const details = $(`#${scope}-token-usage-details`);
      const messages = [];
      if (usage?.missing_usage) messages.push("\u90E8\u5206\u8C03\u7528\u7528\u91CF\u7F3A\u62A5");
      if (usage?.recover_at) messages.push(quotaRecovery(usage.recover_at));
      details.textContent = messages.join("\u3002");
      details.hidden = messages.length === 0;
    }
  }
  async function refreshTokenUsage() {
    if (!currentUser) return;
    const epoch = authEpoch;
    const request = ++tokenUsageRequest;
    try {
      const snapshot = await api("/api/token-usage");
      if (epoch === authEpoch && request === tokenUsageRequest) renderTokenUsage(snapshot, "");
    } catch {
      if (epoch === authEpoch && request === tokenUsageRequest) renderTokenUsage(void 0, "\u6682\u4E0D\u53EF\u7528");
    }
  }
  window.addEventListener("focus", () => void refreshTokenUsage());
  function draftSessionPrefix(sessionId) {
    return `${draftStoragePrefix}${sessionId}:`;
  }
  function readDraft(id) {
    const cached = drafts.get(id);
    if (cached !== void 0 || !currentSessionId) return cached ?? "";
    try {
      return sessionStorage.getItem(draftSessionPrefix(currentSessionId) + (id ?? "new")) ?? "";
    } catch {
      return "";
    }
  }
  function writeDraft(id, text) {
    if (text && drafts.get(id) === text) return;
    drafts.set(id, text);
    try {
      if (currentSessionId) {
        const key = draftSessionPrefix(currentSessionId) + (id ?? "new");
        sessionStorage.removeItem(key);
        if (text) sessionStorage.setItem(key, text);
      }
      if (!text) drafts.delete(id);
    } catch {
    }
  }
  function clearStoredDrafts(keepSessionId) {
    try {
      const storage = sessionStorage;
      const keepPrefix = keepSessionId ? draftSessionPrefix(keepSessionId) : void 0;
      for (let i = storage.length - 1; i >= 0; i -= 1) {
        const key = storage.key(i);
        if (key?.startsWith(draftStoragePrefix) && (!keepPrefix || !key.startsWith(keepPrefix))) storage.removeItem(key);
      }
    } catch {
    }
  }
  function matchingPendingSend(id, text = prompt.value.trim()) {
    if (!id) return void 0;
    const send = pendingSends.get(id);
    return send && send.content === text && selectionsKey(send.attachments) === selectionsKey(attachmentDrafts.items(id)) ? send : void 0;
  }
  function clearConfirmedSend(id, send) {
    if (pendingSends.get(id) === send) pendingSends.delete(id);
    attachmentDrafts.confirmed(id, send.attachments);
    if (readDraft(id) === send.raw) writeDraft(id, "");
    if (activeId === id && prompt.value === send.raw) {
      prompt.value = "";
      resizePrompt();
    }
  }
  function unsavedFailureMessage(error) {
    if (error instanceof TypeError || errorCode(error) === "stream_incomplete") {
      return "\u8FDE\u63A5\u5DF2\u65AD\u5F00\uFF0C\u4FDD\u5B58\u7ED3\u679C\u5C1A\u672A\u786E\u8BA4\uFF0C\u53EF\u7528\u539F\u8BF7\u6C42\u91CD\u8BD5\u3002";
    }
    return errorMessage(error);
  }
  function apiHeaders(write, bindSession = true) {
    const headers = write ? { "Content-Type": "application/json", "X-Chat-Request": "1" } : {};
    if (bindSession && currentSessionId) headers["X-Chat-Session"] = currentSessionId;
    return headers;
  }
  function handleSessionFailure(code) {
    if (!currentUser) return;
    if (code === "session_changed") signedOut("\u767B\u5F55\u4F1A\u8BDD\u5DF2\u53D8\u5316\uFF0C\u8BF7\u5237\u65B0\u9875\u9762\u4EE5\u4F7F\u7528\u5F53\u524D\u8D26\u53F7\u3002");
    if (code === "unauthenticated") signedOut("\u767B\u5F55\u5DF2\u8FC7\u671F\uFF0C\u8BF7\u91CD\u65B0\u767B\u5F55\u3002");
  }
  async function api(path, body, signal) {
    return requestJson(path, {
      method: body === void 0 ? "GET" : "POST",
      headers: apiHeaders(body !== void 0, path !== "/api/auth/config"),
      body: body === void 0 ? void 0 : JSON.stringify(body),
      signal
    });
  }
  async function requestJson(path, options) {
    const epoch = authEpoch;
    const response = await fetch(`${apiBase}${path}`, { ...options, credentials: "include" });
    const data = await response.json().catch(() => ({}));
    if (path !== "/api/auth/config" && epoch !== authEpoch) throw new ApiError("\u8D26\u53F7\u5DF2\u5207\u6362\u3002", "session_changed", response.status);
    if (!response.ok) {
      const failure2 = errorPayload(data);
      handleSessionFailure(failure2.code);
      throw new ApiError(failure2.error || "\u8BF7\u6C42\u5931\u8D25\uFF0C\u8BF7\u7A0D\u540E\u91CD\u8BD5\u3002", failure2.code || "request_failed", response.status);
    }
    return data;
  }
  function feedback(target, message, success = false) {
    target.textContent = message;
    target.classList.toggle("success", success);
  }
  var authConfig;
  var authConfigRequest;
  var recoverSession = false;
  var authChallenge;
  var chatEntry = $("#chat-entry");
  var chatTurnstile = $("#chat-turnstile");
  var chatTurnstileStatus = $("#chat-turnstile-status");
  var chatTurnstileRetry = $("#chat-turnstile-retry");
  var chatCredentialUpdates = typeof BroadcastChannel === "function" ? new BroadcastChannel("chat:credential") : void 0;
  var sharedChatCredential = /* @__PURE__ */ Symbol("shared chat credential");
  var chatVerification;
  var chatCredentialEnabled = false;
  var chatCredentialTimer;
  function showChatVerification(message, retry = false) {
    chatTurnstile.hidden = false;
    chatTurnstile.classList.remove("checking");
    chatTurnstile.removeAttribute("aria-hidden");
    chatTurnstileStatus.textContent = message;
    chatTurnstileRetry.hidden = !retry;
  }
  function clearChatVerification() {
    chatVerification?.controller.abort();
    chatVerification = void 0;
    chatCredentialEnabled = false;
    clearTimeout(chatCredentialTimer);
    chatEntry.hidden = true;
    chatTurnstile.hidden = true;
  }
  function updateRegistrationAvailability() {
    const closed = authConfig?.registration_enabled === false;
    $("#auth-switch").hidden = authMode === "login" && closed;
    $("#auth-registration-closed").hidden = authMode !== "login" || !closed;
    $("#landing-cta").textContent = closed ? "\u767B\u5F55\u4F7F\u7528" : "\u521B\u5EFA\u8D26\u53F7";
    $("#landing-cta-note").hidden = !closed;
  }
  function loadAuthConfig(refresh = false) {
    if (authConfig && !refresh && !authConfigRequest) return Promise.resolve(authConfig);
    authConfigRequest ?? (authConfigRequest = api("/api/auth/config").then((config) => {
      authConfig = config;
      if (!config.registration_enabled && authMode === "register") setAuthMode("login");
      else updateRegistrationAvailability();
      updateAuthSubmit();
      return config;
    }).finally(() => {
      authConfigRequest = void 0;
    }));
    return authConfigRequest;
  }
  async function renewChatCredential(siteKey, signal, entry) {
    signal.throwIfAborted();
    let turnstile;
    let widgetId;
    let timeout;
    let cancel;
    try {
      const token = await new Promise((resolve, reject) => {
        cancel = () => reject(signal.reason);
        signal.addEventListener("abort", cancel, { once: true });
        const timedOut = () => reject(new Error("\u4EBA\u673A\u9A8C\u8BC1\u8D85\u65F6\uFF0C\u8BF7\u91CD\u8BD5\u3002"));
        timeout = window.setTimeout(timedOut, 12e4);
        void loadTurnstile().then((widget) => {
          signal.throwIfAborted();
          turnstile = widget;
          widgetId = widget.render($("#chat-turnstile-widget"), {
            sitekey: siteKey,
            action: "chat_credential",
            size: window.innerWidth < 360 ? "compact" : "flexible",
            appearance: entry ? "always" : "interaction-only",
            retry: "never",
            "before-interactive-callback": () => {
              if (!entry && !signal.aborted) showChatVerification("\u8BF7\u5B8C\u6210\u4EBA\u673A\u9A8C\u8BC1\u3002");
            },
            "refresh-expired": "manual",
            "refresh-timeout": "manual",
            "response-field": false,
            callback: resolve,
            "error-callback": () => {
              reject(new Error("\u4EBA\u673A\u9A8C\u8BC1\u5931\u8D25\uFF0C\u8BF7\u91CD\u8BD5\u3002"));
              return true;
            },
            "expired-callback": () => reject(new Error("\u4EBA\u673A\u9A8C\u8BC1\u5DF2\u8FC7\u671F\uFF0C\u8BF7\u91CD\u8BD5\u3002")),
            "timeout-callback": timedOut
          });
          if (entry) chatTurnstileStatus.textContent = "";
        }).catch(reject);
      });
      signal.throwIfAborted();
      if (!entry && !chatTurnstile.classList.contains("checking")) chatTurnstileStatus.textContent = "\u6B63\u5728\u6821\u9A8C\u2026";
      return await api("/api/auth/chat-credential", { turnstile_token: token }, signal);
    } finally {
      clearTimeout(timeout);
      if (cancel) signal.removeEventListener("abort", cancel);
      if (widgetId !== void 0) turnstile?.remove(widgetId);
    }
  }
  function scheduleChatCredentialCheck(expiresInMs) {
    clearTimeout(chatCredentialTimer);
    chatCredentialTimer = window.setTimeout(refreshChatCredential, Math.min(expiresInMs, 2147483647));
  }
  function useChatCredentialStatus(status2) {
    chatCredentialEnabled = status2.enabled;
    clearTimeout(chatCredentialTimer);
    if (!status2.enabled) return true;
    if (!status2.remaining_generations) return false;
    scheduleChatCredentialCheck(status2.expires_in_ms);
    return true;
  }
  async function adoptSharedChatCredential() {
    const verification = chatVerification;
    if (!verification?.renewing) return;
    const { signal } = verification.controller;
    try {
      const status2 = await api("/api/auth/chat-credential", void 0, signal);
      if (chatVerification === verification && !signal.aborted && useChatCredentialStatus(status2)) {
        verification.controller.abort(sharedChatCredential);
      }
    } catch {
    }
  }
  async function requestChatCredential(controller, entry) {
    const { signal } = controller;
    const status2 = await api("/api/auth/chat-credential", void 0, signal);
    signal.throwIfAborted();
    if (useChatCredentialStatus(status2)) return;
    if (chatVerification?.controller === controller) chatVerification.renewing = true;
    if (entry) {
      chatEntry.hidden = false;
      showChatVerification("\u6B63\u5728\u52A0\u8F7D\u4EBA\u673A\u9A8C\u8BC1\u2026");
    } else {
      chatTurnstile.classList.add("checking");
      chatTurnstile.setAttribute("aria-hidden", "true");
      chatTurnstile.hidden = false;
      chatTurnstileRetry.hidden = true;
    }
    const issued = await renewChatCredential(status2.site_key, signal, entry);
    signal.throwIfAborted();
    scheduleChatCredentialCheck(issued.expires_in * 1e3);
    chatCredentialUpdates?.postMessage(currentSessionId);
  }
  function checkChatCredential() {
    if (chatVerification) return chatVerification.promise;
    const controller = new AbortController();
    const { signal } = controller;
    const entry = Boolean(shell.hidden);
    if (entry) $("#chat-entry-content").append(chatTurnstile);
    const promise = requestChatCredential(controller, entry).catch((error) => {
      if (signal.reason === sharedChatCredential) return;
      if (!signal.aborted) {
        if (entry) chatEntry.hidden = false;
        showChatVerification(error instanceof TypeError ? "\u65E0\u6CD5\u8FDE\u63A5\u670D\u52A1\uFF0C\u8BF7\u91CD\u8BD5\u3002" : errorMessage(error), true);
      }
      throw error;
    }).then(() => {
      if (chatVerification?.controller === controller) chatTurnstile.hidden = true;
    }).finally(() => {
      if (chatVerification?.controller === controller) chatVerification = void 0;
    });
    chatVerification = { controller, promise, renewing: false };
    return promise;
  }
  function refreshChatCredential() {
    if (currentUser && chatCredentialEnabled && !shell.hidden && !document.hidden) {
      void checkChatCredential().catch(() => {
      });
    }
  }
  async function verifyChatForRequest(signal) {
    signal.throwIfAborted();
    let cancel;
    try {
      await new Promise((resolve, reject) => {
        cancel = () => reject(signal.reason);
        signal.addEventListener("abort", cancel, { once: true });
        void checkChatCredential().then(resolve, reject);
      });
    } finally {
      if (cancel) signal.removeEventListener("abort", cancel);
    }
  }
  document.addEventListener("visibilitychange", () => {
    if (document.hidden) return;
    if (chatVerification?.renewing) void adoptSharedChatCredential();
    else refreshChatCredential();
  });
  chatCredentialUpdates?.addEventListener("message", (event) => {
    if (currentSessionId && event.data === currentSessionId) void adoptSharedChatCredential();
  });
  chatTurnstileRetry.addEventListener("click", () => {
    if (shell.hidden) void enterChat(authEpoch);
    else void checkChatCredential().catch(() => {
    });
  });
  function updateAuthSubmit() {
    const challengeApplies = authMode === "login" || authMode === "register";
    $("#auth-submit").disabled = Boolean($("#auth-form").dataset.busy) || challengeApplies && (!authChallenge?.configured || !authConfig || authConfig.turnstile.enabled && !authChallenge.token);
  }
  function authChallengeStatus(message, retry = false) {
    updateAuthSubmit();
    const status2 = document.querySelector("#auth-turnstile-status");
    if (status2) status2.textContent = message;
    const retryButton2 = document.querySelector("#auth-turnstile-retry");
    if (retryButton2) retryButton2.hidden = !retry;
  }
  function clearAuthChallenge() {
    const challenge = authChallenge;
    authChallenge = void 0;
    if (challenge?.widgetId !== void 0) challenge.api?.remove(challenge.widgetId);
    const section = document.querySelector("#auth-turnstile");
    if (section) section.hidden = true;
    authChallengeStatus("");
  }
  function resetAuthChallenge(message) {
    const challenge = authChallenge;
    if (!challenge?.api || challenge.widgetId === void 0) return;
    challenge.token = "";
    authChallengeStatus(message);
    try {
      challenge.api.reset(challenge.widgetId);
    } catch {
      authChallengeStatus("\u65E0\u6CD5\u91CD\u8BD5\u4EBA\u673A\u9A8C\u8BC1\uFF0C\u8BF7\u91CD\u65B0\u52A0\u8F7D\u9A8C\u8BC1\u3002", true);
    }
  }
  async function mountAuthChallenge(action) {
    clearAuthChallenge();
    const challenge = { configured: false, token: "" };
    authChallenge = challenge;
    try {
      const config = await loadAuthConfig(true);
      if (authChallenge !== challenge) return;
      challenge.configured = true;
      if (!config.turnstile.enabled) {
        updateAuthSubmit();
        return;
      }
      $("#auth-turnstile").hidden = false;
      authChallengeStatus("\u6B63\u5728\u52A0\u8F7D\u4EBA\u673A\u9A8C\u8BC1\u2026");
      const turnstile = await loadTurnstile();
      if (authChallenge !== challenge) return;
      challenge.api = turnstile;
      challenge.widgetId = turnstile.render($("#auth-turnstile-widget"), {
        sitekey: config.turnstile.site_key,
        action,
        size: "flexible",
        retry: "never",
        "refresh-expired": "manual",
        "refresh-timeout": "manual",
        "response-field": false,
        callback: (token) => {
          if (authChallenge !== challenge) return;
          challenge.token = token;
          authChallengeStatus("");
          const status2 = $("#auth-status");
          if (status2.textContent === "\u8BF7\u5148\u5B8C\u6210\u4EBA\u673A\u9A8C\u8BC1\u3002") feedback(status2, "");
        },
        "expired-callback": () => {
          if (authChallenge !== challenge) return;
          challenge.token = "";
          if (!$("#auth-form").dataset.busy) resetAuthChallenge("\u9A8C\u8BC1\u5DF2\u8FC7\u671F\uFF0C\u6B63\u5728\u91CD\u65B0\u9A8C\u8BC1\u2026");
        },
        "timeout-callback": () => {
          if (authChallenge !== challenge) return;
          challenge.token = "";
          authChallengeStatus("\u4EBA\u673A\u9A8C\u8BC1\u8D85\u65F6\uFF0C\u8BF7\u91CD\u8BD5\u3002", true);
        },
        "error-callback": () => {
          if (authChallenge === challenge) {
            challenge.token = "";
            authChallengeStatus("\u4EBA\u673A\u9A8C\u8BC1\u5931\u8D25\uFF0C\u8BF7\u91CD\u8BD5\u3002", true);
          }
          return true;
        }
      });
      if (!challenge.token && $("#auth-turnstile-retry").hidden) authChallengeStatus("");
    } catch (error) {
      if (authChallenge !== challenge) return;
      $("#auth-turnstile").hidden = false;
      authChallengeStatus(challenge.configured ? errorMessage(error) : "\u65E0\u6CD5\u8BFB\u53D6\u767B\u5F55\u548C\u6CE8\u518C\u8BBE\u7F6E\uFF0C\u8BF7\u91CD\u8BD5\u3002", true);
    }
  }
  function mountAuthForm(mode) {
    const previousEmail = document.querySelector("#auth-email")?.value ?? "";
    const template = document.querySelector(`#auth-form-${mode}`);
    const next = template?.content.firstElementChild?.cloneNode(true);
    if (!(next instanceof HTMLFormElement)) throw new Error(`\u9875\u9762\u7F3A\u5C11\u8868\u5355\u6A21\u677F\uFF1A#auth-form-${mode}`);
    $("#auth-form").replaceWith(next);
    if ((mode === "forgot" || mode === "reset") && previousEmail) {
      const emailInput = next.querySelector("#auth-email");
      if (emailInput) emailInput.value = previousEmail;
    }
  }
  function setAuthMode(mode, message = "") {
    clearAuthChallenge();
    authMode = mode;
    mountAuthForm(mode);
    $("#auth-title").textContent = { login: "\u6B22\u8FCE\u56DE\u6765", register: "\u521B\u5EFA\u4F60\u7684\u8D26\u53F7", forgot: "\u627E\u56DE\u5BC6\u7801", reset: "\u8BBE\u7F6E\u65B0\u5BC6\u7801" }[mode];
    const intro = {
      login: "",
      register: "",
      forgot: "\u901A\u8FC7\u5DF2\u7ED1\u5B9A\u7684\u90AE\u7BB1\u63A5\u6536\u627E\u56DE\u9A8C\u8BC1\u7801\u3002",
      reset: "\u8F93\u5165\u90AE\u7BB1\u9A8C\u8BC1\u7801\uFF0C\u4E3A\u8D26\u53F7\u8BBE\u7F6E\u65B0\u5BC6\u7801\u3002"
    }[mode];
    $("#auth-intro").textContent = intro;
    $("#auth-intro").hidden = !intro;
    $("#auth-switch").textContent = mode === "login" ? "\u521B\u5EFA\u8D26\u53F7" : "\u8FD4\u56DE\u767B\u5F55";
    updateRegistrationAvailability();
    $("#auth-forgot").hidden = mode !== "login";
    $("#auth-reset").hidden = mode !== "forgot";
    feedback($("#auth-status"), message);
    if (mode === "login" || mode === "register") void mountAuthChallenge(mode);
    else updateAuthSubmit();
  }
  function signedOut(message = "", announce = false) {
    if (announce && currentSessionId) librarySessionUpdates?.postMessage({ signedOut: currentSessionId });
    library.setSession();
    if (deleteDialog.open) deleteDialog.close();
    clearStoredDrafts();
    currentUser = null;
    currentSessionId = void 0;
    ++authEpoch;
    clearChatVerification();
    renderTokenUsage(void 0, "\u6B63\u5728\u8BFB\u53D6\u2026");
    for (const flight of pending.values()) flight.controller.abort();
    for (const timer of polling.values()) clearTimeout(timer);
    attachmentDrafts.clearAll();
    polling.clear();
    pending.clear();
    pendingSends.clear();
    pendingReplyActions.clear();
    drafts.clear();
    failures.clear();
    notices.clear();
    selectingBranches.clear();
    conversationErrors.clear();
    activeTurnByConversation.clear();
    conversationLoad = null;
    renamingTarget = null;
    renameSaving = false;
    creatingConversation = null;
    createError = "";
    conversations = [];
    activeId = null;
    models = [];
    defaultModel = null;
    defaultReasoningEffort = void 0;
    prompt.value = "";
    formError = "";
    historyError = "";
    modelError = "";
    closeAccount(false);
    $("#password-form").reset();
    $("#email-form").reset();
    $("#email-verify-form").reset();
    clearTimeout(emailVerificationTimer);
    emailVerifiedUntil = 0;
    shell.hidden = true;
    $("#auth-screen").hidden = false;
    openAuthModal("login", message);
    render();
  }
  async function startSession({ user, session_id }, announce = false) {
    recoverSession = false;
    closeAuthModal();
    if (isLibraryShareLocation()) {
      if (announce) librarySessionUpdates?.postMessage({ signedIn: session_id });
      location.reload();
      return;
    }
    clearChatVerification();
    if (currentSessionId !== session_id) {
      drafts.clear();
      attachmentDrafts.clearAll();
    }
    clearStoredDrafts(session_id);
    currentUser = user;
    currentSessionId = session_id;
    library.setSession(session_id);
    if (announce) librarySessionUpdates?.postMessage({ signedIn: session_id });
    const epoch = ++authEpoch;
    const initialId = conversationIdFromUrl();
    activeId = initialId;
    prompt.value = drafts.get(initialId) ?? "";
    $("#auth-form").reset();
    $("#auth-screen").hidden = true;
    shell.hidden = true;
    updateAccountUser(user);
    await enterChat(epoch);
  }
  librarySessionUpdates?.addEventListener("message", ({ data }) => {
    if (!currentSessionId || shell.hidden || !library.hasActivity()) return;
    if (data?.signedIn && data.signedIn !== currentSessionId || data?.signedOut === currentSessionId) {
      signedOut("\u767B\u5F55\u4F1A\u8BDD\u5DF2\u53D8\u5316\uFF0C\u8BF7\u5237\u65B0\u9875\u9762\u4EE5\u4F7F\u7528\u5F53\u524D\u8D26\u53F7\u3002");
    }
  });
  async function enterChat(epoch) {
    try {
      await checkChatCredential();
    } catch {
      return;
    }
    if (epoch !== authEpoch) return;
    chatEntry.hidden = true;
    $("#chat-verification-inline").append(chatTurnstile);
    shell.hidden = false;
    const initialId = conversationIdFromUrl();
    if (activeId !== initialId || initialId === null) {
      activeId = initialId;
      prompt.value = initialId === null ? readDraft(null) : drafts.get(initialId) ?? "";
    }
    render();
    resizePrompt();
    await Promise.all([refreshTokenUsage(), loadModels(), loadHistory().then(() => {
      if (epoch === authEpoch && initialId && activeId === initialId && !currentConversation()?.loaded && !conversationLoad) {
        return switchConversation(initialId, true);
      }
    })]);
  }
  async function loadHistory(more = false) {
    if (!currentUser) return;
    try {
      let query = "";
      if (more && nextHistory) query = `?before_updated_at=${nextHistory.before_updated_at}&before_id=${nextHistory.before_id}`;
      const data = await api(`/api/conversations${query}`);
      const existing = new Set(conversations.map((item) => item.id));
      conversations.push(...data.items.filter((item) => !existing.has(item.id)).map((item) => ({ ...item, messages: [], loaded: false })));
      nextHistory = data.next;
      $("#more-history").hidden = !nextHistory;
      historyError = "";
      render();
    } catch (error) {
      if (currentUser && errorCode(error) !== "session_changed") {
        historyError = error instanceof TypeError ? "\u65E0\u6CD5\u8FDE\u63A5\u670D\u52A1\uFF0C\u8BF7\u7A0D\u540E\u91CD\u8BD5\u3002" : errorMessage(error);
        render();
      }
    }
  }
  async function refreshRecentOrder() {
    try {
      const { items } = await api("/api/conversations?limit=100");
      const updatedTimes = new Map(items.map((item) => [item.id, item.updated_at]));
      let changed = false;
      for (const conversation of conversations) {
        const updated = updatedTimes.get(conversation.id);
        if (updated !== void 0 && updated > conversation.updated_at) {
          conversation.updated_at = updated;
          changed = true;
        }
      }
      if (changed) renderList();
    } catch {
    }
  }
  async function refreshConversation(conversation) {
    const refresh = {};
    latestRefresh.set(conversation, refresh);
    try {
      const data = await api(`/api/conversation?id=${conversation.id}`);
      if (latestRefresh.get(conversation) === refresh && conversations.includes(conversation)) {
        applyConversation(conversation, data);
        return true;
      }
    } catch (error) {
      if (latestRefresh.get(conversation) === refresh && conversations.includes(conversation)) throw error;
    }
  }
  function updateConversationMessages(conversation, messages) {
    const previous = new Map(conversation.messages.map((message) => [message.id, message]));
    conversation.messages = messages.map((message) => {
      const existing = message.id && previous.get(message.id);
      const keys = Object.keys(message);
      if (!existing || Object.keys(existing).length !== keys.length) return message;
      const unchanged = keys.every((key) => key === "versions" ? JSON.stringify(message.versions) === JSON.stringify(existing.versions) : message[key] === existing[key]);
      return unchanged ? existing : message;
    });
  }
  function isReasoningEffort(value) {
    return value === "high" || value === "max";
  }
  function latestAssistantModel(messages) {
    for (let i = messages.length - 1; i >= 0; --i) {
      const message = messages[i];
      if (message?.role === "assistant" && message.provider && message.model) {
        return {
          provider: message.provider,
          model: message.model,
          reasoningEffort: isReasoningEffort(message.reasoning_effort) ? message.reasoning_effort : void 0
        };
      }
    }
    return void 0;
  }
  function applyConversation(conversation, data, forceModel = false) {
    conversationErrors.delete(conversation.id);
    if (!conversation.loaded) {
      const draft = readDraft(conversation.id);
      if (draft) {
        drafts.set(conversation.id, draft);
        if (activeId === conversation.id) {
          prompt.value = draft;
          resizePrompt();
        }
      }
    }
    const updated = conversation.updated_at !== data.conversation.updated_at;
    Object.assign(conversation, data.conversation, { loaded: true });
    if (updated) renderList();
    updateConversationMessages(conversation, data.messages);
    if (forceModel || !conversation.modelManual) {
      conversation.modelManual = false;
      const latest = latestAssistantModel(data.messages);
      conversation.provider = latest?.provider;
      conversation.model = latest?.model;
      conversation.reasoningEffort = latest?.reasoningEffort;
    }
    const action = pendingReplyActions.get(conversation.id);
    if (action && "answerId" in action && !pending.has(conversation.id) && !isGenerating(conversation) && !matchingPendingReplyAction(conversation)) {
      pendingReplyActions.delete(conversation.id);
    }
    failures.delete(conversation.id);
    scheduleConversationPoll(conversation);
  }
  function isGenerating(conversation) {
    return Boolean(conversation?.active_message_id) || conversation?.messages.at(-1)?.state === "generating";
  }
  function recordConversationError(conversationId, error) {
    conversationErrors.set(conversationId, error instanceof TypeError ? "\u65E0\u6CD5\u8FDE\u63A5\u670D\u52A1\uFF0C\u8BF7\u7A0D\u540E\u91CD\u8BD5\u3002" : errorMessage(error));
  }
  function isRetryableConversationError(error) {
    return error instanceof TypeError || error instanceof ApiError && (!error.status || error.status >= 500 || error.status === 429);
  }
  function scheduleConversationPoll(conversation, delay = 1e3) {
    const { id } = conversation;
    if (polling.has(id) || pending.has(id) || !isGenerating(conversation)) return;
    polling.set(id, window.setTimeout(async () => {
      polling.delete(id);
      if (!currentUser || !conversations.includes(conversation) || pending.has(id) || !isGenerating(conversation)) return;
      if (conversationLoad?.id === id) return;
      try {
        await refreshConversation(conversation);
        if (!isGenerating(conversation)) void refreshTokenUsage();
      } catch (error) {
        if (!currentUser || !conversations.includes(conversation) || errorCode(error) === "session_changed") return;
        recordConversationError(id, error);
        if (isRetryableConversationError(error)) scheduleConversationPoll(conversation, 2e3);
      }
      if (activeId === id && conversations.includes(conversation)) renderReplyProgress();
    }, delay));
  }
  async function withForm(form, target, action) {
    const owner = form.closest("#account-page") || form;
    const controls = [...owner.querySelectorAll("input, button")];
    if (form.id === "auth-form") controls.push(...document.querySelectorAll(".auth-links button"));
    if (owner.dataset.busy) return;
    owner.dataset.busy = "true";
    controls.forEach((element) => {
      element.disabled = true;
    });
    feedback(target, "\u6B63\u5728\u5904\u7406\u2026");
    let reauthenticate = false;
    try {
      await action();
    } catch (error) {
      if (errorCode(error) === "reauthentication_required" && owner.id === "account-page") {
        showAccountView("email", false);
        reauthenticate = true;
      }
      if (errorCode(error) !== "session_changed") {
        const statusTarget = target.isConnected ? target : form.id === "auth-form" ? $("#auth-status") : target;
        feedback(statusTarget, error instanceof TypeError ? "\u65E0\u6CD5\u8FDE\u63A5\u670D\u52A1\uFF0C\u8BF7\u7A0D\u540E\u91CD\u8BD5\u3002" : errorMessage(error));
      }
    } finally {
      delete owner.dataset.busy;
      controls.forEach((element) => {
        element.disabled = false;
      });
      if (form.id === "auth-form") updateAuthSubmit();
      if (reauthenticate) focusAccountView("email");
    }
  }
  async function reconcileAuthAttempt(error, registeredUsername) {
    let session;
    recoverSession = false;
    try {
      session = await api("/api/auth/me");
    } catch (lookupError) {
      recoverSession = errorCode(lookupError) === "unauthenticated";
      if (!recoverSession && !registeredUsername) throw lookupError;
    }
    if (session && (!registeredUsername || session.user.username === registeredUsername.toLowerCase())) {
      await startSession(session, true);
      return;
    }
    if (registeredUsername) {
      setAuthMode("login", "\u8D26\u53F7\u5DF2\u521B\u5EFA\uFF0C\u8BF7\u767B\u5F55\u3002");
      $("#auth-identifier").value = registeredUsername;
      return;
    }
    const message = errorCode(error) === "session_changed" ? "\u767B\u5F55\u4F1A\u8BDD\u5DF2\u53D8\u5316\uFF0C\u8BF7\u91CD\u8BD5\u3002" : "\u64CD\u4F5C\u7ED3\u679C\u5C1A\u672A\u786E\u8BA4\uFF0C\u8BF7\u91CD\u8BD5\u3002";
    feedback($("#auth-status"), message);
  }
  function shouldReconcileAuthAttempt(error) {
    return error instanceof TypeError || ["session_changed", "outcome_unknown", "registration_session_outcome_unknown"].includes(errorCode(error) ?? "");
  }
  function authInputValue(form, id) {
    return form.querySelector(`#${id}`)?.value ?? "";
  }
  authDialog.addEventListener("submit", async (event) => {
    const form = event.target;
    if (!(form instanceof HTMLFormElement) || form.id !== "auth-form") return;
    event.preventDefault();
    if (form.dataset.busy) return;
    const mode = authMode;
    const password = authInputValue(form, "auth-password");
    if (["register", "reset"].includes(mode) && password !== authInputValue(form, "auth-confirm")) {
      feedback($("#auth-status"), "\u4E24\u6B21\u8F93\u5165\u7684\u5BC6\u7801\u4E0D\u4E00\u81F4\u3002");
      return;
    }
    const identifier = authInputValue(form, "auth-identifier").trim();
    const username = authInputValue(form, "auth-username").trim();
    const email = authInputValue(form, "auth-email").trim();
    const code = authInputValue(form, "auth-code").trim();
    const token = authChallenge?.token;
    const verification = { ...token ? { turnstile_token: token } : {}, ...recoverSession ? { recover_session: true } : {} };
    if (mode === "login" || mode === "register") {
      if (!authConfig || !authChallenge?.configured) {
        feedback($("#auth-status"), "\u8BF7\u5148\u8BFB\u53D6\u767B\u5F55\u548C\u6CE8\u518C\u8BBE\u7F6E\u3002");
        return;
      }
      if (authConfig.turnstile.enabled && !token) {
        feedback($("#auth-status"), "\u8BF7\u5148\u5B8C\u6210\u4EBA\u673A\u9A8C\u8BC1\u3002");
        return;
      }
      if (authChallenge) authChallenge.token = "";
    }
    await withForm(form, $("#auth-status"), async () => {
      if (mode === "forgot") {
        const data = await api("/api/auth/password/forgot", { email });
        setAuthMode("reset", data.message);
        return;
      }
      if (mode === "reset") {
        await api("/api/auth/password/reset", { email, code, new_password: password });
        setAuthMode("login", "\u5BC6\u7801\u5DF2\u91CD\u7F6E\uFF0C\u8BF7\u4F7F\u7528\u65B0\u5BC6\u7801\u767B\u5F55\u3002");
        return;
      }
      if (mode === "login") {
        let session;
        try {
          session = await api("/api/auth/login", { identifier, password, ...verification });
        } catch (error) {
          if (!shouldReconcileAuthAttempt(error)) throw error;
          await reconcileAuthAttempt(error);
          return;
        }
        await startSession(session, true);
        return;
      }
      let registration;
      try {
        registration = await api("/api/auth/register", {
          username,
          password,
          ...email ? { email } : {},
          ...verification
        });
      } catch (error) {
        const failure2 = errorCode(error);
        if (failure2 === "registration_session_failed") {
          setAuthMode("login", errorMessage(error));
          $("#auth-identifier").value = username;
          return;
        }
        if (shouldReconcileAuthAttempt(error)) {
          await reconcileAuthAttempt(error, failure2 === "session_changed" || failure2 === "registration_session_outcome_unknown" ? username : void 0);
          return;
        }
        if (failure2 === "registration_closed" && authConfig) {
          authConfig.registration_enabled = false;
          setAuthMode("login");
        }
        throw error;
      }
      await startSession(registration, true);
      if (email) {
        openAccount("email");
        formInput($("#email-form"), "email").value = email;
        feedback($("#account-status"), registration.email_delivery === "sent" ? "\u8D26\u53F7\u5DF2\u521B\u5EFA\uFF0C\u9A8C\u8BC1\u7801\u5DF2\u53D1\u9001\u3002\u8BF7\u5148\u9A8C\u8BC1\u5F53\u524D\u5BC6\u7801\uFF0C\u518D\u586B\u5199\u90AE\u7BB1\u9A8C\u8BC1\u7801\u3002" : "\u8D26\u53F7\u5DF2\u521B\u5EFA\u3002\u8BF7\u5148\u9A8C\u8BC1\u5F53\u524D\u5BC6\u7801\uFF0C\u518D\u53D1\u9001\u90AE\u7BB1\u9A8C\u8BC1\u7801\u3002", registration.email_delivery === "sent");
      }
    });
    if ((mode === "login" || mode === "register") && mode === authMode && !currentUser) void mountAuthChallenge(mode);
  });
  function openAuthModal(mode, message = "") {
    const closed = authConfig?.registration_enabled === false;
    const resolved = mode === "register" && closed ? "login" : mode;
    setAuthMode(resolved, message);
    if (!authDialog.open) authDialog.showModal();
    const focusId = resolved === "register" ? "#auth-username" : resolved === "forgot" || resolved === "reset" ? "#auth-email" : "#auth-identifier";
    document.querySelector(focusId)?.focus();
  }
  function closeAuthModal() {
    clearAuthChallenge();
    if (authDialog.open) authDialog.close();
  }
  $("#auth-switch").addEventListener("click", () => setAuthMode(authMode === "login" ? "register" : "login"));
  $("#landing-login").addEventListener("click", () => openAuthModal("login"));
  $("#landing-cta").addEventListener("click", () => openAuthModal(authConfig?.registration_enabled === false ? "login" : "register"));
  $("#auth-close").addEventListener("click", closeAuthModal);
  authDialog.addEventListener("click", (event) => {
    if (event.target === authDialog) closeAuthModal();
  });
  authDialog.addEventListener("cancel", (event) => {
    event.preventDefault();
    closeAuthModal();
  });
  authDialog.addEventListener("click", (event) => {
    if (event.target?.closest("#auth-turnstile-retry") && (authMode === "login" || authMode === "register")) {
      void mountAuthChallenge(authMode);
    }
  });
  $("#auth-forgot").addEventListener("click", () => setAuthMode("forgot"));
  $("#auth-reset").addEventListener("click", () => setAuthMode("reset"));
  function deviceName(agent) {
    const browser = /Edg\//.test(agent) ? "Edge" : /OPR\//.test(agent) ? "Opera" : /Firefox\/|FxiOS\//.test(agent) ? "Firefox" : /Chrome\/|CriOS\//.test(agent) ? "Chrome" : /Safari\//.test(agent) ? "Safari" : "\u672A\u77E5\u6D4F\u89C8\u5668";
    const system = /iPhone|iPad|iPod/.test(agent) ? "iOS" : /Android/.test(agent) ? "Android" : /Windows/.test(agent) ? "Windows" : /Macintosh|Mac OS X/.test(agent) ? "macOS" : /Linux/.test(agent) ? "Linux" : "\u672A\u77E5\u7CFB\u7EDF";
    return `${browser} (${system})`;
  }
  function closeDeviceMenus() {
    for (const menu of document.querySelectorAll(".device-menu:popover-open")) menu.hidePopover();
  }
  function renderDevices() {
    closeDeviceMenus();
    const list2 = $("#device-list");
    list2.replaceChildren();
    const items = [...deviceSessions].sort((a, b) => Number(b.current) - Number(a.current) || b.last_active_at - a.last_active_at);
    for (const device of items) {
      const row = document.createElement("tr");
      row.className = `device-row${device.current ? " is-current" : ""}`;
      const details = document.createElement("td");
      details.className = "device-details";
      const name = document.createElement("div");
      name.className = "device-name";
      const label = document.createElement("span");
      label.className = "device-label";
      label.textContent = deviceName(device.user_agent);
      label.title = label.textContent;
      name.append(label);
      if (device.current) {
        const badge = document.createElement("span");
        badge.className = "current-device";
        badge.textContent = "\u5F53\u524D\u8BBE\u5907";
        name.append(badge);
      }
      details.append(name);
      const times = [["\u767B\u5F55\u65F6\u95F4", device.created_at], ["\u6700\u8FD1\u6D3B\u52A8", device.last_active_at]].map(([title, value]) => {
        const cell = document.createElement("td");
        cell.className = "device-time";
        cell.dataset.label = title;
        const time = document.createElement("time");
        time.dateTime = new Date(value).toISOString();
        time.textContent = new Date(value).toLocaleString("zh-CN", { year: "numeric", month: "2-digit", day: "2-digit", hour: "2-digit", minute: "2-digit", hour12: false });
        cell.append(time);
        return cell;
      });
      const actions = document.createElement("td");
      actions.className = "device-actions";
      const menu = document.createElement("div");
      menu.className = "device-menu";
      menu.popover = "auto";
      menu.id = `device-menu-${device.id}`;
      const trigger = document.createElement("button");
      trigger.type = "button";
      trigger.className = "icon-button device-menu-trigger";
      trigger.textContent = "\u22EF";
      trigger.setAttribute("aria-label", `\u7BA1\u7406${device.current ? "\u5F53\u524D\u8BBE\u5907" : deviceName(device.user_agent)}`);
      trigger.setAttribute("aria-expanded", "false");
      trigger.setAttribute("aria-controls", menu.id);
      trigger.popoverTargetElement = menu;
      menu.addEventListener("toggle", () => {
        trigger.setAttribute("aria-expanded", String(menu.matches(":popover-open")));
      });
      menu.addEventListener("beforetoggle", (event) => {
        if (event.newState !== "open") return;
        const rect = trigger.getBoundingClientRect();
        const above = innerHeight - rect.bottom < 80;
        menu.style.right = `${Math.max(8, innerWidth - rect.right)}px`;
        menu.style.top = above ? "auto" : `${rect.bottom + 6}px`;
        menu.style.bottom = above ? `${innerHeight - rect.top + 6}px` : "auto";
      });
      const button2 = document.createElement("button");
      button2.type = "button";
      button2.textContent = "\u9000\u51FA\u767B\u5F55";
      button2.setAttribute("aria-label", `\u9000\u51FA${device.current ? "\u5F53\u524D\u8BBE\u5907" : deviceName(device.user_agent)}`);
      button2.addEventListener("click", () => {
        menu.hidePopover();
        selectedDevice = device;
        $("#logout-device-description").textContent = device.current ? "\u9000\u51FA\u5F53\u524D\u8BBE\u5907\u540E\uFF0C\u9700\u8981\u91CD\u65B0\u767B\u5F55\u3002\u5176\u4ED6\u8BBE\u5907\u4FDD\u6301\u767B\u5F55\u3002" : `\u9000\u51FA ${deviceName(device.user_agent)} \u540E\uFF0C\u8BE5\u8BBE\u5907\u9700\u8981\u91CD\u65B0\u767B\u5F55\u3002`;
        showAccountView("logout-device");
      });
      menu.append(button2);
      actions.append(trigger, menu);
      row.append(details, ...times, actions);
      list2.append(row);
    }
  }
  async function loadDevices(more = false) {
    if (!currentUser || accountView !== "devices" || devicesLoading) return;
    devicesLoading = true;
    const version = accountViewVersion;
    $("#devices-more").disabled = true;
    feedback($("#devices-status"), "\u6B63\u5728\u52A0\u8F7D\u5DF2\u767B\u5F55\u8BBE\u5907\u2026");
    try {
      const page = await api(`/api/auth/sessions?cursor=${more ? devicesCursor : "0"}`);
      if (version !== accountViewVersion) return;
      const existing = new Map((more ? deviceSessions : []).map((item) => [item.id, item]));
      for (const device of page.items) existing.set(device.id, device);
      deviceSessions = [...existing.values()];
      devicesCursor = page.next_cursor;
      renderDevices();
      feedback($("#devices-status"), deviceSessions.length ? "" : "\u6682\u65E0\u5DF2\u767B\u5F55\u8BBE\u5907\u3002");
      $("#devices-more").hidden = devicesCursor === "0";
      $("#devices-more").textContent = "\u52A0\u8F7D\u66F4\u591A";
    } catch (error) {
      if (version !== accountViewVersion) return;
      feedback($("#devices-status"), error instanceof TypeError ? "\u65E0\u6CD5\u52A0\u8F7D\u8BBE\u5907\uFF0C\u8BF7\u91CD\u8BD5\u3002" : errorMessage(error));
      $("#devices-more").hidden = false;
      $("#devices-more").textContent = "\u91CD\u8BD5";
    } finally {
      if (version === accountViewVersion) {
        devicesLoading = false;
        $("#devices-more").disabled = false;
      }
    }
  }
  function isAccountView(view) {
    return view !== void 0 && ["home", "username", "password", "email", "email-edit", "devices", "logout-all", "logout-device"].includes(view);
  }
  function focusAccountView(view) {
    const target = view === "username" ? $("#username-form input") : view === "password" ? $("#password-form input") : view === "email" ? $("#email-verify-form input") : view === "email-edit" ? $("#email-form input") : view === "logout-all" ? $("#cancel-logout-all") : view === "logout-device" ? $("#cancel-logout-device") : $("#account-title");
    target.focus({ preventScroll: true });
  }
  function showAccountView(view, focus = true) {
    closeDeviceMenus();
    const titles = { home: "\u8D26\u53F7\u8BBE\u7F6E", username: "\u4FEE\u6539\u7528\u6237\u540D", password: "\u4FEE\u6539\u5BC6\u7801", email: "\u9A8C\u8BC1\u5F53\u524D\u5BC6\u7801", "email-edit": "\u90AE\u7BB1", devices: "\u5DF2\u767B\u5F55\u8BBE\u5907", "logout-all": "\u9000\u51FA\u5168\u90E8\u8BBE\u5907", "logout-device": "\u9000\u51FA\u8BBE\u5907" };
    if (!titles[view]) return;
    if (view === "email-edit" && Date.now() >= emailVerifiedUntil) view = "email";
    const continuingEmail = ["email", "email-edit"].includes(accountView) && ["email", "email-edit"].includes(view);
    clearTimeout(emailVerificationTimer);
    if (view !== "email-edit") emailVerifiedUntil = 0;
    $("#email-verify-form").reset();
    if (view === "logout-all") logoutAllReturnView = accountView === "devices" ? "devices" : "home";
    accountView = view;
    $("#account-page").dataset.view = view;
    $("#devices-logout-all").hidden = view !== "devices";
    ++accountViewVersion;
    devicesLoading = false;
    $("#password-form").reset();
    $("#username-form").reset();
    if (currentUser) formInput($("#username-form"), "username").value = currentUser.username;
    if (!continuingEmail) $("#email-form").reset();
    for (const panel of document.querySelectorAll("[data-account-panel]")) panel.hidden = panel.dataset.accountPanel !== view;
    $("#account-title").textContent = titles[view];
    $("#account-back").hidden = view === "home";
    feedback($("#account-status"), "");
    $("#account-page").scrollTop = 0;
    if (view === "devices") {
      deviceSessions = [];
      devicesCursor = "0";
      $("#device-list").replaceChildren();
      $("#devices-more").hidden = true;
      loadDevices();
    }
    if (view === "email-edit") emailVerificationTimer = window.setTimeout(() => {
      showAccountView("email");
      feedback($("#account-status"), "\u8EAB\u4EFD\u9A8C\u8BC1\u5DF2\u8FC7\u671F\uFF0C\u8BF7\u91CD\u65B0\u9A8C\u8BC1\u5BC6\u7801\u3002");
    }, Math.max(0, emailVerifiedUntil - Date.now()));
    if (focus) focusAccountView(view);
  }
  function updateAccountUser(user) {
    currentUser = user;
    $("#account-name").textContent = user.username;
    $("#account-avatar").textContent = user.username.charAt(0).toUpperCase();
    $("#open-account").setAttribute("aria-label", `${user.username}\uFF0C\u8D26\u53F7\u83DC\u5355`);
    $("#username-overview").textContent = user.username;
    $("#email-overview").textContent = user.email || "\u5C1A\u672A\u7ED1\u5B9A";
    $("#email-overview").title = user.email || "";
    $("#email-summary").textContent = user.email ? `\u5DF2\u7ED1\u5B9A ${user.email}` : "\u7ED1\u5B9A\u540E\u53EF\u7528\u90AE\u7BB1\u767B\u5F55\u548C\u627E\u56DE\u5BC6\u7801\u3002";
    $("#email-address-label").textContent = user.email ? "\u65B0\u90AE\u7BB1" : "\u90AE\u7BB1\u5730\u5740";
    $("#email-unbind").hidden = !user.email;
  }
  function closeAccountMenu() {
    if ($("#account-menu").matches(":popover-open")) $("#account-menu").hidePopover();
  }
  function openAccount(view = "home") {
    if (!currentUser || $("#account-page").dataset.busy) return;
    closeLibrary(false);
    renamingTarget = null;
    closeAccountMenu();
    updateAccountUser(currentUser);
    closeSidebar();
    workspace.hidden = true;
    $("#account-page").hidden = false;
    showAccountView(view);
  }
  function closeAccount(focus = true) {
    closeAccountMenu();
    $("#account-page").hidden = true;
    workspace.hidden = false;
    showAccountView("home", false);
    deviceSessions = [];
    selectedDevice = null;
    $("#device-list").replaceChildren();
    if (focus) (prompt.disabled ? $("#open-sidebar") : prompt).focus({ preventScroll: true });
  }
  $("#account-menu").addEventListener("beforetoggle", (event) => {
    if (event.newState !== "open") return;
    const trigger = $("#open-account");
    const rect = trigger.getBoundingClientRect();
    const footer = trigger.closest(".sidebar-account")?.getBoundingClientRect();
    const topEdge = footer ? Math.min(rect.top, footer.top) : rect.top;
    const menu = $("#account-menu");
    const width = Math.min(rect.width, innerWidth - 16);
    const left = Math.min(Math.max(8, rect.left), innerWidth - width - 8);
    menu.style.left = `${left}px`;
    menu.style.bottom = `${innerHeight - topEdge + 6}px`;
    menu.style.width = `${width}px`;
    menu.style.maxHeight = `${Math.max(100, topEdge - 16)}px`;
    void refreshTokenUsage();
  });
  $("#account-menu").addEventListener("toggle", () => {
    $("#open-account").setAttribute("aria-expanded", String($("#account-menu").matches(":popover-open")));
  });
  $("#account-menu").addEventListener("keydown", (event) => {
    if (!["ArrowDown", "ArrowUp", "Home", "End"].includes(event.key)) return;
    event.preventDefault();
    const buttons = [...$("#account-menu").querySelectorAll("button")];
    const index = buttons.findIndex((button2) => button2 === document.activeElement);
    const next = event.key === "Home" ? 0 : event.key === "End" ? buttons.length - 1 : (index + (event.key === "ArrowDown" ? 1 : -1) + buttons.length) % buttons.length;
    buttons[next]?.focus();
  });
  for (const button2 of document.querySelectorAll("[data-account-view]")) {
    button2.addEventListener("click", () => {
      if (!isAccountView(button2.dataset.accountView)) return;
      if (button2.closest("#account-menu")) openAccount(button2.dataset.accountView);
      else showAccountView(button2.dataset.accountView);
    });
  }
  $("#devices-more").addEventListener("click", () => loadDevices(true));
  $("#account-page").addEventListener("scroll", closeDeviceMenus);
  window.addEventListener("resize", () => {
    closeDeviceMenus();
    closeAccountMenu();
  });
  $("#account-back").addEventListener("click", () => showAccountView(accountView === "logout-device" ? "devices" : accountView === "email-edit" ? "email" : accountView === "logout-all" ? logoutAllReturnView : "home"));
  $("#cancel-logout-all").addEventListener("click", () => showAccountView(logoutAllReturnView));
  $("#cancel-logout-device").addEventListener("click", () => showAccountView("devices"));
  $("#close-account").addEventListener("click", () => closeAccount());
  document.addEventListener("keydown", (event) => {
    if (event.key === "Escape" && !$("#account-page").hidden && !$("#account-page").dataset.busy && !document.querySelector(":popover-open")) closeAccount();
  });
  async function logout() {
    openAccount();
    await withForm($("#logout-all-form"), $("#account-status"), async () => {
      await api("/api/auth/logout", {});
      signedOut("\u5DF2\u9000\u51FA\u5F53\u524D\u8BBE\u5907\u3002", true);
    });
  }
  $("#logout").addEventListener("click", logout);
  $("#menu-logout").addEventListener("click", logout);
  $("#username-form").addEventListener("submit", async (event) => {
    event.preventDefault();
    const form = $("#username-form");
    const username = formInput(form, "username").value.trim();
    await withForm(form, $("#account-status"), async () => {
      const data = await api("/api/auth/username", { username });
      updateAccountUser(data.user);
      formInput(form, "username").value = data.user.username;
      feedback($("#account-status"), "\u7528\u6237\u540D\u5DF2\u66F4\u65B0\uFF0C\u4E0B\u6B21\u767B\u5F55\u8BF7\u4F7F\u7528\u65B0\u7528\u6237\u540D\u3002", true);
    });
  });
  $("#logout-all-form").addEventListener("submit", async (event) => {
    event.preventDefault();
    await withForm($("#logout-all-form"), $("#account-status"), async () => {
      await api("/api/auth/logout/all", {});
      signedOut("\u5DF2\u9000\u51FA\u5168\u90E8\u8BBE\u5907\uFF0C\u8BF7\u91CD\u65B0\u767B\u5F55\u3002", true);
    });
  });
  $("#logout-device-form").addEventListener("submit", async (event) => {
    event.preventDefault();
    const device = selectedDevice;
    if (!device) return;
    await withForm($("#logout-device-form"), $("#account-status"), async () => {
      await api("/api/auth/sessions/revoke", { session_id: device.id });
      if (device.current) signedOut("\u5DF2\u9000\u51FA\u5F53\u524D\u8BBE\u5907\u3002", true);
      else {
        showAccountView("devices");
        feedback($("#account-status"), "\u5DF2\u9000\u51FA\u8BE5\u8BBE\u5907\u3002", true);
      }
    });
  });
  $("#password-form").addEventListener("submit", async (event) => {
    event.preventDefault();
    const form = $("#password-form");
    const values = { old_password: formInput(form, "old_password").value, new_password: formInput(form, "new_password").value, confirm: formInput(form, "confirm").value };
    if (values.new_password !== values.confirm) {
      feedback($("#account-status"), "\u4E24\u6B21\u8F93\u5165\u7684\u5BC6\u7801\u4E0D\u4E00\u81F4\u3002");
      return;
    }
    await withForm(form, $("#account-status"), async () => {
      await api("/api/auth/password", { old_password: values.old_password, new_password: values.new_password });
      signedOut("\u5BC6\u7801\u5DF2\u66F4\u65B0\uFF0C\u8BF7\u91CD\u65B0\u767B\u5F55\u3002", true);
    });
  });
  $("#email-verify-form").addEventListener("submit", async (event) => {
    event.preventDefault();
    const form = $("#email-verify-form");
    const password = formInput(form, "password").value;
    let verified = false;
    await withForm(form, $("#account-status"), async () => {
      const result = await api("/api/auth/password/verify", { password });
      emailVerifiedUntil = Date.now() + result.expires_in * 1e3;
      showAccountView("email-edit", false);
      verified = true;
    });
    if (verified && accountView === "email-edit") focusAccountView("email-edit");
  });
  function requireEmailVerification() {
    if (Date.now() < emailVerifiedUntil) return true;
    showAccountView("email");
    feedback($("#account-status"), "\u8EAB\u4EFD\u9A8C\u8BC1\u5DF2\u8FC7\u671F\uFF0C\u8BF7\u91CD\u65B0\u9A8C\u8BC1\u5BC6\u7801\u3002");
    return false;
  }
  $("#email-send").addEventListener("click", async () => {
    const form = $("#email-form");
    if (!requireEmailVerification() || !formInput(form, "email").reportValidity()) return;
    await withForm(form, $("#account-status"), async () => {
      await api("/api/auth/email/code", { email: formInput(form, "email").value });
      feedback($("#account-status"), "\u9A8C\u8BC1\u7801\u5DF2\u53D1\u9001\uFF0C\u8BF7\u67E5\u6536\u90AE\u4EF6\u3002", true);
    });
  });
  $("#email-form").addEventListener("submit", async (event) => {
    event.preventDefault();
    if (!requireEmailVerification()) return;
    const form = $("#email-form");
    const body = { email: formInput(form, "email").value, code: formInput(form, "code").value };
    await withForm(form, $("#account-status"), async () => {
      const data = await api("/api/auth/email/bind", body);
      updateAccountUser(data.user);
      showAccountView("home", false);
      feedback($("#account-status"), "\u90AE\u7BB1\u5DF2\u9A8C\u8BC1\u5E76\u7ED1\u5B9A\u3002", true);
    });
  });
  $("#email-unbind").addEventListener("click", async () => {
    if (!requireEmailVerification()) return;
    await withForm($("#email-form"), $("#account-status"), async () => {
      const data = await api("/api/auth/email/unbind", {});
      updateAccountUser(data.user);
      showAccountView("home", false);
      feedback($("#account-status"), "\u90AE\u7BB1\u5DF2\u89E3\u7ED1\u3002", true);
    });
  });
  $("#more-history").addEventListener("click", () => loadHistory(true));
  var renameForm = $("#rename-form");
  var renameInput = $("#rename-input");
  var conversationTitleEl = $("#conversation-title");
  var titleEncoder = new TextEncoder();
  var sidebarRenameForm = document.createElement("form");
  sidebarRenameForm.className = "sidebar-rename-form";
  var sidebarRenameInput = document.createElement("input");
  sidebarRenameInput.className = "sidebar-rename-input";
  sidebarRenameInput.name = "title";
  sidebarRenameInput.type = "text";
  sidebarRenameInput.maxLength = 256;
  sidebarRenameInput.autocomplete = "off";
  sidebarRenameInput.setAttribute("aria-label", "\u5BF9\u8BDD\u6807\u9898");
  sidebarRenameForm.append(sidebarRenameInput);
  var renamingTarget = null;
  var renameSaving = false;
  var sidebarRowViews = /* @__PURE__ */ new WeakMap();
  function renameEditorControls(source) {
    return source === "topbar" ? { form: renameForm, input: renameInput } : { form: sidebarRenameForm, input: sidebarRenameInput };
  }
  function syncRenameUi(conversation = currentConversation()) {
    const renamable = Boolean(conversation?.loaded);
    const topbarEditing = Boolean(renamable && renamingTarget?.source === "topbar" && renamingTarget.id === conversation.id);
    conversationTitleEl.hidden = topbarEditing;
    conversationTitleEl.dataset.renamable = String(renamable);
    conversationTitleEl.title = renamable ? "\u53CC\u51FB\u91CD\u547D\u540D\u5BF9\u8BDD" : "";
    renameForm.hidden = !topbarEditing;
    for (const controls of [renameEditorControls("topbar"), renameEditorControls("sidebar")]) {
      controls.input.disabled = renameSaving;
    }
  }
  function startRename(target, source) {
    if (!target || renameSaving) return;
    if (source === "topbar" && !target.loaded) return;
    renamingTarget = { id: target.id, source };
    const { input } = renameEditorControls(source);
    input.value = target.title;
    formError = "";
    render();
    input.focus({ preventScroll: true });
    input.select();
  }
  function cancelRename(restoreFocus = false) {
    if (!renamingTarget || renameSaving) return;
    const previous = renamingTarget;
    renamingTarget = null;
    formError = "";
    render();
    if (restoreFocus && previous.source === "sidebar") {
      const conversation = conversations.find((item) => item.id === previous.id);
      const view = conversation ? sidebarRowViews.get(conversation) : void 0;
      view?.renameButton.focus({ preventScroll: true });
    }
  }
  async function submitRename(source, trigger = "submit") {
    if (renameSaving || renamingTarget?.source !== source) return;
    const target = conversations.find((item) => item.id === renamingTarget.id);
    if (!target) {
      cancelRename(false);
      return;
    }
    const { form, input } = renameEditorControls(source);
    const title = input.value.trim();
    if (!title) {
      if (trigger === "blur") {
        cancelRename(false);
        return;
      }
      formError = "\u8BF7\u8F93\u5165\u5BF9\u8BDD\u6807\u9898\u3002";
      updateComposer();
      input.focus({ preventScroll: true });
      return;
    }
    if (titleEncoder.encode(title).byteLength > 256) {
      formError = "\u5BF9\u8BDD\u6807\u9898\u987B\u4E3A 1\u2013256 \u5B57\u8282\u3002";
      updateComposer();
      input.focus({ preventScroll: true });
      return;
    }
    if (title === target.title) {
      cancelRename(trigger === "submit" && source === "sidebar");
      return;
    }
    const epoch = authEpoch;
    renameSaving = true;
    formError = "";
    syncRenameUi();
    updateComposer();
    try {
      await api("/api/conversation/rename", { conversation_id: target.id, title });
      if (epoch !== authEpoch || !conversations.includes(target)) return;
      target.title = title;
      if (renamingTarget?.id === target.id && renamingTarget.source === source) {
        renamingTarget = null;
      }
      render();
      void refreshRecentOrder();
      if (trigger === "submit" && source === "sidebar") {
        sidebarRowViews.get(target)?.renameButton.focus({ preventScroll: true });
      }
    } catch (error) {
      if (epoch !== authEpoch || !conversations.includes(target)) return;
      formError = errorMessage(error);
      updateComposer();
    } finally {
      renameSaving = false;
      if (epoch === authEpoch) {
        syncRenameUi(currentConversation());
        if (renamingTarget?.source === source && !form.hidden && form.isConnected) {
          input.focus({ preventScroll: true });
          input.select();
        }
      }
    }
  }
  conversationTitleEl.addEventListener("dblclick", () => startRename(currentConversation(), "topbar"));
  renameForm.addEventListener("submit", (event) => {
    event.preventDefault();
    void submitRename("topbar", "submit");
  });
  sidebarRenameForm.addEventListener("submit", (event) => {
    event.preventDefault();
    void submitRename("sidebar", "submit");
  });
  renameInput.addEventListener("blur", () => {
    void submitRename("topbar", "blur");
  });
  sidebarRenameInput.addEventListener("blur", () => {
    void submitRename("sidebar", "blur");
  });
  function currentConversation() {
    return conversations.find((item) => item.id === activeId);
  }
  function makeId() {
    const bytes = new Uint32Array(2);
    crypto.getRandomValues(bytes);
    return `${Date.now().toString(36)}-${Array.from(bytes, (value) => value.toString(36)).join("")}`;
  }
  function closeSidebar() {
    closeAccountMenu();
    shell.classList.remove("sidebar-open");
    $("#sidebar-overlay").hidden = true;
    $("#sidebar").inert = window.innerWidth <= 720;
    setSidebarExpanded(!shell.classList.contains("sidebar-collapsed") && window.innerWidth > 720);
  }
  function setSidebarExpanded(expanded) {
    for (const selector of ["#open-sidebar", "#library-sidebar"]) $(selector).setAttribute("aria-expanded", String(expanded));
  }
  function closeLibrary(focus = true) {
    if (!library.isOpen()) return;
    library.close();
    workspace.hidden = false;
    resizePrompt();
    render();
    if (focus) {
      const focusTarget = window.innerWidth <= 720 || shell.classList.contains("sidebar-collapsed") ? $("#open-sidebar") : $("#open-library");
      focusTarget.focus({ preventScroll: true });
    }
  }
  function conversationIdFromUrl() {
    return /^\/c\/(\d+)$/.exec(location.pathname)?.[1] || /^#conversation-(\d+)$/.exec(location.hash)?.[1] || null;
  }
  function updateConversationUrl(id, replace = false) {
    const path = id ? `/c/${id}` : "/";
    if (`${location.pathname}${location.search}${location.hash}` === path) return;
    if (replace) history.replaceState(null, "", path);
    else history.pushState(null, "", path);
  }
  function forgetConversation(id, message = "") {
    attachmentDrafts.clear(id);
    pending.get(id)?.controller.abort();
    pending.delete(id);
    pendingSends.delete(id);
    pendingReplyActions.delete(id);
    failures.delete(id);
    notices.delete(id);
    writeDraft(id, "");
    conversationErrors.delete(id);
    activeTurnByConversation.delete(id);
    clearTimeout(polling.get(id));
    polling.delete(id);
    conversations = conversations.filter((conversation) => conversation.id !== id);
    if (renamingTarget?.id === id) renamingTarget = null;
    if (activeId === id) {
      activeId = null;
      conversationLoad = null;
      updateConversationUrl(null, true);
      prompt.value = readDraft(null);
      formError = message;
    }
    render();
    resizePrompt();
  }
  async function switchConversation(id, replace = false) {
    closeLibrary(false);
    if (!$("#account-page").hidden) closeAccount(false);
    if (!activeId || currentConversation()?.loaded) writeDraft(activeId, prompt.value);
    if (activeId && activeId !== id && !pending.has(activeId)) {
      activeTurnByConversation.delete(activeId);
    }
    if (activeId !== id) renamingTarget = null;
    activeId = id;
    const load = id && !pending.has(id) ? { id } : null;
    conversationLoad = load;
    formError = "";
    prompt.value = id === null ? readDraft(null) : drafts.get(id) ?? "";
    updateConversationUrl(id, replace);
    closeSidebar();
    const hadLoadedMessages = Boolean(currentConversation()?.messages.length);
    render();
    resizePrompt();
    alignConversationView(id);
    if (load) {
      const conversation = currentConversation();
      try {
        if (conversation) await refreshConversation(conversation);
        else {
          const data = await api(`/api/conversation?id=${load.id}`);
          if (conversationLoad !== load) return;
          const existing = currentConversation();
          const target = existing ?? { ...data.conversation, messages: [], loaded: false };
          if (!existing) conversations.push(target);
          applyConversation(target, data);
        }
      } catch (error) {
        if (conversationLoad !== load) return;
        if (error instanceof ApiError && error.status === 404) {
          forgetConversation(load.id, "\u5BF9\u8BDD\u4E0D\u5B58\u5728\u6216\u5DF2\u5220\u9664\u3002");
          return;
        }
        if (currentUser && errorCode(error) !== "session_changed") {
          recordConversationError(load.id, error);
          if (conversation && isRetryableConversationError(error)) scheduleConversationPoll(conversation, 2e3);
        }
      }
      if (conversationLoad !== load) return;
      conversationLoad = null;
      const follow = !hadLoadedMessages || isNearEnd();
      render();
      if (follow) alignConversationView(id);
    }
    if (!prompt.disabled && (document.activeElement === document.body || document.activeElement === prompt)) {
      prompt.focus({ preventScroll: true });
    }
  }
  function newConversation() {
    ++newDraftVersion;
    attachmentDrafts.clear(null);
    writeDraft(null, "");
    createError = "";
    defaultModel = models[0] ?? null;
    defaultReasoningEffort = void 0;
    if (activeId === null) prompt.value = "";
    switchConversation(null);
  }
  function confirmTouchDeletion(title) {
    if (deleteDialog.open) return Promise.resolve(false);
    $("#delete-conversation-name").textContent = `\u300C${title}\u300D\u5C06\u88AB\u5220\u9664\u3002`;
    deleteDialog.returnValue = "";
    deleteDialog.showModal();
    return new Promise((resolve) => {
      deleteDialog.addEventListener("close", () => resolve(deleteDialog.returnValue === "delete"), { once: true });
    });
  }
  function renderList() {
    conversations.sort((left, right) => right.updated_at - left.updated_at || right.id.length - left.id.length || right.id.localeCompare(left.id));
    const rows = [];
    for (const conversation of conversations) {
      let view = sidebarRowViews.get(conversation);
      if (!view) {
        const row = document.createElement("div");
        const link = document.createElement("button");
        link.className = "conversation-link";
        link.addEventListener("click", () => switchConversation(conversation.id));
        const actions = document.createElement("div");
        actions.className = "conversation-actions";
        const renameButton = document.createElement("button");
        renameButton.type = "button";
        renameButton.className = "icon-button rename-conversation-item";
        renameButton.title = "\u91CD\u547D\u540D";
        renameButton.append(icon("edit"));
        renameButton.addEventListener("click", () => startRename(conversation, "sidebar"));
        const removeButton = document.createElement("button");
        removeButton.type = "button";
        removeButton.className = "icon-button delete-conversation";
        removeButton.title = "\u5220\u9664\u5BF9\u8BDD";
        removeButton.append(icon("trash"));
        removeButton.addEventListener("click", async (event) => {
          const epoch = authEpoch;
          const touchClick = event instanceof PointerEvent && event.pointerType === "touch";
          if ((touchClick || touchInput.matches) && !await confirmTouchDeletion(conversation.title)) return;
          if (epoch !== authEpoch || !conversations.includes(conversation)) return;
          removeButton.disabled = true;
          try {
            await api("/api/conversation/delete", { conversation_id: conversation.id });
            forgetConversation(conversation.id);
          } catch (error) {
            if (epoch === authEpoch) {
              formError = errorMessage(error);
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
      view.row.className = `conversation-item${conversation.id === activeId ? " active" : ""}`;
      view.link.textContent = conversation.title;
      view.link.title = conversation.title;
      if (conversation.id === activeId) view.link.setAttribute("aria-current", "page");
      else view.link.removeAttribute("aria-current");
      view.renameButton.setAttribute("aria-label", `\u91CD\u547D\u540D\u5BF9\u8BDD\uFF1A${conversation.title}`);
      view.removeButton.setAttribute("aria-label", `\u5220\u9664\u5BF9\u8BDD\uFF1A${conversation.title}`);
      const editingRow = renamingTarget?.source === "sidebar" && renamingTarget.id === conversation.id;
      syncChildren(view.row, editingRow ? [sidebarRenameForm] : [view.link, view.actions]);
      rows.push(view.row);
    }
    syncChildren(list, rows);
    $("#history-empty").hidden = conversations.length > 0;
  }
  function renderContent(parent, text) {
    if (window.ChatMarkdown) window.ChatMarkdown.renderInto(parent, text);
    else parent.textContent = text;
  }
  function setReasoningExpanded(conversation, messageId, open) {
    if (!conversation || !messageId) return;
    let expanded = expandedReasoning.get(conversation);
    if (!expanded) {
      expanded = /* @__PURE__ */ new Map();
      expandedReasoning.set(conversation, expanded);
    }
    expanded.set(messageId, open);
  }
  function isReasoningExpanded(conversation, messageId, fallback) {
    const saved = conversation && messageId ? expandedReasoning.get(conversation)?.get(messageId) : void 0;
    return saved ?? fallback;
  }
  function syncChildren(parent, desired) {
    const keep = new Set(desired);
    for (const child of Array.from(parent.children)) {
      if (!keep.has(child)) child.remove();
    }
    let next = parent.firstElementChild;
    for (const child of desired) {
      if (child !== next) parent.insertBefore(child, next);
      next = child.nextElementSibling;
    }
  }
  function createReasoningView(conversation, messageId, openByDefault) {
    const details = document.createElement("details");
    details.className = "thinking";
    details.open = isReasoningExpanded(conversation, messageId, openByDefault);
    if (details.open) setReasoningExpanded(conversation, messageId, true);
    const summary = document.createElement("summary");
    const title = document.createElement("span");
    title.className = "thinking-title";
    summary.append(title, icon("chevron-down"));
    const content = document.createElement("div");
    content.className = "message-content thinking-content";
    details.append(summary, content);
    const view = { details, title, content, text: "", messageId };
    details.addEventListener("toggle", () => {
      if (!details.isConnected) return;
      setReasoningExpanded(conversation, view.messageId, details.open);
      if (details.open && details.dataset.state === "thinking") scrollToEnd(content);
    });
    return view;
  }
  function syncReasoningView(view, text, state, conversation, messageId) {
    if (messageId && view.messageId !== messageId) {
      view.messageId = messageId;
      view.details.open = isReasoningExpanded(conversation, messageId, view.details.open);
      setReasoningExpanded(conversation, messageId, view.details.open);
    }
    if (view.details.dataset.state !== state) view.details.dataset.state = state;
    const heading = state === "thinking" ? "\u6B63\u5728\u601D\u8003\u2026" : state === "interrupted" ? "\u601D\u8003\u5DF2\u4E2D\u65AD" : "\u601D\u8003\u8FC7\u7A0B";
    if (view.title.textContent !== heading) view.title.textContent = heading;
    if (view.text !== text) {
      const follow = state === "thinking" && view.details.open && isNearEnd(view.content, 40);
      renderContent(view.content, text);
      view.text = text;
      if (follow) {
        if (view.content.isConnected) scrollToEnd(view.content);
        else requestAnimationFrame(() => {
          if (view.details.open && view.details.dataset.state === "thinking") scrollToEnd(view.content);
        });
      }
    }
    return view.details;
  }
  function latestQuestionId(conversation) {
    const last = conversation.messages.at(-1);
    const question = last?.role === "assistant" ? conversation.messages.at(-2) : last;
    return question?.role === "user" ? question.id : void 0;
  }
  function matchingPendingReplyAction(conversation) {
    const request = pendingReplyActions.get(conversation.id);
    if (!request) return;
    if ("questionId" in request) return request.questionId === latestQuestionId(conversation) ? request : void 0;
    const last = conversation.messages.at(-1);
    return request.answerId === last?.id && request.revision === last.continue_from ? request : void 0;
  }
  function conversationBusy(conversation) {
    return !conversation.loaded || conversationLoad?.id === conversation.id || pending.has(conversation.id) || selectingBranches.has(conversation.id) || isGenerating(conversation);
  }
  async function selectReply(conversation, messageId, previousMessageId) {
    if (conversationBusy(conversation)) return;
    const article = [...messagesElement.querySelectorAll("[data-message-id]")].find((element) => element.dataset.messageId === previousMessageId);
    const top = article?.getBoundingClientRect().top;
    selectingBranches.add(conversation.id);
    formError = "";
    renderMessages();
    updateComposer();
    try {
      const data = await api("/api/conversation/select", { conversation_id: conversation.id, message_id: messageId });
      if (!conversations.includes(conversation)) return;
      applyConversation(conversation, data, true);
      notices.delete(conversation.id);
    } catch (error) {
      if (currentUser && conversations.includes(conversation) && errorCode(error) !== "session_changed") {
        formError = error instanceof TypeError ? "\u65E0\u6CD5\u5207\u6362\u56DE\u590D\u7248\u672C\uFF0C\u8BF7\u91CD\u8BD5\u3002" : errorMessage(error);
        if (errorCode(error) === "conflict") {
          try {
            await refreshConversation(conversation);
          } catch {
          }
        }
      }
    } finally {
      selectingBranches.delete(conversation.id);
      if (currentUser && conversations.includes(conversation) && activeId === conversation.id) {
        render();
        const selected = [...messagesElement.querySelectorAll("[data-message-id]")].find((element) => element.dataset.messageId === messageId);
        if (selected && top !== void 0) scrollArea.scrollTop += selected.getBoundingClientRect().top - top;
        selected?.querySelector(".reply-version-count")?.focus({ preventScroll: true });
      }
    }
  }
  function replyVersionPicker(conversation, message) {
    const versions = message.versions;
    if (!versions || versions.total < 2) return null;
    const picker = document.createElement("div");
    picker.className = "reply-versions";
    picker.setAttribute("role", "group");
    picker.setAttribute("aria-label", "\u56DE\u590D\u7248\u672C");
    const count = document.createElement("span");
    count.className = "reply-version-count";
    count.tabIndex = -1;
    count.textContent = `${versions.index}/${versions.total}`;
    count.setAttribute("aria-label", `\u7B2C ${versions.index} \u4E2A\u56DE\u590D\uFF0C\u5171 ${versions.total} \u4E2A`);
    for (const direction of ["previous", "next"]) {
      const targetId = direction === "previous" ? versions.previous_id : versions.next_id;
      const button2 = document.createElement("button");
      button2.type = "button";
      button2.className = `icon-button reply-version-${direction}`;
      button2.title = direction === "previous" ? "\u4E0A\u4E00\u7248\u56DE\u590D" : "\u4E0B\u4E00\u7248\u56DE\u590D";
      button2.setAttribute("aria-label", button2.title);
      button2.disabled = !targetId || conversationBusy(conversation);
      button2.append(icon("chevron-down"));
      button2.addEventListener("click", () => {
        if (targetId) selectReply(conversation, targetId, message.id);
      });
      if (direction === "previous") picker.append(button2, count);
      else picker.append(button2);
    }
    return picker;
  }
  function createCopyButton(label, readText2) {
    const copy = document.createElement("button");
    copy.type = "button";
    copy.className = "icon-button";
    copy.title = label;
    copy.setAttribute("aria-label", label);
    copy.append(icon("copy"));
    let restore;
    copy.addEventListener("click", async () => {
      try {
        const text = readText2();
        if (navigator.clipboard?.writeText) await navigator.clipboard.writeText(text);
        else {
          const field = document.createElement("textarea");
          field.value = text;
          field.style.position = "fixed";
          field.style.opacity = "0";
          document.body.append(field);
          field.select();
          try {
            if (!document.execCommand("copy")) throw new Error("copy failed");
          } finally {
            field.remove();
            copy.focus({ preventScroll: true });
          }
        }
        copy.title = "\u5DF2\u590D\u5236";
        copy.replaceChildren(icon("check"));
      } catch {
        copy.title = "\u590D\u5236\u5931\u8D25\uFF0C\u8BF7\u9009\u62E9\u6587\u5B57\u590D\u5236";
        copy.replaceChildren(icon("copy"));
      }
      copy.setAttribute("aria-label", copy.title);
      window.clearTimeout(restore);
      restore = window.setTimeout(() => {
        copy.title = label;
        copy.setAttribute("aria-label", label);
        copy.replaceChildren(icon("copy"));
      }, 1600);
    });
    return copy;
  }
  function createMessageView(conversation, message) {
    const article = document.createElement("article");
    article.className = `message ${message.role}`;
    if (message.id) article.dataset.messageId = message.id;
    article.setAttribute("aria-label", message.role === "user" ? "\u4F60" : "AI \u7684\u56DE\u590D");
    const content = document.createElement("div");
    const actions = document.createElement("div");
    if (message.role === "user") {
      content.className = "user-message-text";
      actions.className = "message-actions user-message-actions";
      const time = document.createElement("time");
      time.hidden = true;
      const view2 = {
        role: "user",
        article,
        message,
        content,
        actions,
        time,
        copy: createCopyButton("\u590D\u5236\u63D0\u793A\u8BCD", () => view2.message.content)
      };
      actions.append(time, view2.copy);
      return view2;
    }
    content.className = "message-content";
    actions.className = "message-actions";
    const regenerate = document.createElement("button");
    regenerate.className = "regenerate-button";
    const view = {
      role: "assistant",
      article,
      message,
      content,
      actions,
      copy: createCopyButton("\u590D\u5236\u56DE\u590D", () => view.message.content),
      regenerate
    };
    regenerate.addEventListener("click", () => regenerateReply(conversation));
    return view;
  }
  function syncAssistantMessage(conversation, view, message) {
    const hasBody = Boolean(message.content.trim());
    const showRefusal = !hasBody && message.state === "completed" && message.finish_reason === "refusal";
    const bodyText = showRefusal ? "\u6A21\u578B\u62D2\u7EDD\u56DE\u7B54\u6B64\u95EE\u9898\u3002" : hasBody ? message.content : "";
    const interrupted = message.state !== "generating" && message.interrupted;
    view.copy.hidden = !hasBody;
    const showRegenerateLabel = !hasBody && !message.continue_from && (message.state === "failed" || message.state === "interrupted");
    if (view.showRegenerateLabel !== showRegenerateLabel) {
      view.showRegenerateLabel = showRegenerateLabel;
      const title = showRegenerateLabel ? "\u91CD\u65B0\u751F\u6210" : "\u91CD\u65B0\u751F\u6210\u8FD9\u6761\u56DE\u590D";
      view.regenerate.title = title;
      view.regenerate.setAttribute("aria-label", title);
      view.regenerate.classList.toggle("regenerate-labeled", showRegenerateLabel);
      view.regenerate.replaceChildren(icon("retry"), ...showRegenerateLabel ? ["\u91CD\u65B0\u751F\u6210"] : []);
    }
    if (message.continue_from) {
      if (!view.continueButton) {
        const continueButton = document.createElement("button");
        continueButton.type = "button";
        continueButton.className = "continue-button";
        continueButton.textContent = "\u7EE7\u7EED\u751F\u6210";
        continueButton.addEventListener("click", () => continueReply(conversation, view.message));
        view.continueButton = continueButton;
      }
    } else {
      view.continueButton = void 0;
    }
    const versionsKey = JSON.stringify(message.versions ?? null);
    if (view.versionsKey !== versionsKey) {
      view.versionsKey = versionsKey;
      view.versionsElement = replyVersionPicker(conversation, message);
    }
    const actionChildren = [view.copy];
    if (view.continueButton) actionChildren.push(view.continueButton);
    actionChildren.push(view.regenerate);
    if (view.versionsElement) actionChildren.push(view.versionsElement);
    syncChildren(view.actions, actionChildren);
    const parts = [];
    if (message.reasoning?.trim()) {
      const state = message.state === "generating" && !hasBody ? "thinking" : interrupted && !hasBody ? "interrupted" : "done";
      view.reasoning ?? (view.reasoning = createReasoningView(conversation, message.id, message.state === "generating"));
      parts.push(syncReasoningView(view.reasoning, message.reasoning, state, conversation, message.id));
    }
    if (hasBody || showRefusal) {
      if (view.bodyText !== bodyText) {
        renderContent(view.content, bodyText);
        view.bodyText = bodyText;
      }
      parts.push(view.content);
    }
    const noteText = message.error || (interrupted ? message.state ? "\u751F\u6210\u5DF2\u4E2D\u65AD\uFF0C\u4EE5\u4E0A\u662F\u5DF2\u6536\u5230\u7684\u5185\u5BB9\u3002" : "\u63A5\u6536\u5DF2\u4E2D\u65AD\uFF0C\u4EE5\u4E0A\u662F\u5DF2\u6536\u5230\u7684\u5185\u5BB9\u3002" : message.truncated ? "\u56DE\u590D\u8FBE\u5230\u957F\u5EA6\u9650\u5236\u3002" : "");
    if (noteText) {
      if (!view.note) {
        const note = document.createElement("p");
        note.className = "truncated-note";
        view.note = note;
      }
      if (view.note.textContent !== noteText) view.note.textContent = noteText;
      parts.push(view.note);
    }
    parts.push(view.actions);
    syncChildren(view.article, parts);
  }
  function syncMessageView(conversation, message) {
    let cache = message.id ? conversationMessageViews.get(conversation) : void 0;
    if (message.id && !cache) {
      cache = /* @__PURE__ */ new Map();
      conversationMessageViews.set(conversation, cache);
    }
    let view = message.id ? cache.get(message.id) : messageViews.get(message);
    if (!view || view.role !== message.role) {
      view = createMessageView(conversation, message);
      if (message.id) cache.set(message.id, view);
      else messageViews.set(message, view);
    }
    view.message = message;
    if (message.id && view.article.dataset.messageId !== message.id) {
      view.article.dataset.messageId = message.id;
    }
    if (view.role === "user") {
      const attachmentsKey = JSON.stringify(message.attachments ?? []);
      if (view.attachmentsKey !== attachmentsKey) {
        view.attachmentsKey = attachmentsKey;
        view.attachments = message.attachments?.length ? attachmentDrafts.messageCards(message.attachments, (file) => {
          if (activeId !== conversation.id || !currentUser || conversationBusy(conversation)) return;
          attachmentDrafts.reference(conversation.id, file);
          if (!prompt.disabled) prompt.focus({ preventScroll: true });
        }) : void 0;
      }
      const parts = [];
      if (view.attachments) parts.push(view.attachments);
      if (message.content) {
        if (view.bodyText !== message.content) view.content.textContent = message.content;
        view.bodyText = message.content;
        parts.push(view.content);
      }
      if (view.createdAt !== message.created_at) {
        view.createdAt = message.created_at;
        const sent = new Date(message.created_at ?? NaN);
        view.time.hidden = !Number.isFinite(sent.getTime());
        if (!view.time.hidden) {
          view.time.dateTime = sent.toISOString();
          view.time.title = sent.toLocaleString();
          view.time.textContent = sent.toLocaleTimeString(void 0, { hour: "numeric", minute: "2-digit" });
        }
      }
      view.copy.hidden = !message.content;
      if (!view.time.hidden || !view.copy.hidden) parts.push(view.actions);
      syncChildren(view.article, parts);
      return view;
    }
    syncAssistantMessage(conversation, view, message);
    return view;
  }
  function buildStreamElement() {
    const conversation = currentConversation();
    const flight = pending.get(activeId);
    const hasBody = Boolean(flight?.text.trim());
    const hasReasoning = Boolean(flight?.reasoning.trim());
    if (flight && (hasBody || hasReasoning || flight.continueId)) {
      let view = streamViews.get(flight);
      if (!view) {
        const article = document.createElement("article");
        article.className = "message assistant streaming";
        if (flight.continueId) article.dataset.messageId = flight.continueId;
        article.setAttribute("aria-label", "AI \u6B63\u5728\u56DE\u590D");
        const content = document.createElement("div");
        content.className = "message-content";
        view = { article, content, text: "" };
        streamViews.set(flight, view);
      }
      const parts = [];
      const messageId = flight.assistantId ?? flight.continueId;
      if (hasReasoning) {
        view.reasoning ?? (view.reasoning = createReasoningView(conversation, messageId, true));
        parts.push(syncReasoningView(view.reasoning, flight.reasoning, hasBody ? "done" : "thinking", conversation, messageId));
      }
      if (hasBody) {
        if (view.text !== flight.text) {
          renderContent(view.content, flight.text);
          view.text = flight.text;
        }
        parts.push(view.content);
      }
      syncChildren(view.article, parts);
      if (streamElement !== view.article) {
        const previous = streamElement;
        streamElement = view.article;
        if (previous?.parentElement) previous.replaceWith(streamElement);
      }
      return streamElement;
    }
    if (flight) {
      if (!streamElement?.classList.contains("pending")) {
        const previous = streamElement;
        const waiting = document.createElement("div");
        waiting.className = "pending";
        const dot = document.createElement("span");
        dot.className = "pending-dot";
        waiting.append(dot, document.createTextNode(!flight.assistantId && !flight.regenerate ? "\u6B63\u5728\u53D1\u9001\u5E76\u7B49\u5F85\u56DE\u590D\u2026" : "\u6B63\u5728\u7B49\u5F85\u56DE\u590D\u2026"));
        streamElement = waiting;
        if (previous?.parentElement) previous.replaceWith(streamElement);
      }
      return streamElement;
    }
    streamElement?.remove();
    streamElement = null;
    return null;
  }
  function renderMessages() {
    syncTurnMinHeight();
    const conversation = currentConversation();
    const anchor = conversation ? activeTurnByConversation.get(conversation.id) : void 0;
    const flight = conversation ? pending.get(conversation.id) : void 0;
    const currentStream = buildStreamElement();
    const turns = [];
    if (conversation) {
      const busy = conversationBusy(conversation);
      const last = conversation.messages.at(-1);
      const hiddenMessageId = flight?.continueId ?? (flight?.finished ? flight.assistantId : void 0);
      for (const message of conversation.messages) {
        if (hiddenMessageId && message.id === hiddenMessageId) continue;
        const view = syncMessageView(conversation, message);
        if (view.role === "assistant") {
          view.regenerate.hidden = message !== last;
          view.regenerate.disabled = busy;
          if (view.continueButton) {
            view.continueButton.hidden = message !== last;
            view.continueButton.disabled = busy;
          }
          if (message.versions && message.versions.total > 1) {
            view.article.querySelector(".reply-version-previous").disabled = busy || !message.versions.previous_id;
            view.article.querySelector(".reply-version-next").disabled = busy || !message.versions.next_id;
          }
        }
        if (message.role === "user" || !turns.length) {
          turns.push({ owner: view, userId: message.role === "user" ? message.id : void 0, articles: [view.article] });
        } else {
          turns[turns.length - 1].articles.push(view.article);
        }
      }
    }
    const hasPendingTurn = Boolean(flight && anchor && anchor.requestId === flight.requestId && !anchor.userMessageId);
    const attachStreamToLastTurn = Boolean(currentStream && !hasPendingTurn && turns.length);
    const turnElements = [];
    for (let index = 0; index < turns.length; ++index) {
      const turn = turns[index];
      let turnEl = turn.owner ? turnViews.get(turn.owner) : void 0;
      if (!turnEl) {
        if (anchor?.element && anchor.userMessageId && anchor.userMessageId === turn.userId) {
          turnEl = anchor.element;
        } else {
          turnEl = document.createElement("div");
          turnEl.className = "chat-turn";
        }
        if (turn.owner) turnViews.set(turn.owner, turnEl);
      }
      const active = Boolean(anchor?.userMessageId && turn.userId && anchor.userMessageId === turn.userId);
      turnEl.classList.toggle("active-turn", active);
      if (active && anchor) anchor.element = turnEl;
      const children = attachStreamToLastTurn && index === turns.length - 1 && currentStream ? [...turn.articles, currentStream] : turn.articles;
      syncChildren(turnEl, children);
      turnElements.push(turnEl);
    }
    if (hasPendingTurn && anchor) {
      let pendingTurnEl = anchor.element;
      if (!pendingTurnEl || turnElements.includes(pendingTurnEl)) {
        pendingTurnEl = document.createElement("div");
        pendingTurnEl.className = "chat-turn active-turn";
        anchor.element = pendingTurnEl;
      } else {
        pendingTurnEl.classList.add("active-turn");
      }
      syncChildren(pendingTurnEl, currentStream ? [currentStream] : []);
      turnElements.push(pendingTurnEl);
    } else if (currentStream && !attachStreamToLastTurn) {
      const fallbackTurn = document.createElement("div");
      fallbackTurn.className = "chat-turn";
      fallbackTurn.append(currentStream);
      turnElements.push(fallbackTurn);
    }
    syncChildren(messagesElement, turnElements);
    trackLatestReply();
  }
  function renderPendingReply() {
    const nextStream = buildStreamElement();
    if (!nextStream) return;
    const lastTurn = messagesElement.lastElementChild;
    const target = lastTurn instanceof HTMLElement && lastTurn.classList.contains("chat-turn") ? lastTurn : messagesElement;
    if (nextStream.parentElement !== target || target.lastElementChild !== nextStream) {
      target.append(nextStream);
    }
    trackLatestReply();
  }
  function updateComposer() {
    const conversation = currentConversation();
    const creating = activeId === null && creatingConversation !== null;
    const loading2 = conversationLoad !== null;
    const detailError = activeId ? conversationErrors.get(activeId) : void 0;
    const unloaded = activeId !== null && !conversation?.loaded;
    const waiting = pending.has(activeId);
    const flight = pending.get(activeId);
    const thinking = flight?.reasoning.trim() && !flight.text.trim();
    const saving = Boolean(flight && !flight.assistantId && !flight.regenerate && !flight.continueId);
    const unanswered = conversation?.messages.at(-1)?.role === "user";
    const remote = isGenerating(conversation);
    const selecting = Boolean(conversation && selectingBranches.has(conversation.id));
    const activeUnsent = matchingPendingSend(activeId);
    const uncertainSend = activeUnsent?.rejected ? void 0 : activeUnsent;
    const activeReplyAction = !activeUnsent && conversation ? matchingPendingReplyAction(conversation) : void 0;
    const verifying = Boolean(flight?.verifying);
    const promptTooLong = prompt.value.length > maxPromptLength;
    prompt.setAttribute("aria-invalid", String(promptTooLong));
    prompt.disabled = !currentUser || loading2 || unloaded || creating || waiting && !verifying || remote || selecting || Boolean(unanswered);
    prompt.placeholder = loading2 || unloaded ? "\u7B49\u5F85\u5BF9\u8BDD\u52A0\u8F7D" : thinking ? "\u6B63\u5728\u601D\u8003\u2026" : creating ? "\u6B63\u5728\u521B\u5EFA\u5BF9\u8BDD\u2026" : saving ? "\u6B63\u5728\u53D1\u9001\u2026" : waiting ? "\u6B63\u5728\u7B49\u5F85\u56DE\u590D\u2026" : unanswered ? "\u91CD\u8BD5\u4E0A\u4E00\u6761\u6D88\u606F\uFF0C\u6216\u65B0\u5EFA\u5BF9\u8BDD" : "\u6709\u4EC0\u4E48\u6211\u53EF\u4EE5\u5E2E\u4F60\uFF1F";
    const chosen = selectedModel();
    const supportsImages = chosen?.supports_image_input === true;
    const hasFiles = attachmentDrafts.hasFiles(activeId);
    addFilesButton.disabled = prompt.disabled || waiting || Boolean(uncertainSend);
    attachmentDrafts.render(activeId, supportsImages, addFilesButton.disabled);
    sendButton.hidden = waiting;
    stopButton.hidden = !waiting;
    stopButton.disabled = Boolean(flight?.stopped || flight?.finished);
    const replyAction = Boolean(flight?.regenerate || flight?.continueId);
    const stopLabel = verifying ? replyAction ? "\u53D6\u6D88\u751F\u6210" : "\u53D6\u6D88\u53D1\u9001" : "\u505C\u6B62\u751F\u6210";
    stopButton.title = stopLabel;
    stopButton.setAttribute("aria-label", stopLabel);
    sendButton.disabled = waiting || prompt.disabled || promptTooLong || !prompt.value.trim() && !hasFiles || !chosen || !attachmentDrafts.ready(activeId, supportsImages) || Boolean(uncertainSend);
    modelSelect.disabled = loading2 || unloaded || creating || selecting || !models.length;
    if (modelSelect.disabled) closeModelMenu();
    messagesElement.setAttribute("aria-busy", String(waiting || remote || loading2 || unloaded && !detailError));
    const canRetryCreate = activeId === null && Boolean(createError && (prompt.value.trim() || hasFiles));
    const canRetryLoad = Boolean(detailError);
    const canRetrySaved = !activeUnsent && (unanswered || failures.has(activeId) && Boolean(conversation?.messages.at(-1)));
    const canResendDraft = activeUnsent?.rejected && chosen && !remote;
    const canRetrySend = !remote && (uncertainSend || canResendDraft || activeReplyAction || canRetryCreate || canRetrySaved);
    retryButton.hidden = loading2 || creating || waiting || selecting || !(canRetryLoad || canRetrySend);
    const originalRequest = canRetrySend ? uncertainSend ?? activeReplyAction : void 0;
    const retryModel = originalRequest && "model" in originalRequest ? originalRequest.model : void 0;
    retryButton.textContent = originalRequest ? "\u91CD\u8BD5\u539F\u8BF7\u6C42" : canRetryLoad && !canResendDraft ? "\u5237\u65B0\u5BF9\u8BDD" : "\u91CD\u8BD5";
    retryButton.title = retryModel ? `\u4F7F\u7528\u539F\u8BF7\u6C42\u91CD\u8BD5\uFF08${retryModel.provider} / ${retryModel.model}\uFF09` : "";
    const lengthError = promptTooLong ? `\u6D88\u606F\u6700\u591A\u53EF\u8F93\u5165 ${maxPromptLength.toLocaleString("en-US")} \u4E2A\u5B57\u7B26\uFF0C\u8BF7\u7F29\u77ED\u5185\u5BB9\u540E\u53D1\u9001\u3002` : "";
    const error = lengthError || formError || activeUnsent?.error || activeReplyAction?.error || failures.get(activeId) || (activeId === null ? createError : detailError) || modelError || historyError;
    const notice = notices.get(activeId) || "";
    status.classList.toggle("error", Boolean(error));
    status.textContent = error || notice || (loading2 || unloaded ? "\u6B63\u5728\u52A0\u8F7D\u5BF9\u8BDD\u2026" : "") || (remote && !waiting ? "\u56DE\u590D\u4ECD\u5728\u751F\u6210\uFF0C\u5386\u53F2\u4F1A\u81EA\u52A8\u66F4\u65B0\u3002" : "") || (flight?.stopped || flight?.finished ? "\u6B63\u5728\u66F4\u65B0\u5BF9\u8BDD\u2026" : "") || (verifying ? replyAction ? "\u4EBA\u673A\u9A8C\u8BC1\u901A\u8FC7\u540E\u751F\u6210\u3002" : "\u4EBA\u673A\u9A8C\u8BC1\u901A\u8FC7\u540E\u53D1\u9001\u3002" : "") || (creating ? "\u6B63\u5728\u521B\u5EFA\u5BF9\u8BDD\u2026" : thinking ? "\u6B63\u5728\u601D\u8003\uFF0C\u53EF\u4EE5\u968F\u65F6\u505C\u6B62\u3002" : saving ? "\u6B63\u5728\u53D1\u9001\u6D88\u606F\u2026" : waiting ? "\u6B63\u5728\u751F\u6210\uFF0C\u53EF\u4EE5\u968F\u65F6\u505C\u6B62\u3002" : "") || (unanswered && !waiting ? "\u4E0A\u4E00\u6761\u6D88\u606F\u8FD8\u672A\u6536\u5230\u56DE\u590D\uFF0C\u53EF\u4EE5\u91CD\u8BD5\u3002" : "");
  }
  function render() {
    const conversation = currentConversation();
    const title = conversation?.title || (activeId === null ? "\u65B0\u5BF9\u8BDD" : "\u5BF9\u8BDD");
    if (renamingTarget && !conversations.some((item) => item.id === renamingTarget.id)) {
      renamingTarget = null;
    }
    if (renamingTarget?.source === "topbar" && renamingTarget.id !== conversation?.id) {
      renamingTarget = null;
    }
    workspace.classList.toggle("empty", activeId === null);
    conversationTitleEl.textContent = title;
    syncRenameUi(conversation);
    document.title = library.isOpen() ? "Chat \xB7 Library" : `Chat \xB7 ${title}`;
    syncModelSelect();
    renderList();
    renderMessages();
    updateComposer();
  }
  function resizePrompt() {
    prompt.style.height = "auto";
    prompt.style.height = `${Math.min(prompt.scrollHeight, 220)}px`;
  }
  function syncTurnMinHeight() {
    const style = getComputedStyle(messagesElement);
    const padY = (parseFloat(style.paddingTop) || 0) + (parseFloat(style.paddingBottom) || 0);
    const minHeight = Math.max(0, Math.floor(scrollArea.clientHeight - padY));
    messagesElement.style.setProperty("--chat-turn-min-height", `${minHeight}px`);
  }
  function scrollTurnToTop(turnEl, behavior = "smooth") {
    if (!turnEl || !turnEl.isConnected) return;
    const paddingTop = parseFloat(getComputedStyle(messagesElement).paddingTop) || 0;
    const offset = turnEl.getBoundingClientRect().top - scrollArea.getBoundingClientRect().top - paddingTop;
    if (Math.abs(offset) < 1) return;
    scrollArea.scrollTo({ top: scrollArea.scrollTop + offset, behavior });
  }
  function alignConversationView(id) {
    if (!id) return;
    const conversation = currentConversation();
    const anchor = activeTurnByConversation.get(id);
    if (anchor?.element) {
      scrollTurnToTop(anchor.element, "instant");
      return;
    }
    if (conversation && isGenerating(conversation)) {
      const lastUser = [...conversation.messages].reverse().find((message) => message.role === "user" && message.id);
      if (lastUser?.id) {
        activeTurnByConversation.set(id, { userMessageId: lastUser.id, scrolled: true });
        renderMessages();
        const updated = activeTurnByConversation.get(id);
        if (updated?.element) {
          scrollTurnToTop(updated.element, "instant");
          return;
        }
      }
    }
    scrollToEnd();
  }
  if (typeof ResizeObserver !== "undefined") {
    new ResizeObserver(() => syncTurnMinHeight()).observe(scrollArea);
  }
  var latestReplyResize = typeof ResizeObserver !== "undefined" ? new ResizeObserver(updateJumpToLatest) : void 0;
  latestReplyResize?.observe(scrollArea);
  latestReplyResize?.observe(messagesElement);
  scrollArea.addEventListener("scroll", updateJumpToLatest, { passive: true });
  jumpToLatestButton.addEventListener("click", () => {
    const distance = latestReplyDistance();
    if (distance <= 0) return;
    const padding = parseFloat(getComputedStyle(messagesElement).paddingBottom) || 0;
    scrollArea.focus({ preventScroll: true });
    scrollArea.scrollBy({ top: distance + padding, behavior: "auto" });
  });
  function trackLatestReply() {
    const last = messagesElement.lastElementChild?.lastElementChild;
    const reply = last?.classList.contains("assistant") ? last : void 0;
    if (latestReply === reply) return;
    if (latestReply) latestReplyResize?.unobserve(latestReply);
    latestReply = reply;
    if (reply) latestReplyResize?.observe(reply);
    updateJumpToLatest();
  }
  function latestReplyDistance() {
    if (!latestReply || !scrollArea.clientHeight) return 0;
    const viewportBottom = scrollArea.getBoundingClientRect().top + scrollArea.clientHeight;
    return latestReply.getBoundingClientRect().bottom - viewportBottom;
  }
  function updateJumpToLatest() {
    jumpToLatestButton.hidden = latestReplyDistance() <= 2;
  }
  function scrollToEnd(target = scrollArea) {
    target.scrollTo({ top: target.scrollHeight, behavior: "instant" });
  }
  function isNearEnd(target = scrollArea, threshold = 120) {
    return target.scrollHeight - target.scrollTop - target.clientHeight < threshold;
  }
  function renderReplyProgress() {
    syncModelSelect();
    renderMessages();
    updateComposer();
  }
  function modelKey(model) {
    return JSON.stringify([model.provider, model.model]);
  }
  function findModel(choice) {
    return choice?.provider && choice.model ? models.find((model) => model.provider === choice.provider && model.model === choice.model) || null : null;
  }
  function matchedConversationModel(conversation) {
    return findModel(conversation);
  }
  function selectedModel(conversation = currentConversation()) {
    return (conversation ? matchedConversationModel(conversation) : findModel(defaultModel)) || models[0] || null;
  }
  function selectedReasoningEffort(model, conversation = currentConversation()) {
    let effort;
    if (conversation) {
      const matched = matchedConversationModel(conversation);
      effort = matched && matched.provider === model.provider && matched.model === model.model ? conversation.reasoningEffort : void 0;
    } else {
      effort = defaultReasoningEffort;
    }
    return effort && model.reasoning_efforts?.includes(effort) ? effort : model.reasoning_efforts?.[0];
  }
  function syncModelSelect() {
    const chosen = selectedModel();
    const effort = chosen ? selectedReasoningEffort(chosen) : void 0;
    const modelLabel = chosen ? `${chosen.provider} / ${chosen.model}` : models.length ? "\u6A21\u578B\u4E0D\u53EF\u7528" : modelError ? "\u6A21\u578B\u52A0\u8F7D\u5931\u8D25" : "\u6B63\u5728\u52A0\u8F7D\u6A21\u578B\u2026";
    const effortLabel = effort === "max" ? "Max" : "High";
    const label = effort ? `${modelLabel} \xB7 ${effortLabel}` : modelLabel;
    $("#model-label").textContent = modelLabel;
    const modelEffort = $("#model-effort-label");
    modelEffort.hidden = !effort;
    modelEffort.textContent = effortLabel;
    modelSelect.title = label;
    modelSelect.setAttribute("aria-label", `\u9009\u62E9\u6A21\u578B\u548C\u601D\u8003\u5F3A\u5EA6\uFF1A${label}`);
    const key = chosen ? modelKey(chosen) : null;
    for (const option of modelOptions.querySelectorAll("button")) {
      option.setAttribute("aria-pressed", String(option.value === key));
    }
    modelOptions.hidden = Boolean(effort) && !choosingModel;
    effortOptions.hidden = !effort;
    modelOptionsToggle.setAttribute("aria-expanded", String(!modelOptions.hidden));
    modelOptionsToggle.setAttribute("aria-label", `\u5207\u6362\u6A21\u578B\uFF1A${modelLabel}`);
    modelOptionsToggle.title = modelLabel;
    $("#effort-model-label").textContent = chosen?.model ?? "";
    $("#effort-label").textContent = effortLabel;
    const efforts = chosen?.reasoning_efforts;
    effortControl.hidden = choosingModel || !efforts?.includes("high") || !efforts.includes("max");
    effortSlider.value = effort === "max" ? "1" : "0";
    effortSlider.setAttribute("aria-valuetext", effortLabel);
    effortSlider.classList.toggle("max", effort === "max");
    positionModelMenu();
  }
  function focusModelOption() {
    (modelOptions.querySelector('[aria-pressed="true"]') || modelOptions.querySelector("button"))?.focus();
  }
  function closeModelMenu() {
    modelMenu.hidePopover();
    modelSelect.setAttribute("aria-expanded", "false");
  }
  function openModelMenu() {
    if (modelSelect.disabled || modelMenu.matches(":popover-open")) return;
    choosingModel = false;
    syncModelSelect();
    modelMenu.showPopover({ source: modelSelect });
    modelSelect.setAttribute("aria-expanded", "true");
    positionModelMenu();
    if (effortOptions.hidden) focusModelOption();
    else if (effortControl.hidden) modelOptionsToggle.focus();
    else effortSlider.focus();
  }
  function positionModelMenu() {
    if (!modelMenu.matches(":popover-open")) return;
    const trigger = modelSelect.getBoundingClientRect();
    const gap = 8;
    const above = trigger.top - gap - 12;
    const below = window.innerHeight - trigger.bottom - gap - 12;
    const openAbove = above >= Math.min(modelMenu.scrollHeight, 360) || above > below;
    modelMenu.style.maxHeight = `${Math.max(0, Math.min(360, openAbove ? above : below))}px`;
    const menu = modelMenu.getBoundingClientRect();
    modelMenu.style.left = `${Math.max(12, Math.min(trigger.right - menu.width, window.innerWidth - menu.width - 12))}px`;
    modelMenu.style.top = `${openAbove ? trigger.top - gap - menu.height : trigger.bottom + gap}px`;
  }
  function renderModelOptions() {
    modelOptions.querySelectorAll("button").forEach((button2) => button2.remove());
    for (const model of models) {
      const option = document.createElement("button");
      option.type = "button";
      option.value = modelKey(model);
      option.className = "model-option";
      option.title = `${model.provider} / ${model.model}`;
      const name = document.createElement("span");
      name.className = "model-option-name";
      name.textContent = option.title;
      option.append(name, icon("check"));
      option.addEventListener("click", () => {
        const conversation = currentConversation();
        if (option.getAttribute("aria-pressed") !== "true") {
          if (conversation) {
            conversation.provider = model.provider;
            conversation.model = model.model;
            conversation.reasoningEffort = void 0;
            conversation.modelManual = true;
            conversation.modelManualVersion = (conversation.modelManualVersion ?? 0) + 1;
          } else {
            defaultModel = model;
            defaultReasoningEffort = void 0;
          }
        }
        choosingModel = false;
        syncModelSelect();
        updateComposer();
        if (effortOptions.hidden) {
          closeModelMenu();
          modelSelect.focus();
        } else modelOptionsToggle.focus();
      });
      modelOptions.append(option);
    }
  }
  async function loadModels() {
    modelError = "";
    try {
      const data = await api("/api/models");
      if (!Array.isArray(data.models) || !data.models.length || !data.models.every((item) => typeof item.provider === "string" && typeof item.model === "string" && (item.reasoning_efforts === void 0 || Array.isArray(item.reasoning_efforts) && item.reasoning_efforts.every(isReasoningEffort)))) {
        throw new Error("\u6CA1\u6709\u53EF\u7528\u6A21\u578B\uFF0C\u8BF7\u68C0\u67E5\u540E\u7AEF\u914D\u7F6E\u3002");
      }
      models = data.models;
      if (!findModel(defaultModel)) {
        defaultModel = models[0] ?? null;
        defaultReasoningEffort = void 0;
      }
      renderModelOptions();
    } catch (error) {
      if (!currentUser || errorCode(error) === "session_changed") return;
      modelError = error instanceof TypeError ? "\u65E0\u6CD5\u8FDE\u63A5\u540E\u7AEF\uFF0C\u8BF7\u786E\u8BA4\u670D\u52A1\u5DF2\u542F\u52A8\u3002" : errorMessage(error);
    }
    $("#reload-models").hidden = !modelError;
    render();
  }
  modelSelect.addEventListener("click", (event) => {
    event.preventDefault();
    if (modelMenu.matches(":popover-open")) closeModelMenu();
    else openModelMenu();
  });
  modelSelect.addEventListener("keydown", (event) => {
    if (event.key === "ArrowDown" || event.key === "ArrowUp") {
      event.preventDefault();
      openModelMenu();
    }
  });
  modelMenu.addEventListener("toggle", (event) => {
    modelSelect.setAttribute("aria-expanded", String(event.newState === "open"));
  });
  modelOptionsToggle.addEventListener("click", () => {
    choosingModel = !choosingModel;
    syncModelSelect();
    if (choosingModel) focusModelOption();
  });
  effortSlider.addEventListener("input", () => {
    const effort = effortSlider.valueAsNumber === 1 ? "max" : "high";
    const conversation = currentConversation();
    const model = selectedModel(conversation);
    if (!model?.reasoning_efforts?.includes(effort)) return;
    if (conversation) {
      conversation.provider = model.provider;
      conversation.model = model.model;
      conversation.reasoningEffort = effort;
      conversation.modelManual = true;
      conversation.modelManualVersion = (conversation.modelManualVersion ?? 0) + 1;
    } else defaultReasoningEffort = effort;
    syncModelSelect();
  });
  modelMenu.addEventListener("keydown", (event) => {
    if (event.key === "Escape") {
      event.preventDefault();
      closeModelMenu();
      modelSelect.focus();
    } else if (event.key === "Enter" && event.target === effortSlider) {
      event.preventDefault();
    }
  });
  modelOptions.addEventListener("keydown", (event) => {
    const options = [...modelOptions.querySelectorAll("button")];
    const index = options.findIndex((option) => option === event.target);
    if (index === -1) return;
    let next = index;
    if (event.key === "ArrowUp") next = (index + options.length - 1) % options.length;
    else if (event.key === "ArrowDown") next = (index + 1) % options.length;
    else if (event.key === "Home") next = 0;
    else if (event.key === "End") next = options.length - 1;
    else return;
    event.preventDefault();
    options[next]?.focus();
  });
  modelMenu.addEventListener("focusout", (event) => {
    if (event.relatedTarget instanceof Node && event.relatedTarget !== modelSelect && !modelMenu.contains(event.relatedTarget)) {
      closeModelMenu();
    }
  });
  window.addEventListener("resize", positionModelMenu);
  $("#reload-models").addEventListener("click", loadModels);
  stopButton.addEventListener("click", async () => {
    const conversationId = activeId;
    if (!conversationId) return;
    const flight = pending.get(conversationId);
    if (!flight || flight.stopped || flight.finished) return;
    flight.stopped = true;
    updateComposer();
    if (flight.verifying) {
      flight.controller.abort();
      return;
    }
    try {
      await api("/api/chat/stop", { conversation_id: conversationId, request_id: flight.requestId }, AbortSignal.timeout(400));
    } catch {
    } finally {
      flight.controller.abort();
    }
  });
  function isRecord(value) {
    return typeof value === "object" && value !== null && !Array.isArray(value);
  }
  async function readEvents(response, onEvent) {
    if (!response.headers.get("content-type")?.includes("text/event-stream") || !response.body)
      throw new Error("\u540E\u7AEF\u6CA1\u6709\u8FD4\u56DE\u6D41\u5F0F\u56DE\u590D\u3002");
    const reader = response.body.getReader();
    const decoder = new TextDecoder("utf-8", { fatal: true });
    let buffer = "", event = "", eventSize = 0;
    let data = [];
    function line(text) {
      if (!text) {
        if (data.length) {
          const payload = JSON.parse(data.join("\n"));
          if (!isRecord(payload)) throw new Error("\u56DE\u590D\u4E8B\u4EF6\u683C\u5F0F\u5F02\u5E38\u3002");
          const stop = onEvent(event || "message", payload);
          event = "";
          data = [];
          eventSize = 0;
          return stop;
        }
        event = "";
        return false;
      }
      if (text.startsWith(":")) return false;
      const colon = text.indexOf(":");
      const field = colon < 0 ? text : text.slice(0, colon);
      let value = colon < 0 ? "" : text.slice(colon + 1);
      if (value.startsWith(" ")) value = value.slice(1);
      if (field === "event") event = value;
      if (field === "data") {
        data.push(value);
        eventSize += value.length + 1;
      }
      if (eventSize > 1024 * 1024) throw new Error("\u56DE\u590D\u4E8B\u4EF6\u8FC7\u5927\uFF0C\u5DF2\u505C\u6B62\u63A5\u6536\u3002");
      return false;
    }
    try {
      for (; ; ) {
        const { value, done } = await reader.read();
        buffer += decoder.decode(value, { stream: !done });
        let match;
        while (match = /\r\n|\r|\n/.exec(buffer)) {
          if (!done && match[0] === "\r" && match.index === buffer.length - 1) break;
          const text = buffer.slice(0, match.index);
          buffer = buffer.slice(match.index + match[0].length);
          if (line(text)) return;
        }
        if (buffer.length + eventSize > 1024 * 1024) throw new Error("\u56DE\u590D\u4E8B\u4EF6\u8FC7\u5927\uFF0C\u5DF2\u505C\u6B62\u63A5\u6536\u3002");
        if (done) throw new ApiError("\u8FDE\u63A5\u610F\u5916\u4E2D\u65AD\uFF0C\u56DE\u590D\u672A\u5B8C\u6574\u63A5\u6536\u3002", "stream_incomplete");
      }
    } finally {
      await reader.cancel().catch(() => {
      });
      reader.releaseLock();
    }
  }
  function paintStream(id) {
    if (activeId !== id || streamFrame !== null) return;
    streamFrame = requestAnimationFrame(() => {
      streamFrame = null;
      renderPendingReply();
      updateComposer();
    });
  }
  function validateChatContext(messages) {
    const encoder = new TextEncoder();
    let userBytes = 0;
    let assistantBytes = 0;
    for (const message of messages) {
      const bytes = encoder.encode(message.content).byteLength;
      if (message.role === "user") userBytes += bytes;
      else assistantBytes += bytes;
    }
    if (messages.length <= 200 && userBytes <= 240 * 1024 && assistantBytes <= 4 * 1024 * 1024) return true;
    formError = "\u5BF9\u8BDD\u5185\u5BB9\u8FC7\u957F\uFF0C\u8BF7\u65B0\u5EFA\u5BF9\u8BDD\u7EE7\u7EED\u3002";
    updateComposer();
    return false;
  }
  function regenerateReply(conversation) {
    const questionId = latestQuestionId(conversation);
    if (!questionId) return;
    const messages = conversation.messages;
    const last = messages.at(-1);
    const previousAnswer = last?.role === "assistant" ? last : void 0;
    const previous = matchingPendingReplyAction(conversation);
    if (chatCredentialEnabled && previous && "questionId" in previous && previous.previousAssistantId === previousAnswer?.id) return requestReply(conversation, previous, true);
    const context = previousAnswer ? messages.slice(0, -1) : messages;
    if (!validateChatContext(context)) return;
    const model = selectedModel(conversation);
    if (!model) {
      formError = "\u5F53\u524D\u6A21\u578B\u4E0D\u53EF\u7528\uFF0C\u8BF7\u5207\u6362\u6A21\u578B\u540E\u91CD\u8BD5\u3002";
      updateComposer();
      return;
    }
    return requestReply(conversation, {
      questionId,
      previousAssistantId: previousAnswer?.id,
      model,
      reasoningEffort: selectedReasoningEffort(model, conversation),
      requestId: makeId(),
      error: ""
    });
  }
  function continueReply(conversation, message) {
    if (!message.id || !message.continue_from || conversation.messages.at(-1) !== message) return;
    const previous = matchingPendingReplyAction(conversation);
    if (previous && "answerId" in previous) return requestReply(conversation, previous, true);
    return requestReply(conversation, {
      answerId: message.id,
      revision: message.continue_from,
      requestId: makeId(),
      error: ""
    });
  }
  function reconcileUnconfirmedReply(conversation, request, error, refreshed, retry) {
    if (error.code === "chat_request_in_progress") return;
    const { id } = conversation;
    const queueRejected = !chatCredentialEnabled && error.status === 503 && error.code === "unavailable" && error.message === "\u6A21\u578B\u4EFB\u52A1\u961F\u5217\u5DF2\u6EE1\uFF0C\u8BF7\u7A0D\u540E\u91CD\u8BD5\u3002";
    const existingRequest = retry && error.status === 409 && error.code === "conflict" && error.message === "\u8BE5\u8BF7\u6C42\u5DF2\u5904\u7406\u6216\u6B63\u5728\u751F\u6210\uFF0C\u8BF7\u5237\u65B0\u5386\u53F2\u540E\u91CD\u8BD5\u3002";
    const recorded = queueRejected || existingRequest;
    const rejected = !retry && error.status !== void 0 && error.status >= 400 && error.status < 500;
    if ("answerId" in request && (refreshed && !isGenerating(conversation) && matchingPendingReplyAction(conversation) !== request || error.status === 409 && error.message === "\u5F53\u524D\u56DE\u590D\u5DF2\u53D8\u5316\uFF0C\u8BF7\u5237\u65B0\u5386\u53F2\u540E\u7EE7\u7EED\u751F\u6210\u3002" || error.status === 400 && error.message === "\u6B64\u56DE\u590D\u65E0\u6CD5\u7EE7\u7EED\u751F\u6210\u3002")) {
      pendingReplyActions.delete(id);
      return;
    }
    if (!recorded && !rejected) return;
    if (recorded && (!refreshed || isGenerating(conversation))) return;
    const answer = conversation.messages.at(-1);
    if ("content" in request) {
      const question = conversation.messages.at(-2);
      const completedDuringRetry = existingRequest && answer?.state === "completed";
      const saved = refreshed && question?.role === "user" && question.id && question.content === request.content && selectionsKey(question.attachments) === selectionsKey(request.attachments) && question.parent_id === request.parentId && answer?.role === "assistant" && answer.parent_id === question.id && (completedDuringRetry || answer.state === "failed" || answer.state === "interrupted");
      if (saved) {
        clearConfirmedSend(id, request);
        if (!completedDuringRetry) {
          failures.set(id, existingRequest ? answer.error || "\u751F\u6210\u5DF2\u7ED3\u675F\uFF0C\u8BF7\u91CD\u65B0\u751F\u6210\u3002" : request.error);
        }
      } else if (recorded) {
        pendingSends.delete(id);
        notices.set(id, "\u539F\u8BF7\u6C42\u5DF2\u7ED3\u675F\uFF0C\u8BF7\u5728\u5386\u53F2\u4E2D\u67E5\u770B\u3002");
      } else {
        request.rejected = true;
      }
    } else {
      if ("answerId" in request) {
        if (matchingPendingReplyAction(conversation) === request) return;
        pendingReplyActions.delete(id);
        if (!refreshed) failures.set(id, request.error);
        return;
      }
      pendingReplyActions.delete(id);
      const completedDuringRetry = existingRequest && answer?.role === "assistant" && answer.state === "completed" && answer.id !== request.previousAssistantId;
      if (!completedDuringRetry && latestQuestionId(conversation) === request.questionId) {
        failures.set(id, existingRequest ? "\u751F\u6210\u5DF2\u7ED3\u675F\uFF0C\u8BF7\u91CD\u65B0\u751F\u6210\u3002" : request.error);
      }
    }
  }
  async function postChatRequest(body, epoch, signal) {
    if (epoch !== authEpoch) throw new ApiError("\u8D26\u53F7\u5DF2\u5207\u6362\u3002", "session_changed");
    signal.throwIfAborted();
    const response = await fetch(`${apiBase}/api/chat`, {
      method: "POST",
      credentials: "include",
      headers: apiHeaders(true),
      body: JSON.stringify(body),
      signal
    });
    if (epoch !== authEpoch) throw new ApiError("\u8D26\u53F7\u5DF2\u5207\u6362\u3002", "session_changed", response.status);
    if (response.ok) return response;
    const data = await response.json().catch(() => null);
    if (epoch !== authEpoch) throw new ApiError("\u8D26\u53F7\u5DF2\u5207\u6362\u3002", "session_changed", response.status);
    const error = generationError(data, response.status);
    handleSessionFailure(error.code);
    return error;
  }
  async function requestReply(conversation, request, retry = false) {
    const id = conversation.id;
    if (conversationBusy(conversation)) return;
    request.error = "";
    if ("content" in request) pendingSends.set(id, request);
    else pendingReplyActions.set(id, request);
    const base = { stream: true, conversation_id: id, request_id: request.requestId };
    const continuing = "answerId" in request;
    const prefix = continuing ? conversation.messages.at(-1) : void 0;
    const requestBody = continuing ? { ...base, continue_message_id: request.answerId, continue_from: request.revision } : {
      ...base,
      provider: request.model.provider,
      model: request.model.model,
      reasoning_effort: request.reasoningEffort,
      ..."content" in request ? {
        content: request.content,
        attachments: request.attachments?.map(({ id: id2, mode }) => ({ id: id2, mode }))
      } : { regenerate_message_id: request.questionId }
    };
    const epoch = authEpoch;
    const flight = {
      controller: new AbortController(),
      requestId: request.requestId,
      text: prefix?.content || "",
      reasoning: prefix?.reasoning || "",
      regenerate: "questionId" in request,
      continueId: continuing ? request.answerId : void 0,
      stopped: false,
      finished: false
    };
    pending.set(id, flight);
    failures.delete(id);
    notices.delete(id);
    conversationErrors.delete(id);
    if (activeId === id) formError = "";
    const manualVersion = conversation.modelManualVersion ?? 0;
    if (!retry && !continuing) {
      conversation.provider = request.model.provider;
      conversation.model = request.model.model;
      conversation.reasoningEffort = request.reasoningEffort;
    }
    if ("content" in request) {
      const lastMessage = conversation.messages.at(-1);
      if (retry && lastMessage?.role === "user" && lastMessage.id) {
        activeTurnByConversation.set(id, { userMessageId: lastMessage.id, requestId: request.requestId });
      } else if (!retry || !activeTurnByConversation.has(id)) {
        activeTurnByConversation.set(id, { requestId: request.requestId });
      }
    } else if ("questionId" in request) {
      activeTurnByConversation.set(id, { userMessageId: request.questionId });
    }
    if (activeId === id) {
      render();
      if ("content" in request || "questionId" in request) {
        const anchor = activeTurnByConversation.get(id);
        if (anchor?.element && !anchor.scrolled) {
          anchor.scrolled = true;
          scrollTurnToTop(anchor.element, "smooth");
        }
      }
    } else renderList();
    let savedFlightError = "";
    let quotaError = "";
    let responseError;
    try {
      const { signal } = flight.controller;
      let response = await postChatRequest(requestBody, epoch, signal);
      for (let retries = 0; retries < 2 && response instanceof ApiError && requiresChatCredential(response) && !flight.stopped; retries++) {
        flight.verifying = true;
        if (activeId === id) updateComposer();
        await verifyChatForRequest(signal);
        flight.verifying = false;
        if (activeId === id) updateComposer();
        response = await postChatRequest(requestBody, epoch, signal);
      }
      if (response instanceof ApiError) {
        responseError = response;
        throw response;
      }
      const verification = chatVerification;
      if (verification) {
        void verification.promise.then(() => {
          if (epoch === authEpoch) refreshChatCredential();
        }, () => {
        });
      } else refreshChatCredential();
      await readEvents(response, (event, data) => {
        if (epoch !== authEpoch || !conversations.includes(conversation)) return true;
        if (event === "meta") {
          if (typeof data.user_message_id !== "string" || typeof data.assistant_message_id !== "string") throw new Error("\u56DE\u590D\u6D88\u606F ID \u5F02\u5E38\u3002");
          const firstMeta = flight.assistantId === void 0;
          flight.assistantId = data.assistant_message_id;
          if (continuing && flight.assistantId !== request.answerId) throw new Error("\u56DE\u590D\u6D88\u606F ID \u5F02\u5E38\u3002");
          if (firstMeta && conversations[0] !== conversation) void refreshRecentOrder();
          if (!continuing && !flight.regenerate && !retry && (conversation.modelManualVersion ?? 0) === manualVersion) {
            conversation.modelManual = false;
          }
          if ("content" in request) {
            clearConfirmedSend(id, request);
            const anchor = activeTurnByConversation.get(id);
            if (anchor && anchor.requestId === flight.requestId && !anchor.userMessageId) {
              anchor.userMessageId = data.user_message_id;
            }
            if (!retry && !conversation.messages.some((message) => message.id === data.user_message_id)) {
              conversation.messages.push({
                id: data.user_message_id,
                role: "user",
                state: "completed",
                content: request.content,
                created_at: typeof data.user_created_at === "number" ? data.user_created_at : void 0,
                attachments: request.attachments
              });
            }
          } else if (!continuing && pendingReplyActions.get(id) === request) {
            pendingReplyActions.delete(id);
          }
          if (continuing && data.snapshot === true) {
            flight.finished = true;
            return true;
          }
          if (activeId === id) renderReplyProgress();
        }
        if (event === "error") {
          throw generationError(data);
        }
        if (event === "delta") {
          if (typeof data.text !== "string") throw new Error("\u56DE\u590D\u683C\u5F0F\u5F02\u5E38\u3002");
          flight.text += data.text;
          paintStream(id);
        }
        if (event === "reasoning_delta") {
          if (typeof data.text !== "string") throw new Error("\u601D\u8003\u5185\u5BB9\u683C\u5F0F\u5F02\u5E38\u3002");
          flight.reasoning += data.text;
          paintStream(id);
        }
        if (event === "done") {
          if (typeof data.finish_reason !== "string" || !["stop", "length", "refusal", "other"].includes(data.finish_reason)) throw new Error("\u56DE\u590D\u7ED3\u675F\u72B6\u6001\u5F02\u5E38\u3002");
          if (!flight.assistantId || data.assistant_message_id !== flight.assistantId) throw new Error("\u56DE\u590D\u6D88\u606F ID \u5F02\u5E38\u3002");
          if (!flight.text.trim() && data.finish_reason !== "refusal") throw new Error("\u6CA1\u6709\u6536\u5230\u6709\u6548\u56DE\u590D\uFF0C\u8BF7\u91CD\u8BD5\u3002");
          flight.finished = true;
          if (flight.regenerate && !retry && (conversation.modelManualVersion ?? 0) === manualVersion) {
            conversation.modelManual = false;
          }
          if (!retry || continuing) {
            const reply = {
              ...prefix,
              id: flight.assistantId,
              state: "completed",
              role: "assistant",
              content: flight.text,
              reasoning: flight.reasoning,
              finish_reason: data.finish_reason,
              truncated: data.truncated === true,
              error: "",
              interrupted: false,
              continue_from: void 0
            };
            const last = conversation.messages.at(-1);
            if (continuing) {
              if (last?.id === flight.continueId) conversation.messages[conversation.messages.length - 1] = reply;
            } else if (flight.regenerate && last?.role === "assistant") conversation.messages[conversation.messages.length - 1] = reply;
            else conversation.messages.push(reply);
          }
          if (activeId === id) updateComposer();
          return true;
        }
        return false;
      });
    } catch (error) {
      if (epoch !== authEpoch || !currentUser || !conversations.includes(conversation)) return;
      if (!flight.stopped) {
        const code = errorCode(error);
        if (isQuotaRejection(code) || code === "token_usage_unavailable") quotaError = errorMessage(error);
        if (flight.assistantId) savedFlightError = error instanceof TypeError ? "\u8FDE\u63A5\u5DF2\u65AD\u5F00\uFF0C\u8BF7\u5237\u65B0\u5BF9\u8BDD\u786E\u8BA4\u56DE\u590D\u72B6\u6001\u3002" : errorMessage(error);
        else request.error = unsavedFailureMessage(error);
      }
    } finally {
      if (epoch !== authEpoch || !currentUser || !conversations.includes(conversation)) return;
      if (flight.assistantId && flight.reasoning.trim()) {
        const shown = streamViews.get(flight)?.reasoning;
        const open = shown?.details.open ?? isReasoningExpanded(conversation, flight.assistantId, true);
        setReasoningExpanded(conversation, flight.assistantId, open);
      }
      let refreshed = false;
      try {
        refreshed = await refreshConversation(conversation) === true;
      } catch (error) {
        if (epoch !== authEpoch || !currentUser || !conversations.includes(conversation)) return;
        recordConversationError(id, error);
        const last = conversation.messages.at(-1);
        if (continuing && !quotaError && !flight.finished && flight.assistantId && last?.id === flight.continueId) {
          conversation.messages[conversation.messages.length - 1] = {
            ...last,
            role: "assistant",
            content: flight.text,
            reasoning: flight.reasoning,
            state: "interrupted",
            interrupted: true,
            error: savedFlightError,
            continue_from: void 0
          };
        } else if (!continuing && !retry && !flight.regenerate && !flight.finished && flight.assistantId && (flight.text.trim() || flight.reasoning.trim())) {
          conversation.messages.push({ role: "assistant", content: flight.text, reasoning: flight.reasoning, interrupted: true });
        }
      }
      if (epoch !== authEpoch || !currentUser || !conversations.includes(conversation)) return;
      if (pending.get(id) === flight) pending.delete(id);
      const activeAnchor = activeTurnByConversation.get(id);
      if (activeAnchor?.requestId === request.requestId && !flight.assistantId && !activeAnchor.userMessageId) {
        activeTurnByConversation.delete(id);
      }
      if (continuing && pendingReplyActions.get(id) === request) {
        if (flight.finished || refreshed && !isGenerating(conversation) && !matchingPendingReplyAction(conversation)) {
          pendingReplyActions.delete(id);
        } else if (savedFlightError) {
          request.error = savedFlightError;
        }
      }
      if (quotaError) {
        if ("content" in request && !flight.assistantId) request.rejected = true;
        if (continuing) {
          const last = conversation.messages.at(-1);
          if (last?.id === request.answerId && last.continue_from === request.revision) pendingReplyActions.set(id, request);
          else pendingReplyActions.delete(id);
        } else if (!("content" in request) && pendingReplyActions.get(id) === request) pendingReplyActions.delete(id);
        failures.set(id, quotaError);
      } else if (responseError && !flight.stopped && !requiresChatCredential(responseError)) {
        reconcileUnconfirmedReply(conversation, request, responseError, refreshed, retry);
      }
      if (!isGenerating(conversation)) void refreshTokenUsage();
      scheduleConversationPoll(conversation);
      const reply = flight.assistantId ? conversation.messages.find((message) => message.id === flight.assistantId) : void 0;
      if (flight.stopped && reply?.state !== "completed") {
        if (flight.verifying) notices.set(id, "content" in request ? "\u5DF2\u53D6\u6D88\u53D1\u9001\u3002" : "\u5DF2\u53D6\u6D88\u751F\u6210\u3002");
        else notices.set(id, flight.assistantId ? "\u5DF2\u505C\u6B62\u63A5\u6536\u56DE\u590D\u3002" : "\u5DF2\u505C\u6B62\u63A5\u6536\uFF0C\u4FDD\u5B58\u72B6\u6001\u5F85\u786E\u8BA4\uFF0C\u53EF\u4F7F\u7528\u539F\u8BF7\u6C42\u91CD\u8BD5\u3002");
      }
      if (savedFlightError && reply?.state !== "completed" && !isGenerating(conversation) && !conversation.messages.at(-1)?.error) {
        failures.set(id, savedFlightError);
      }
      if (activeId === id) {
        const follow = isNearEnd();
        renderReplyProgress();
        if (follow && !prompt.disabled && document.activeElement === document.body && window.getSelection()?.isCollapsed && $("#account-page").hidden) {
          prompt.focus({ preventScroll: true });
        }
      }
    }
  }
  addFilesButton.addEventListener("click", () => filePicker.click());
  filePicker.addEventListener("change", () => {
    if (!addFilesButton.disabled && filePicker.files?.length) attachmentDrafts.add(activeId, filePicker.files);
    filePicker.value = "";
  });
  $("#chat-form").addEventListener("paste", (event) => {
    const clipboard = event.clipboardData;
    if (addFilesButton.disabled || !clipboard) return;
    const files = clipboard.files.length ? Array.from(clipboard.files) : Array.from(clipboard.items, (item) => item.getAsFile()).filter((file) => file !== null);
    const images = files.filter((file) => file.type.startsWith("image/") || !file.type && /\.(png|jpe?g)$/i.test(file.name)).map((file) => file.name ? file : new File([file], "\u526A\u8D34\u677F\u56FE\u7247", { type: file.type }));
    if (!images.length) return;
    if (!clipboard.getData("text/plain")) event.preventDefault();
    attachmentDrafts.add(activeId, images);
  });
  $("#chat-form").addEventListener("submit", async (event) => {
    event.preventDefault();
    const raw = prompt.value;
    const text = raw.trim();
    let conversation = currentConversation();
    const existing = matchingPendingSend(conversation?.id ?? null, text);
    const model = selectedModel(conversation);
    const attachments = attachmentDrafts.items(activeId);
    if (!text && !attachments.length || !attachmentDrafts.ready(activeId, model?.supports_image_input === true) || raw.length > maxPromptLength || prompt.disabled || !model || existing && !existing.rejected || conversation && conversationBusy(conversation) || !conversation && (activeId !== null || creatingConversation)) return;
    if (!validateChatContext([...conversation?.messages || [], { role: "user", content: text }])) return;
    const reasoningEffort = selectedReasoningEffort(model, conversation);
    const epoch = authEpoch;
    if (!conversation) {
      const creation = { draftVersion: newDraftVersion };
      creatingConversation = creation;
      formError = "";
      createError = "";
      updateComposer();
      try {
        const title = Array.from((text || attachments[0]?.name || "\u9644\u4EF6").replace(/\s+/g, " ")).slice(0, 28).join("");
        const data = await api("/api/conversations", { title });
        if (epoch !== authEpoch || !currentUser) return;
        conversation = {
          ...data.conversation,
          messages: [],
          loaded: true,
          provider: model.provider,
          model: model.model,
          reasoningEffort,
          modelManual: true
        };
      } catch (error) {
        if (epoch === authEpoch && creation.draftVersion === newDraftVersion && errorCode(error) !== "session_changed") {
          createError = error instanceof TypeError ? "\u8FDE\u63A5\u5931\u8D25\uFF0C\u8BF7\u786E\u8BA4\u540E\u7AEF\u670D\u52A1\u53EF\u7528\u3002" : errorMessage(error);
        }
        return;
      } finally {
        if (creatingConversation === creation) {
          creatingConversation = null;
          updateComposer();
        }
      }
      conversations.unshift(conversation);
      attachmentDrafts.moveToConversation(conversation.id, attachments);
      if (creation.draftVersion === newDraftVersion) {
        defaultModel = models[0] ?? null;
        defaultReasoningEffort = void 0;
        writeDraft(null, "");
        if (activeId === null) {
          activeId = conversation.id;
          updateConversationUrl(activeId);
        }
      }
    }
    const send = {
      content: text,
      raw,
      model,
      reasoningEffort,
      requestId: makeId(),
      error: "",
      attachments: attachments.length ? attachments : void 0,
      parentId: conversation.messages.at(-1)?.id ?? conversation.current_message_id
    };
    writeDraft(conversation.id, raw);
    requestReply(conversation, send);
  });
  prompt.addEventListener("input", () => {
    formError = "";
    if (activeId === null) createError = "";
    writeDraft(activeId, prompt.value);
    resizePrompt();
    updateComposer();
  });
  prompt.addEventListener("keydown", (event) => {
    if (event.key === "Enter" && !event.shiftKey && !event.isComposing && !touchInput.matches) {
      event.preventDefault();
      if (!sendButton.disabled) $("#chat-form").requestSubmit();
    }
  });
  retryButton.addEventListener("click", () => {
    const conversation = currentConversation();
    if (activeId !== null && !conversation?.loaded && conversationErrors.has(activeId)) {
      void switchConversation(activeId, true);
      return;
    }
    if (activeId === null || !conversation) {
      if (activeId === null && createError && (prompt.value.trim() || attachmentDrafts.hasFiles(null))) $("#chat-form").requestSubmit();
      return;
    }
    if (!conversationBusy(conversation)) {
      const unsent = matchingPendingSend(conversation.id);
      if (unsent) {
        if (unsent.rejected) {
          $("#chat-form").requestSubmit();
          return;
        }
        unsent.raw = prompt.value;
        writeDraft(conversation.id, prompt.value);
        void requestReply(conversation, unsent, true);
        return;
      }
      const action = matchingPendingReplyAction(conversation);
      if (action) {
        void requestReply(conversation, action, true);
        return;
      }
    }
    if (conversationErrors.has(conversation.id)) {
      void switchConversation(conversation.id, true);
      return;
    }
    void regenerateReply(conversation);
  });
  $("#new-chat").addEventListener("click", newConversation);
  window.addEventListener("popstate", () => {
    if (!isLibraryShareLocation() && currentUser && !shell.hidden) switchConversation(conversationIdFromUrl(), true);
  });
  $("#brand").addEventListener("click", (event) => {
    event.preventDefault();
    newConversation();
  });
  $("#open-library").addEventListener("click", () => {
    if (!currentSessionId || shell.hidden) return;
    if (library.isOpen()) {
      closeSidebar();
      $("#library-title").focus({ preventScroll: true });
      return;
    }
    closeAccount(false);
    closeSidebar();
    closeModelMenu();
    workspace.hidden = true;
    library.open();
    document.title = "Chat \xB7 Library";
  });
  $("#close-library").addEventListener("click", () => closeLibrary());
  function openSidebar() {
    if (window.innerWidth <= 720) {
      $("#sidebar").inert = false;
      shell.classList.add("sidebar-open");
      $("#sidebar-overlay").hidden = false;
      setSidebarExpanded(true);
      $("#close-sidebar").focus();
    } else {
      shell.classList.remove("sidebar-collapsed");
      setSidebarExpanded(true);
    }
  }
  $("#open-sidebar").addEventListener("click", openSidebar);
  $("#library-sidebar").addEventListener("click", openSidebar);
  $("#close-sidebar").addEventListener("click", () => {
    closeSidebar();
    if (window.innerWidth > 720) shell.classList.add("sidebar-collapsed");
    setSidebarExpanded(false);
    $(library.isOpen() ? "#library-sidebar" : "#open-sidebar").focus();
  });
  $("#sidebar-overlay").addEventListener("click", closeSidebar);
  document.addEventListener("keydown", (event) => {
    if (event.key !== "Escape" || event.isComposing) return;
    if (library.isOpen() && !document.querySelector("dialog[open], :popover-open") && !shell.classList.contains("sidebar-open")) {
      closeLibrary();
      return;
    }
    if (renamingTarget) {
      event.preventDefault();
      cancelRename(true);
    } else if ($("#account-menu").matches(":popover-open")) {
      event.preventDefault();
      closeAccountMenu();
      $("#open-account").focus();
    } else closeSidebar();
  });
  window.addEventListener("resize", () => {
    closeModelMenu();
    closeSidebar();
    resizePrompt();
  });
  var DEMO_SCENES = {
    reasoning: {
      model: "deepseek / deepseek-flash \xB7 High",
      question: "\u63A8\u5BFC\u7B49\u6BD4\u6570\u5217\u524D n \u9879\u548C\u5E76\u7ED9\u51FA TypeScript \u5B9E\u73B0",
      versions: [
        {
          reasoningOpen: false,
          reasoning: "\u8BBE\u516C\u6BD4\u4E3A $q$\uFF0C\u8BB0 $S_n = \\sum_{k=0}^{n-1} a_1 q^k$\u3002\u5C06 $S_n$ \u4E0E $q S_n$ \u9519\u4F4D\u76F8\u51CF\u5F97 $(1 - q) S_n = a_1 (1 - q^n)$\uFF0C\u53E6\u5355\u72EC\u5904\u7406 $q = 1$ \u7684\u60C5\u51B5\u3002",
          body: "\u5F53 $q \\neq 1$ \u65F6\uFF1A\n\n$$S_n = a_1 \\frac{1 - q^n}{1 - q}$$\n\n```ts\nfunction geo(a: number, q: number, n: number) {\n  if (q === 1) return a * n;\n  return (a * (1 - q ** n)) / (1 - q);\n}\n```"
        }
      ]
    },
    versions: {
      model: "openai / gpt-5 \xB7 \u7EED\u5199 & \u591A\u7248\u672C",
      question: "\u5982\u4F55\u4FDD\u8BC1\u957F\u56DE\u590D\u5728\u7F51\u7EDC\u6296\u52A8\u65F6\u4E0D\u4E22\u5931\uFF1F",
      versions: [
        {
          reasoning: "\u4ECE\u524D\u7AEF\u5E42\u7B49\u4E0E\u670D\u52A1\u7AEF\u6301\u4E45\u5316\u4E24\u4E2A\u5C42\u6B21\u5F52\u7EB3\u6838\u5FC3\u673A\u5236\uFF0C\u7A81\u51FA\u6062\u590D\u5165\u53E3\u3002",
          body: "**\u7CBE\u7B80\u6982\u89C8**\n\n1. \u5BA2\u6237\u7AEF\u643A\u5E26\u56FA\u5B9A `request_id` \u91CD\u8BD5\uFF0C\u907F\u514D\u91CD\u590D\u751F\u6210\u3002\n2. \u670D\u52A1\u7AEF\u5B9A\u671F\u843D\u5E93\u8FDB\u5EA6\u5FEB\u7167\u5E76\u7EED\u671F\u751F\u6210\u79DF\u7EA6\u3002\n3. \u65AD\u6D41\u540E\u53EF\u901A\u8FC7\u5386\u53F2\u6062\u590D\u5DF2\u8F93\u51FA\u5185\u5BB9\uFF0C\u6216\u4ECE\u539F\u56DE\u590D\u7EE7\u7EED\u751F\u6210\u3002"
        },
        {
          reasoningOpen: false,
          reasoning: "\u5BF9\u6BD4\u5E38\u89C4\u65E0\u72B6\u6001 SSE \u4EE3\u7406\uFF1A\u4EC5\u9760\u6D4F\u89C8\u5668\u7F13\u5B58\u4F1A\u5728\u5237\u65B0\u6216\u5207\u6362\u8BBE\u5907\u65F6\u5931\u6548\uFF0C\u9700\u8981\u7ED3\u5408\u6570\u636E\u5E93\u72B6\u6001\u673A\u4E0E `continue_from` \u4FEE\u8BA2\u53F7\u9632\u51B2\u7A81\u3002",
          continued: true,
          body: "**\u4E09\u5C42\u53EF\u9760\u6027\u4FDD\u969C**\n\n- **\u8BF7\u6C42\u5E42\u7B49**\uFF1A\u4EE5 `request_id` \u53BB\u91CD\uFF0C\u8FDE\u63A5\u65AD\u5F00\u540E\u53EF\u7528\u539F\u8BF7\u6C42\u5B89\u5168\u91CD\u8FDE\u56DE\u653E\u3002\n- **\u5B9A\u65F6\u8FDB\u5EA6\u843D\u5E93**\uFF1A\u751F\u6210\u671F\u95F4\u6301\u7EED\u4FDD\u5B58\u8FDB\u5EA6\u5FEB\u7167\uFF0C\u5237\u65B0\u6216\u6362\u8BBE\u5907\u4ECD\u53EF\u540C\u6B65\u3002\n- **\u539F\u56DE\u590D\u7EED\u5199\u4E0E\u5206\u652F**\uFF1A\u4FDD\u7559\u601D\u8003\u8FC7\u7A0B\u4E0E\u5DF2\u6536\u5230\u7684\u6B63\u6587\uFF0C\u652F\u6301\u65AD\u6D41\u7EED\u5199\u6216\u591A\u7248\u672C\u5207\u6362\u5BF9\u6BD4\u3002"
        }
      ]
    }
  };
  function initLandingDemo() {
    const thread = $("#landing-demo-thread");
    const modelPill = $("#landing-demo-model");
    const tabs = [...document.querySelectorAll(".demo-tab")];
    const sidebarItems = [...document.querySelectorAll(".demo-sidebar-item[data-demo-scene]")];
    let sceneId = "reasoning";
    let versionIndex = 0;
    function renderDemo() {
      const scene = DEMO_SCENES[sceneId];
      const version = scene.versions[versionIndex] ?? scene.versions[0];
      for (const tab of tabs) {
        tab.setAttribute("aria-selected", String(tab.dataset.demoScene === sceneId));
      }
      for (const item of sidebarItems) {
        item.setAttribute("aria-current", String(item.dataset.demoScene === sceneId));
      }
      modelPill.textContent = scene.model;
      const user = document.createElement("div");
      user.className = "demo-user";
      user.textContent = scene.question;
      const assistant = document.createElement("div");
      assistant.className = "demo-assistant";
      if (version.reasoning) {
        const details = document.createElement("details");
        details.className = "thinking";
        details.dataset.state = "done";
        if (version.reasoningOpen) details.open = true;
        const summary = document.createElement("summary");
        const title = document.createElement("span");
        title.className = "thinking-title";
        title.textContent = "\u601D\u8003\u8FC7\u7A0B";
        summary.append(title, icon("chevron-down"));
        const reasoningBody = document.createElement("div");
        reasoningBody.className = "message-content thinking-content";
        renderContent(reasoningBody, version.reasoning);
        details.append(summary, reasoningBody);
        assistant.append(details);
      }
      const body = document.createElement("div");
      body.className = "message-content";
      renderContent(body, version.body);
      assistant.append(body);
      if (scene.versions.length > 1 || version.continued) {
        const actions = document.createElement("div");
        actions.className = "demo-actions";
        if (version.continued) {
          const badge = document.createElement("span");
          badge.className = "demo-continue-badge";
          badge.textContent = "\u5DF2\u4ECE\u4E2D\u65AD\u5904\u7EED\u5199\u5B8C\u6210";
          actions.append(badge);
        }
        if (scene.versions.length > 1) {
          const picker = document.createElement("div");
          picker.className = "reply-versions";
          picker.setAttribute("role", "group");
          picker.setAttribute("aria-label", "\u6F14\u793A\u56DE\u590D\u7248\u672C");
          const prev = document.createElement("button");
          prev.type = "button";
          prev.className = "icon-button demo-version-previous";
          prev.title = "\u4E0A\u4E00\u7248\u793A\u4F8B";
          prev.setAttribute("aria-label", "\u4E0A\u4E00\u7248\u793A\u4F8B");
          prev.disabled = versionIndex <= 0;
          prev.append(icon("chevron-down"));
          prev.addEventListener("click", () => {
            if (versionIndex > 0) {
              --versionIndex;
              renderDemo();
            }
          });
          const count = document.createElement("span");
          count.className = "demo-version-count reply-version-count";
          count.textContent = `${versionIndex + 1}/${scene.versions.length}`;
          const next = document.createElement("button");
          next.type = "button";
          next.className = "icon-button demo-version-next";
          next.title = "\u4E0B\u4E00\u7248\u793A\u4F8B";
          next.setAttribute("aria-label", "\u4E0B\u4E00\u7248\u793A\u4F8B");
          next.disabled = versionIndex >= scene.versions.length - 1;
          next.append(icon("chevron-down"));
          next.addEventListener("click", () => {
            if (versionIndex < scene.versions.length - 1) {
              ++versionIndex;
              renderDemo();
            }
          });
          picker.append(prev, count, next);
          actions.append(picker);
        }
        assistant.append(actions);
      }
      thread.replaceChildren(user, assistant);
    }
    for (const control of [...tabs, ...sidebarItems]) {
      control.addEventListener("click", () => {
        const nextScene = control.dataset.demoScene;
        if (nextScene !== "reasoning" && nextScene !== "versions") return;
        sceneId = nextScene;
        versionIndex = DEMO_SCENES[sceneId].versions.length - 1;
        renderDemo();
      });
    }
    renderDemo();
  }
  bindThemeToggle($("#theme-toggle"), $("#auth-theme-toggle"), $("#library-theme-toggle"), $("#library-receiver-theme-toggle"));
  var receiver = isLibraryShareLocation();
  var initialHash = location.hash;
  window.addEventListener("hashchange", () => {
    if ((receiver || isLibraryShareLocation()) && location.hash !== initialHash) location.reload();
  });
  if (receiver) {
    document.body.append(authDialog);
    openLibraryReceiver(apiBase, () => openAuthModal("login"));
  } else {
    initLandingDemo();
    closeSidebar();
    render();
    resizePrompt();
    void loadAuthConfig().catch(() => {
    });
    api("/api/auth/me").then(startSession).catch((error) => {
      if (currentUser) return;
      if (errorCode(error) === "unauthenticated") clearStoredDrafts();
      $("#auth-screen").hidden = false;
      updateRegistrationAvailability();
      if (errorCode(error) !== "unauthenticated") {
        openAuthModal("login", errorMessage(error) || "\u65E0\u6CD5\u8FDE\u63A5\u670D\u52A1\u3002");
      }
    });
  }
})();
