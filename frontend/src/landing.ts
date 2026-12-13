import { bindPrompt } from './chat/prompt';
import { $, icon } from './dom';
import { renderContent } from './content';

interface DemoReplyVersion {
  reasoning?: string;
  body: string;
  continued?: boolean;
}

interface DemoScene {
  id: string;
  glyph: string;
  title: string;
  caption: string;
  model: string;
  question: string;
  versions: readonly [DemoReplyVersion, ...DemoReplyVersion[]];
}

const scenes: DemoScene[] = [
  {
    id: 'reasoning',
    glyph: 'code',
    title: '推导公式',
    caption: '等比数列求和与代码实现',
    model: 'DeepSeek Flash',
    question: '推导等比数列前 n 项和并给出 TypeScript 实现',
    versions: [
      {
        reasoning: '设公比为 $q$，记 $S_n = \\sum_{k=0}^{n-1} a_1 q^k$。将 $S_n$ 与 $q S_n$ 错位相减得 $(1 - q) S_n = a_1 (1 - q^n)$，另单独处理 $q = 1$ 的情况。',
        body: '当 $q \\neq 1$ 时：\n\n$$S_n = a_1 \\frac{1 - q^n}{1 - q}$$\n\n```ts\nfunction geo(a: number, q: number, n: number) {\n  if (q === 1) return a * n;\n  return (a * (1 - q ** n)) / (1 - q);\n}\n```',
      },
    ],
  },
  {
    id: 'travel',
    glyph: 'map',
    title: '规划旅行',
    caption: '京都两日漫游路线',
    model: 'GPT-5',
    question: '第一次去京都，有两天时间。喜欢散步和拍照，帮我安排一条不赶路的路线。',
    versions: [{
      body: '**第一天 · 从清水寺走到鸭川**\n\n清晨从清水寺出发，沿三年坂、二年坂慢慢下坡。走到八坂通时回头看，能拍到木屋之间的五重塔。下午在祇园找间茶屋休息，傍晚从四条大桥下到鸭川河岸。\n\n**第二天 · 在京都西边慢慢走**\n\n早上去岚山竹林，穿过竹林往龟山公园走。午饭后沿桂川散步，在渡月桥附近拍山景。想多留一会儿，就坐在河边等夕阳。',
    }],
  },
  {
    id: 'versions',
    glyph: 'edit',
    title: '润色文字',
    caption: '一封邀请函的两种写法',
    model: 'DeepSeek Flash',
    question: '帮我润色这段读书会邀请，语气轻松一点。“周日下午三点，老地方见。请带一本喜欢的书。”',
    versions: [
      {
        body: '周日下午三点，老地方见！带上一本你最近舍不得放下的书，挑一小段读给我们听吧。',
      },
      {
        continued: true,
        body: '最近读到哪句话，让你想找个人聊聊？\n\n这个周日下午三点，我们还在老地方碰面。带上那本书，翻到你折了角的那一页。想读一段、聊两句，或者只听听大家的故事，都好。',
      },
    ],
  },
];

function starter(scene: DemoScene, action: string) {
  const button = document.createElement('button');
  button.type = 'button';
  button.dataset.demoScene = scene.id;
  button.title = scene.caption;
  button.setAttribute('aria-label', action + scene.title + '，' + scene.caption);
  button.append(icon(scene.glyph), scene.title);
  return button;
}

export function initLanding(openLogin: () => void) {
  const start = $('#landing-start');
  const guest = $<HTMLTextAreaElement>('#landing-prompt');
  const send = $<HTMLButtonElement>('#landing-send');
  const resize = bindPrompt(guest, send);
  const demo = $('.demo-window');
  const back = $('#demo-back');
  const useExample = $('#demo-use');
  const thread = $('#landing-demo-thread');
  const prompt = $('#prompt');
  let opener: HTMLButtonElement | undefined;

  guest.addEventListener('input', () => {
    send.disabled = !guest.value.trim();
    resize();
  });
  $('#landing-form').addEventListener('submit', event => {
    event.preventDefault();
    if (!send.disabled) openLogin();
  });
  $('#landing-continue').addEventListener('click', openLogin);

  function showStart(restoreFocus = true) {
    demo.hidden = true;
    start.hidden = false;
    if (restoreFocus) opener?.focus();
    opener = undefined;
  }
  $('#show-project').addEventListener('click', () => {
    showStart(false);
    const project = $('#project');
    project.focus({ preventScroll: true });
    project.scrollIntoView();
  });
  $('#back-to-start').addEventListener('click', () => {
    showStart(false);
    guest.focus({ preventScroll: true });
    window.scrollTo(0, 0);
  });
  back.addEventListener('click', () => showStart());
  document.addEventListener('keydown', event => {
    if (demo.hidden || event.key !== 'Escape' || event.isComposing || document.querySelector('dialog[open]')) return;
    showStart();
  });

  function fillPrompt(input: HTMLTextAreaElement, question: string) {
    if (input.disabled || input.value) return;
    input.value = question;
    input.dispatchEvent(new Event('input', { bubbles: true }));
    input.focus();
  }

  for (const scene of scenes) {
    const example = starter(scene, '查看示例对话，');
    example.addEventListener('click', () => {
      opener = example;
      start.hidden = true;
      demo.hidden = false;
      useExample.hidden = Boolean(guest.value);
      useExample.onclick = () => {
        showStart(false);
        fillPrompt(guest, scene.question);
      };
      $('#landing-demo-model').textContent = scene.model;
      renderDemo(scene, scene.versions.length - 1);
      back.focus();
    });
    $('#landing-examples').append(example);

    const suggestion = starter(scene, '填入问题，');
    suggestion.addEventListener('click', () => fillPrompt(prompt, scene.question));
    $('#chat-examples').append(suggestion);
  }

  function renderDemo(scene: DemoScene, versionIndex: number) {
    const version = scene.versions[versionIndex]!;
    const user = document.createElement('div');
    user.className = 'demo-user';
    user.textContent = scene.question;

    const assistant = document.createElement('div');
    assistant.className = 'demo-assistant';

    if (version.reasoning) {
      const details = document.createElement('details');
      details.className = 'thinking';
      details.dataset.state = 'done';
      const summary = document.createElement('summary');
      const title = document.createElement('span');
      title.className = 'thinking-title';
      title.textContent = '思考过程';
      summary.append(title, icon('chevron-down'));
      const reasoningBody = document.createElement('div');
      reasoningBody.className = 'message-content thinking-content';
      renderContent(reasoningBody, version.reasoning);
      details.append(summary, reasoningBody);
      assistant.append(details);
    }

    const body = document.createElement('div');
    body.className = 'message-content';
    renderContent(body, version.body);
    assistant.append(body);

    if (scene.versions.length > 1 || version.continued) {
      const actions = document.createElement('div');
      actions.className = 'demo-actions';
      if (version.continued) {
        const badge = document.createElement('span');
        badge.className = 'demo-continue-badge';
        badge.textContent = '已从中断处续写完成';
        actions.append(badge);
      }
      if (scene.versions.length > 1) {
        const picker = document.createElement('div');
        picker.className = 'reply-versions';
        picker.setAttribute('role', 'group');
        picker.setAttribute('aria-label', '演示回复版本');
        const prev = document.createElement('button');
        prev.type = 'button';
        prev.className = 'icon-button demo-version-previous';
        prev.title = '上一版示例';
        prev.setAttribute('aria-label', '上一版示例');
        prev.disabled = versionIndex <= 0;
        prev.append(icon('chevron-down'));
        prev.addEventListener('click', () => {
          renderDemo(scene, versionIndex - 1);
          $('.demo-version-next').focus();
        });
        const count = document.createElement('span');
        count.className = 'demo-version-count reply-version-count';
        count.textContent = `${versionIndex + 1}/${scene.versions.length}`;
        const next = document.createElement('button');
        next.type = 'button';
        next.className = 'icon-button demo-version-next';
        next.title = '下一版示例';
        next.setAttribute('aria-label', '下一版示例');
        next.disabled = versionIndex >= scene.versions.length - 1;
        next.append(icon('chevron-down'));
        next.addEventListener('click', () => {
          renderDemo(scene, versionIndex + 1);
          $('.demo-version-previous').focus();
        });
        picker.append(prev, count, next);
        actions.append(picker);
      }
      assistant.append(actions);
    }

    thread.replaceChildren(user, assistant);
  }

  return {
    takeDraft() {
      const draft = guest.value;
      guest.value = '';
      guest.style.height = '';
      send.disabled = true;
      showStart(false);
      return draft;
    },
  };
}
