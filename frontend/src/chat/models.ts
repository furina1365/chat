import type { Client } from '../client';
import { $, icon } from '../dom';
import { errorCode, errorMessage } from '../errors';
import { bindMenu } from '../menu';
import type { Message, Model, ReasoningEffort } from '../types';
import type { ChatState } from './state';

function isReasoningEffort(value: unknown): value is ReasoningEffort {
  return value === 'high' || value === 'max';
}

export function latestAssistantModel(messages: readonly Message[]) {
  for (let i = messages.length - 1; i >= 0; --i) {
    const message = messages[i];
    if (message?.role === 'assistant' && message.provider && message.model) {
      return {
        provider: message.provider,
        model: message.model,
        reasoningEffort: isReasoningEffort(message.reasoning_effort) ? message.reasoning_effort : undefined,
      };
    }
  }
  return undefined;
}

export function bindModels(client: Client, state: ChatState, render: () => void, updateComposer: () => void) {
  const { api } = client;
  const modelSelect = $('#model-select');
  const composer = $('#chat-form .composer-box');
  const modelMenu = $('#model-menu');
  const menu = bindMenu(modelSelect, modelMenu, { manual: true });
  const modelOptions = $('#model-options');
  const modelOptionsToggle = $<HTMLButtonElement>('#model-options-toggle');
  const effortOptions = $('#effort-options');
  const effortControl = $('#effort-control');
  const effortSlider = $<HTMLInputElement>('#effort-slider');

  let models: Model[] = [];
  let modelError = '';
  let defaultModel: Model | null = null;
  let defaultReasoningEffort: ReasoningEffort | undefined;
  let choosingModel = false;

  function modelKey(model: Model) { return JSON.stringify([model.provider, model.model]); }
  function findModel(choice?: { provider?: string; model?: string } | null) {
    return choice?.provider && choice.model
      ? models.find((model) => model.provider === choice.provider && model.model === choice.model) || null
      : null;
  }

  function selectedModel(conversation = state.current()) {
    return findModel(conversation ?? defaultModel) || models[0] || null;
  }

  function selectedReasoningEffort(model: Model, conversation = state.current()): ReasoningEffort | undefined {
    let effort: ReasoningEffort | undefined;
    if (conversation) {
      const matched = findModel(conversation);
      effort = matched && matched.provider === model.provider && matched.model === model.model
        ? conversation.reasoningEffort : undefined;
    } else {
      effort = defaultReasoningEffort;
    }
    return effort && model.reasoning_efforts?.includes(effort) ? effort : model.reasoning_efforts?.[0];
  }

  function syncModelSelect() {
    const chosen = selectedModel();
    const effort = chosen ? selectedReasoningEffort(chosen) : undefined;
    const modelLabel = chosen ? `${chosen.provider} / ${chosen.model}` :
      models.length ? '模型不可用' : modelError ? '模型加载失败' : '正在加载模型…';
    const effortLabel = effort === 'max' ? 'Max' : 'High';
    const label = effort ? `${modelLabel} · ${effortLabel}` : modelLabel;
    $('#model-label').textContent = modelLabel;
    const modelEffort = $('#model-effort-label');
    modelEffort.hidden = !effort;
    modelEffort.textContent = effortLabel;
    modelSelect.title = label;
    modelSelect.setAttribute('aria-label', `选择模型和思考强度：${label}`);
    const key = chosen ? modelKey(chosen) : null;
    for (const option of modelOptions.querySelectorAll('button')) {
      option.setAttribute('aria-pressed', String(option.value === key));
    }
    modelOptions.hidden = Boolean(effort) && !choosingModel;
    effortOptions.hidden = !effort;
    modelOptionsToggle.setAttribute('aria-expanded', String(!modelOptions.hidden));
    modelOptionsToggle.setAttribute('aria-label', `切换模型：${modelLabel}`);
    modelOptionsToggle.title = modelLabel;
    $('#effort-model-label').textContent = chosen?.model ?? '';
    $('#effort-label').textContent = effortLabel;
    const efforts = chosen?.reasoning_efforts;
    effortControl.hidden = choosingModel || !efforts?.includes('high') || !efforts.includes('max');
    effortSlider.value = effort === 'max' ? '1' : '0';
    effortSlider.setAttribute('aria-valuetext', effortLabel);
    effortSlider.classList.toggle('max', effort === 'max');
    positionModelMenu();
  }

  function focusModelOption() {
    (modelOptions.querySelector<HTMLButtonElement>('[aria-pressed="true"]') ||
      modelOptions.querySelector<HTMLButtonElement>('button'))?.focus();
  }

  function openModelMenu() {
    if (modelSelect.disabled || menu.isOpen()) return;
    choosingModel = false;
    syncModelSelect();
    menu.open();
    positionModelMenu();
    if (effortOptions.hidden) focusModelOption();
    else if (effortControl.hidden) modelOptionsToggle.focus();
    else effortSlider.focus();
  }

  function positionModelMenu() {
    if (!menu.isOpen()) return;
    const trigger = modelSelect.getBoundingClientRect();
    const gap = 8;
    const above = trigger.top - gap - 12;
    const belowTop = composer.getBoundingClientRect().bottom + gap;
    const below = window.innerHeight - belowTop - 12;
    const openAbove = below < Math.min(modelMenu.scrollHeight, 360) && above > below;
    modelMenu.style.maxHeight = `${Math.max(0, Math.min(360, openAbove ? above : below))}px`;
    const rect = modelMenu.getBoundingClientRect();
    modelMenu.style.left = `${Math.max(12, Math.min(trigger.right - rect.width, window.innerWidth - rect.width - 12))}px`;
    modelMenu.style.top = `${openAbove ? trigger.top - gap - rect.height : belowTop}px`;
  }

  function renderModelOptions() {
    modelOptions.querySelectorAll('button').forEach((button) => button.remove());
    for (const model of models) {
      const option = document.createElement('button');
      option.type = 'button';
      option.value = modelKey(model);
      option.className = 'model-option';
      option.title = `${model.provider} / ${model.model}`;
      const name = document.createElement('span');
      name.className = 'model-option-name';
      name.textContent = option.title;
      option.append(name, icon('check'));
      option.addEventListener('click', () => {
        const conversation = state.current();
        if (option.getAttribute('aria-pressed') !== 'true') {
          if (conversation) {
            conversation.provider = model.provider;
            conversation.model = model.model;
            conversation.reasoningEffort = undefined;
            conversation.modelManual = true;
            conversation.modelManualVersion = (conversation.modelManualVersion ?? 0) + 1;
          } else {
            defaultModel = model;
            defaultReasoningEffort = undefined;
          }
        }
        choosingModel = false;
        syncModelSelect();
        updateComposer();
        if (effortOptions.hidden) {
          menu.close();
          modelSelect.focus();
        } else modelOptionsToggle.focus();
      });
      modelOptions.append(option);
    }
  }

  async function loadModels() {
    modelError = '';
    try {
      const data = await api('/api/models');
      if (!Array.isArray(data.models) || !data.models.length || !data.models.every((item) =>
        typeof item.provider === 'string' && typeof item.model === 'string' &&
        (item.reasoning_efforts === undefined || (Array.isArray(item.reasoning_efforts) &&
          item.reasoning_efforts.every(isReasoningEffort))))) {
        throw new Error('没有可用模型，请检查后端配置。');
      }
      models = data.models;
      if (!findModel(defaultModel)) {
        defaultModel = models[0] ?? null;
        defaultReasoningEffort = undefined;
      }
      renderModelOptions();
    } catch (error) {
      if (!client.session || errorCode(error) === 'session_changed') return;
      modelError = error instanceof TypeError ? '无法连接后端，请确认服务已启动。' : errorMessage(error);
    }
    $('#reload-models').hidden = !modelError;
    render();
  }
  modelSelect.addEventListener('click', (event) => {
    event.preventDefault();
    if (menu.isOpen()) menu.close();
    else openModelMenu();
  });
  modelSelect.addEventListener('keydown', (event) => {
    if (event.key === 'ArrowDown' || event.key === 'ArrowUp') {
      event.preventDefault();
      openModelMenu();
    }
  });
  modelOptionsToggle.addEventListener('click', () => {
    choosingModel = !choosingModel;
    syncModelSelect();
    if (choosingModel) focusModelOption();
  });
  effortSlider.addEventListener('input', () => {
    const effort = effortSlider.valueAsNumber === 1 ? 'max' : 'high';
    const conversation = state.current();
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
  modelMenu.addEventListener('keydown', (event) => {
    if (event.key === 'Escape') {
      event.preventDefault();
      menu.close();
      modelSelect.focus();
    } else if (event.key === 'Enter' && event.target === effortSlider) {
      event.preventDefault();
    }
  });
  modelOptions.addEventListener('keydown', (event) => {
    const options = [...modelOptions.querySelectorAll('button')];
    const index = options.findIndex((option) => option === event.target);
    if (index === -1) return;
    let next = index;
    if (event.key === 'ArrowUp') next = (index + options.length - 1) % options.length;
    else if (event.key === 'ArrowDown') next = (index + 1) % options.length;
    else if (event.key === 'Home') next = 0;
    else if (event.key === 'End') next = options.length - 1;
    else return;
    event.preventDefault();
    options[next]?.focus();
  });
  modelMenu.addEventListener('focusout', (event) => {
    if (event.relatedTarget instanceof Node && event.relatedTarget !== modelSelect && !modelMenu.contains(event.relatedTarget)) {
      menu.close();
    }
  });
  window.addEventListener('resize', positionModelMenu);
  $('#reload-models').addEventListener('click', loadModels);

  function resetChoice() {
    defaultModel = models[0] ?? null;
    defaultReasoningEffort = undefined;
  }

  function clear() {
    models = [];
    modelError = '';
    resetChoice();
    menu.close();
    renderModelOptions();
    $('#reload-models').hidden = true;
  }

  function disable(disabled: boolean) {
    modelSelect.disabled = disabled || !models.length;
    if (modelSelect.disabled) menu.close();
  }

  return {
    selectedModel, selectedReasoningEffort, resetChoice, disable, clear,
    load: loadModels, render: syncModelSelect, close: menu.close,
    get error() { return modelError; },
  };
}

export type ModelPicker = ReturnType<typeof bindModels>;
