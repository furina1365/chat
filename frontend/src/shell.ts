import type { bindAccount } from './auth/account';
import type { bindChat } from './chat/workspace';
import type { Client } from './client';
import { hasOpenMenu } from './menu';
import { $ } from './dom';
import type { bindLibrary } from './library';
import { isLibraryShareLocation } from './library/receiver';

export function bindShell(
  client: Client, account: ReturnType<typeof bindAccount>, chat: ReturnType<typeof bindChat>, library: ReturnType<typeof bindLibrary>,
) {
  const shell = $('.app-shell');
  const workspace = $('#workspace');

  function closeSidebar() {
    account.menu.close();
    shell.classList.remove('sidebar-open');
    $('#sidebar-overlay').hidden = true;
    $('#sidebar').inert = window.innerWidth <= 720;
    setSidebarExpanded(!shell.classList.contains('sidebar-collapsed') && window.innerWidth > 720);
  }

  function setSidebarExpanded(expanded: boolean) {
    for (const selector of ['#open-sidebar', '#library-sidebar']) $(selector).setAttribute('aria-expanded', String(expanded));
  }

  function closeLibrary(focus = true) {
    if (!library.isOpen()) return;
    library.close();
    workspace.hidden = false;
    chat.resize();
    chat.render();
    if (focus) {
      const focusTarget = window.innerWidth <= 720 || shell.classList.contains('sidebar-collapsed') ? $('#open-sidebar') : $('#open-library');
      focusTarget.focus({ preventScroll: true });
    }
  }

  window.addEventListener('popstate', () => {
    if (!isLibraryShareLocation() && client.session && !shell.hidden) void chat.followLocation();
  });

  $('#open-library').addEventListener('click', () => {
    if (!client.session || shell.hidden) return;
    if (library.isOpen()) {
      closeSidebar();
      $('#library-title').focus({ preventScroll: true });
      return;
    }
    account.close(false);
    closeSidebar();
    chat.closeModelMenu();
    workspace.hidden = true;
    library.open();
    document.title = 'Chat · Library';
  });
  $('#close-library').addEventListener('click', () => closeLibrary());
  function openSidebar() {
    if (window.innerWidth <= 720) {
      $('#sidebar').inert = false;
      shell.classList.add('sidebar-open');
      $('#sidebar-overlay').hidden = false;
      setSidebarExpanded(true);
      $('#close-sidebar').focus();
    } else {
      shell.classList.remove('sidebar-collapsed');
      setSidebarExpanded(true);
    }
  }
  $('#open-sidebar').addEventListener('click', openSidebar);
  $('#library-sidebar').addEventListener('click', openSidebar);
  $('#close-sidebar').addEventListener('click', () => {
    closeSidebar();
    if (window.innerWidth > 720) shell.classList.add('sidebar-collapsed');
    setSidebarExpanded(false);
    $(library.isOpen() ? '#library-sidebar' : '#open-sidebar').focus();
  });
  $('#sidebar-overlay').addEventListener('click', closeSidebar);
  document.addEventListener('keydown', (event) => {
    if (event.key !== 'Escape' || event.isComposing) return;
    if (library.isOpen() && !document.querySelector('dialog[open]') && !hasOpenMenu() && !shell.classList.contains('sidebar-open')) {
      closeLibrary();
      return;
    }
    if (chat.cancelRename()) {
      event.preventDefault();
    } else if (account.menu.isOpen()) {
      event.preventDefault();
      account.menu.close();
      $('#open-account').focus();
    } else closeSidebar();
  });

  function showWorkspace() {
    closeLibrary(false);
    if (!$('#account-page').hidden) account.close(false);
    closeSidebar();
  }

  function showAccount() {
    closeLibrary(false);
    chat.dismissRename();
    closeSidebar();
  }

  window.addEventListener('resize', closeSidebar);
  closeSidebar();
  return { showWorkspace, showAccount };
}
