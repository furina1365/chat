import type * as MarkdownRenderer from './markdown';

declare global {
  interface Window { ChatMarkdown?: typeof MarkdownRenderer }
}

type Layout = (render: () => void) => void;
let pending: { targets: Map<HTMLElement, boolean>; layout: Layout; ready: Promise<void> } | undefined;

export function waitForMarkdownOrTimeout() {
  return pending?.ready;
}

export function onPendingMarkdownLayout(layout: Layout) {
  if (pending) pending.layout = layout;
}

function loadMarkdown() {
  const template = document.querySelector<HTMLTemplateElement>('#markdown-assets');
  if (!template) return;
  const assets = document.importNode(template.content, true);
  const script = assets.querySelector('script')!;
  const ready = new Promise<void>(resolve => {
    // 慢网络下仍可往上翻阅纯文本，不让脚本请求一直阻塞历史消息。
    const timeout = window.setTimeout(resolve, 1000);
    const finish = () => { clearTimeout(timeout); resolve(); };
    script.addEventListener('load', finish);
    script.addEventListener('error', finish);
  });
  pending = { targets: new Map(), layout: render => render(), ready };
  script.onload = () => {
    const batch = pending;
    const renderer = window.ChatMarkdown;
    pending = undefined;
    if (!batch || !renderer) return;
    batch.layout(() => {
      for (const [target, streaming] of batch.targets) renderer.renderInto(target, target.textContent ?? '', streaming);
    });
  };
  script.onerror = () => { pending = undefined; };
  template.replaceWith(assets);
}

export function renderContent(parent: HTMLElement, text: string, streaming = false) {
  if (window.ChatMarkdown) {
    window.ChatMarkdown.renderInto(parent, text, streaming);
    return;
  }
  // 流式回复在脚本加载期间仍可阅读，每个节点只需补渲染一次最新内容。
  parent.textContent = text;
  if (!pending) loadMarkdown();
  pending?.targets.set(parent, streaming);
}
