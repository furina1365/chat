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
  function feedback(target, message, success = false) {
    target.textContent = message;
    target.classList.toggle("success", success);
  }

  // src/errors.ts
  function errorMessage(error) {
    return error instanceof Error ? error.message : "\u8BF7\u6C42\u5931\u8D25\uFF0C\u8BF7\u7A0D\u540E\u91CD\u8BD5\u3002";
  }
  var quotaTimeFormat = new Intl.DateTimeFormat("zh-CN", {
    month: "numeric",
    day: "numeric",
    hour: "2-digit",
    minute: "2-digit",
    hourCycle: "h23",
    timeZone: "Asia/Singapore"
  });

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
        const api = window.turnstile;
        if (!api || typeof api.render !== "function") {
          failed();
          return;
        }
        clearTimeout(timeout);
        resolve(api);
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

  // src/admin/login.ts
  function bindAdminLogin(request2, showPanel2) {
    const loginForm = $("#admin-login-form");
    const loginSubmit = $("#admin-login-submit");
    const challengeSection = $("#admin-turnstile");
    const challengeRetry = $("#admin-turnstile-retry");
    let loginBusy = false;
    let loginChallenge;
    function updateLoginSubmit() {
      loginSubmit.disabled = loginBusy || !loginChallenge?.ready;
    }
    function challengeStatus(text = "", retry = false) {
      $("#admin-turnstile-status").textContent = text;
      challengeRetry.hidden = !retry;
    }
    function clearLoginChallenge() {
      const challenge = loginChallenge;
      loginChallenge = void 0;
      if (challenge?.widgetId !== void 0) challenge.api?.remove(challenge.widgetId);
      challengeSection.hidden = true;
      challengeStatus();
      updateLoginSubmit();
    }
    async function mountLoginChallenge() {
      clearLoginChallenge();
      const challenge = { ready: false };
      loginChallenge = challenge;
      const fail = (text) => {
        if (loginChallenge !== challenge) return;
        challenge.token = void 0;
        challenge.ready = false;
        challengeSection.hidden = false;
        challengeStatus(text, true);
        updateLoginSubmit();
      };
      try {
        const { turnstile } = await request2("/api/auth/config");
        if (loginChallenge !== challenge) return;
        if (!turnstile.enabled) {
          challenge.ready = true;
          updateLoginSubmit();
          return;
        }
        challengeSection.hidden = false;
        challengeStatus("\u6B63\u5728\u52A0\u8F7D\u4EBA\u673A\u9A8C\u8BC1\u2026");
        challenge.api = await loadTurnstile();
        if (loginChallenge !== challenge) return;
        challengeStatus("\u8BF7\u5B8C\u6210\u4EBA\u673A\u9A8C\u8BC1\u3002");
        challenge.widgetId = challenge.api.render($("#admin-turnstile-widget"), {
          sitekey: turnstile.site_key,
          action: "admin_login",
          size: "flexible",
          retry: "never",
          "refresh-expired": "manual",
          "refresh-timeout": "manual",
          "response-field": false,
          callback: (token) => {
            if (loginChallenge !== challenge) return;
            challenge.token = token;
            challenge.ready = true;
            challengeStatus();
            updateLoginSubmit();
          },
          "expired-callback": () => fail("\u4EBA\u673A\u9A8C\u8BC1\u5DF2\u8FC7\u671F\uFF0C\u8BF7\u91CD\u8BD5\u3002"),
          "timeout-callback": () => fail("\u4EBA\u673A\u9A8C\u8BC1\u8D85\u65F6\uFF0C\u8BF7\u91CD\u8BD5\u3002"),
          "error-callback": () => {
            fail("\u4EBA\u673A\u9A8C\u8BC1\u5931\u8D25\uFF0C\u8BF7\u91CD\u8BD5\u3002");
            return true;
          }
        });
      } catch (error) {
        fail(challengeSection.hidden ? "\u65E0\u6CD5\u8BFB\u53D6\u767B\u5F55\u8BBE\u7F6E\uFF0C\u8BF7\u91CD\u8BD5\u3002" : errorMessage(error));
      }
    }
    loginForm.addEventListener("submit", async (event) => {
      event.preventDefault();
      if (loginBusy || !loginChallenge?.ready) return;
      const token = loginChallenge.token;
      const password = formInput(loginForm, "password");
      loginBusy = true;
      password.disabled = true;
      challengeRetry.disabled = true;
      updateLoginSubmit();
      $("#login-status").textContent = "\u6B63\u5728\u767B\u5F55\u2026";
      try {
        await request2("/api/admin/login", { password: password.value, ...token ? { turnstile_token: token } : {} });
        $("#login-status").textContent = "";
        await showPanel2();
      } catch (error) {
        $("#login-status").textContent = errorMessage(error);
        void mountLoginChallenge();
      } finally {
        loginBusy = false;
        password.disabled = false;
        challengeRetry.disabled = false;
        updateLoginSubmit();
      }
    });
    challengeRetry.addEventListener("click", () => void mountLoginChallenge());
    function show() {
      $("#admin-login").hidden = false;
      formInput(loginForm, "password").focus();
      void mountLoginChallenge();
    }
    function hide() {
      $("#admin-login").hidden = true;
      clearLoginChallenge();
      loginForm.reset();
    }
    return { show, hide };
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
    if (meta) meta.content = getComputedStyle(document.documentElement).getPropertyValue("--bg").trim();
    if (instant) {
      void document.documentElement.offsetHeight;
      document.documentElement.classList.remove("theme-switching");
    }
  }
  function initTheme() {
    const theme = readStoredTheme();
    applyTheme(theme);
    return theme;
  }

  // src/admin.ts
  var searchForm = $("#admin-search");
  var actionForm = $("#admin-action-form");
  var dialog = $("#admin-dialog");
  var searchInput = $("#user-search");
  var users = [];
  var nextId = null;
  var search = "";
  var loading2 = false;
  var selected = null;
  var actionBusy = false;
  var epoch = 0;
  var login = bindAdminLogin(request, showPanel);
  var RequestError = class extends Error {
    constructor(message, status2) {
      super(message);
      __publicField(this, "status", status2);
    }
  };
  function status(text = "", success = false) {
    feedback($("#admin-status"), text, success);
  }
  async function request(path, body) {
    const response = await fetch(path, {
      method: body === void 0 ? "GET" : "POST",
      credentials: "same-origin",
      headers: body === void 0 ? {} : { "Content-Type": "application/json", "X-Chat-Request": "1" },
      body: body === void 0 ? void 0 : JSON.stringify(body)
    });
    const data = await response.json();
    if (!response.ok) {
      if (response.status === 401 && path.startsWith("/api/admin/") && path !== "/api/admin/login") showLogin();
      throw new RequestError(typeof data.error === "string" ? data.error : "\u8BF7\u6C42\u5931\u8D25\uFF0C\u8BF7\u7A0D\u540E\u91CD\u8BD5\u3002", response.status);
    }
    return data;
  }
  function busy(form, value) {
    form.querySelectorAll("input, button").forEach((control) => {
      control.disabled = value;
    });
  }
  function showLogin() {
    if (!$("#admin-login").hidden) return;
    ++epoch;
    users = [];
    nextId = null;
    selected = null;
    $("#admin-users").replaceChildren();
    $("#admin-panel").hidden = true;
    $("#admin-initial").hidden = true;
    dialog.close();
    login.show();
  }
  async function showPanel() {
    ++epoch;
    $("#admin-initial").hidden = true;
    login.hide();
    $("#admin-panel").hidden = false;
    search = "";
    searchInput.value = "";
    await loadUsers();
  }
  function renderUsers() {
    const fragment = document.createDocumentFragment();
    for (const user of users) {
      const row = document.createElement("tr");
      const identity = row.insertCell();
      const name = document.createElement("span");
      name.className = "admin-user-name";
      name.textContent = user.username;
      const id = document.createElement("span");
      id.className = "admin-user-id";
      id.textContent = `ID ${user.id}`;
      identity.append(name, id);
      const email = row.insertCell();
      email.className = "admin-email";
      email.textContent = user.email || "\u672A\u7ED1\u5B9A\u90AE\u7BB1";
      const state = row.insertCell();
      state.className = "admin-state";
      const badge = document.createElement("span");
      badge.className = `admin-badge${user.disabled ? " disabled" : ""}`;
      badge.textContent = user.disabled ? "\u5DF2\u505C\u7528" : "\u6B63\u5E38";
      state.append(badge);
      const date = row.insertCell();
      date.className = "admin-date";
      date.textContent = new Date(user.created_at).toLocaleDateString("zh-CN");
      date.title = new Date(user.created_at).toLocaleString("zh-CN");
      const actions = document.createElement("div");
      actions.className = "admin-row-actions";
      for (const [action, label] of [["rename", "\u6539\u540D"], ["logout", "\u5F3A\u5236\u9000\u51FA"], [user.disabled ? "enable" : "disable", user.disabled ? "\u542F\u7528" : "\u505C\u7528"]]) {
        const button = document.createElement("button");
        button.type = "button";
        button.className = `text-button${action === "disable" ? " danger" : ""}`;
        button.textContent = label;
        button.setAttribute("aria-label", `${label} ${user.username}`);
        button.addEventListener("click", () => openAction(user, action));
        actions.append(button);
      }
      row.insertCell().append(actions);
      fragment.append(row);
    }
    $("#admin-users").replaceChildren(fragment);
    $("#admin-empty").hidden = users.length > 0 || loading2;
    $("#admin-count").textContent = `\u5DF2\u663E\u793A ${users.length} \u4F4D\u7528\u6237`;
    $("#admin-more").hidden = !nextId;
  }
  async function loadUsers(more = false) {
    if (loading2) return;
    const version = epoch;
    loading2 = true;
    busy(searchForm, true);
    $("#admin-more").disabled = true;
    status("\u6B63\u5728\u52A0\u8F7D\u2026");
    if (!more) {
      users = [];
      nextId = null;
      renderUsers();
    }
    try {
      const params = new URLSearchParams({ search });
      if (more && nextId) params.set("before_id", nextId);
      const data = await request(`/api/admin/users?${params}`);
      if (version !== epoch) return;
      users = more ? [...users, ...data.items] : data.items;
      nextId = data.next_before_id;
      status();
    } catch (error) {
      if (version === epoch) status(errorMessage(error));
      else if (error instanceof RequestError && error.status === 401) $("#login-status").textContent = error.message;
    } finally {
      loading2 = false;
      busy(searchForm, false);
      $("#admin-more").disabled = false;
      if (version === epoch) renderUsers();
    }
  }
  function openAction(user, action) {
    selected = { user, action };
    const labels = { rename: "\u4FEE\u6539\u7528\u6237\u540D", disable: "\u505C\u7528\u8D26\u53F7", enable: "\u542F\u7528\u8D26\u53F7", logout: "\u5F3A\u5236\u9000\u51FA" };
    $("#dialog-title").textContent = labels[action];
    $("#dialog-description").textContent = {
      rename: `\u4FEE\u6539 ${user.username} \u7684\u7528\u6237\u540D\u3002`,
      disable: `\u505C\u7528 ${user.username} \u540E\uFF0C\u8BE5\u7528\u6237\u5C06\u9000\u51FA\u5168\u90E8\u8BBE\u5907\uFF0C\u65E0\u6CD5\u767B\u5F55\u3002\u5BF9\u8BDD\u8BB0\u5F55\u4F1A\u4FDD\u7559\u3002`,
      enable: `\u542F\u7528 ${user.username} \u540E\uFF0C\u8BE5\u7528\u6237\u53EF\u91CD\u65B0\u767B\u5F55\u3002`,
      logout: `\u5C06 ${user.username} \u9000\u51FA\u5168\u90E8\u8BBE\u5907\uFF0C\u8BE5\u7528\u6237\u53EF\u91CD\u65B0\u767B\u5F55\u3002`
    }[action];
    $("#dialog-username-label").hidden = action !== "rename";
    const input = formInput(actionForm, "username");
    input.disabled = action !== "rename";
    input.required = action === "rename";
    input.value = user.username;
    $("#dialog-status").textContent = "";
    $("#dialog-submit").textContent = action === "rename" ? "\u4FDD\u5B58" : labels[action];
    dialog.showModal();
    if (action === "rename") input.select();
    else $("#dialog-cancel").focus();
  }
  searchForm.addEventListener("submit", (event) => {
    event.preventDefault();
    search = searchInput.value.trim();
    void loadUsers();
  });
  $("#admin-refresh").addEventListener("click", () => {
    void loadUsers();
  });
  $("#admin-more").addEventListener("click", () => {
    void loadUsers(true);
  });
  $("#dialog-cancel").addEventListener("click", () => dialog.close());
  dialog.addEventListener("cancel", (event) => {
    if (actionBusy) event.preventDefault();
  });
  actionForm.addEventListener("submit", async (event) => {
    event.preventDefault();
    if (!selected || actionBusy) return;
    const { user, action } = selected;
    const username = formInput(actionForm, "username").value;
    const version = epoch;
    actionBusy = true;
    busy(actionForm, true);
    $("#dialog-status").textContent = "\u6B63\u5728\u5904\u7406\u2026";
    try {
      if (action === "logout") await request("/api/admin/users/logout", { user_id: user.id });
      else {
        const data = await request("/api/admin/users/update", {
          user_id: user.id,
          ...action === "rename" ? { username } : { disabled: action === "disable" }
        });
        if (version !== epoch) return;
        users = users.map((item) => item.id === user.id ? data.user : item);
        renderUsers();
      }
      if (version !== epoch) return;
      dialog.close();
      status({ rename: "\u7528\u6237\u540D\u5DF2\u4FEE\u6539\u3002", disable: "\u8D26\u53F7\u5DF2\u505C\u7528\u3002", enable: "\u8D26\u53F7\u5DF2\u542F\u7528\u3002", logout: "\u5DF2\u9000\u51FA\u8BE5\u7528\u6237\u7684\u5168\u90E8\u8BBE\u5907\u3002" }[action], true);
    } catch (error) {
      if (version === epoch) $("#dialog-status").textContent = errorMessage(error);
      else $("#login-status").textContent = errorMessage(error);
    } finally {
      actionBusy = false;
      busy(actionForm, false);
      formInput(actionForm, "username").disabled = action !== "rename";
    }
  });
  $("#admin-logout").addEventListener("click", async () => {
    const button = $("#admin-logout");
    button.disabled = true;
    try {
      await request("/api/admin/logout", {});
      showLogin();
    } catch (error) {
      status(errorMessage(error));
    } finally {
      button.disabled = false;
    }
  });
  initTheme();
  request("/api/admin/me").then(showPanel).catch((error) => {
    showLogin();
    if (!(error instanceof RequestError && error.status === 401)) $("#login-status").textContent = errorMessage(error);
  });
})();
