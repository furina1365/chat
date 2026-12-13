import { bindAccount } from './auth/account';
import { bindChatCredential } from './auth/credential';
import { bindLogin } from './auth/login';
import { bindTokenUsage } from './auth/usage';
import { apiOrigin } from './browser';
import { clearStoredDrafts } from './chat/drafts';
import { bindChat } from './chat/workspace';
import { createClient } from './client';
import { $ } from './dom';
import { errorCode, errorMessage } from './errors';
import { initLanding } from './landing';
import { bindLibrary } from './library';
import { isLibraryShareLocation, openLibraryReceiver } from './library/receiver';
import { bindShell } from './shell';
import { bindThemeToggle } from './theme';
import type { AuthenticatedSession } from './types';

// The server fills CHAT_BUILD_TAG. Only a standalone asset preview leaves it empty.
const apiBase = apiOrigin(location, $('.brand-version').textContent?.trim() || '');
const sessionUpdates = typeof BroadcastChannel === 'function' ? new BroadcastChannel('chat:library-session') : undefined;

function startApp() {
  const shell = $('.app-shell');
  const client = createClient(apiBase, signedOut);
  const library = bindLibrary(apiBase, client.handleSessionFailure);
  const usage = bindTokenUsage(client);
  const credential = bindChatCredential(client, enterChat);
  const chat = bindChat(client, credential, {
    libraryOpen: library.isOpen, refreshTokenUsage: usage.refresh, showWorkspace: () => navigation.showWorkspace(),
  });
  const account = bindAccount(client, signedOut, () => navigation.showAccount(), usage.refresh);
  const navigation = bindShell(client, account, chat, library);
  const login = bindLogin(client, session => startSession(session, true), account.verifyEmail);
  const landing = initLanding(login.open);

  function signedOut(message: string, announce = false) {
    if (announce && client.session) sessionUpdates?.postMessage({ signedOut: client.session.session_id });
    client.setSession();
    library.setSession();
    credential.clear();
    usage.clear();
    account.close(false);
    shell.hidden = true;
    chat.setSession();
    login.showLanding(message);
  }

  async function startSession(session: AuthenticatedSession, announce = false) {
    login.close();
    credential.clear();
    client.setSession(session);
    library.setSession(session.session_id);
    chat.setSession(session.session_id, landing.takeDraft());
    if (announce) sessionUpdates?.postMessage({ signedIn: session.session_id });
    $('#auth-screen').hidden = true;
    shell.hidden = true;
    account.updateUser(session.user);
    await enterChat();
  }

  async function enterChat() {
    const epoch = client.epoch;
    try { await credential.enter(); }
    catch { return; }
    if (epoch !== client.epoch) return;
    shell.hidden = false;
    await Promise.all([usage.refresh(), chat.enter()]);
  }

  sessionUpdates?.addEventListener('message', ({ data }) => {
    const id = client.session?.session_id;
    if (!id || shell.hidden || !library.hasActivity()) return;
    if ((data?.signedIn && data.signedIn !== id) || data?.signedOut === id) {
      signedOut('登录会话已变化，请刷新页面以使用当前账号。');
    }
  });

  chat.render();
  chat.resize();
  login.configure();
  void client.api('/api/auth/me').then(startSession).catch(error => {
    if (client.session) return;
    const anonymous = errorCode(error) === 'unauthenticated';
    if (anonymous) clearStoredDrafts();
    login.showLanding(anonymous ? undefined : errorMessage(error) || '无法连接服务。');
  });
}

function startReceiver() {
  document.body.append($('#auth-dialog'));
  const client = createClient(apiBase);
  const login = bindLogin(client, async session => {
    sessionUpdates?.postMessage({ signedIn: session.session_id });
    location.reload();
  });
  openLibraryReceiver(apiBase, login.open);
}

bindThemeToggle($('#theme-toggle'), $('#auth-theme-toggle'), $('#library-theme-toggle'), $('#library-receiver-theme-toggle'));
const receiver = isLibraryShareLocation();
const initialHash = location.hash;
window.addEventListener('hashchange', () => {
  if ((receiver || isLibraryShareLocation()) && location.hash !== initialHash) location.reload();
});
if (receiver) startReceiver();
else startApp();
