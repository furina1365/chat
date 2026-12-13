export function bindPrompt(prompt: HTMLTextAreaElement, submit: HTMLButtonElement) {
  const touchInput = window.matchMedia('(pointer: coarse)');
  prompt.addEventListener('keydown', event => {
    if (event.key !== 'Enter' || event.shiftKey || event.isComposing || touchInput.matches) return;
    event.preventDefault();
    if (!submit.disabled) prompt.form?.requestSubmit(submit);
  });

  return function resizePrompt() {
    prompt.style.height = 'auto';
    prompt.style.height = `${Math.min(prompt.scrollHeight, 220)}px`;
  };
}
