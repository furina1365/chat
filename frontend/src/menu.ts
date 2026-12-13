// Qt WebEngine 6.4 runs Chromium 102, before the Popover API.
const nativePopover = typeof HTMLElement.prototype.showPopover === 'function';
let fallback: { close(): void } | undefined;

export function hasOpenMenu() {
  return nativePopover ? Boolean(document.querySelector(':popover-open')) : Boolean(fallback);
}

export function bindMenu(
  trigger: HTMLElement, panel: HTMLElement, options: { beforeOpen?(): void; manual?: boolean } = {},
) {
  const isOpen = () => nativePopover ? panel.matches(':popover-open') : !panel.hidden;
  const sync = () => trigger.setAttribute('aria-expanded', String(isOpen()));
  let dismissal: AbortController | undefined;

  function close() {
    if (!isOpen()) return;
    if (nativePopover) panel.hidePopover();
    else {
      dismissal?.abort();
      panel.hidden = true;
      fallback = undefined;
    }
    sync();
  }

  function open() {
    if (isOpen()) return;
    if (nativePopover) panel.showPopover({ source: trigger });
    else {
      fallback?.close();
      options.beforeOpen?.();
      panel.hidden = false;
      fallback = { close };
      dismissal = new AbortController();
      const { signal } = dismissal;
      document.addEventListener('pointerdown', event => {
        if (event.target instanceof Node && !trigger.contains(event.target) && !panel.contains(event.target)) close();
      }, { capture: true, signal });
      document.addEventListener('keydown', event => {
        if (event.key !== 'Escape' || event.isComposing) return;
        event.preventDefault();
        event.stopPropagation();
        close();
        trigger.focus({ preventScroll: true });
      }, { capture: true, signal });
    }
    sync();
  }

  if (nativePopover) {
    panel.popover = 'auto';
    if (trigger instanceof HTMLButtonElement) trigger.popoverTargetElement = panel;
    panel.addEventListener('beforetoggle', event => {
      if (event.newState === 'open') options.beforeOpen?.();
    });
    panel.addEventListener('toggle', sync);
  } else {
    panel.hidden = true;
    panel.style.zIndex = '21';
    if (!options.manual) trigger.addEventListener('click', () => isOpen() ? close() : open());
  }
  sync();
  return { open, close, isOpen };
}
