import { $, feedback } from '../dom';
import { errorCode, errorMessage } from '../errors';

export async function submitForm(
  form: HTMLFormElement, target: HTMLElement, action: () => Promise<void>,
  options: { onSettled?: () => void; reauthenticate?: () => void },
) {
  const owner = form.closest<HTMLElement>('#account-page') || form;
  const controls = [...owner.querySelectorAll<HTMLInputElement | HTMLButtonElement>('input, button')];
  if (form.id === 'auth-form') controls.push(...document.querySelectorAll<HTMLButtonElement>('.auth-links button'));
  if (owner.dataset.busy) return;
  owner.dataset.busy = 'true';
  controls.forEach((element) => { element.disabled = true; });
  feedback(target, '正在处理…');
  let failure: { message: string; reauthenticate: boolean } | undefined;
  try {
    await action();
  } catch (error) {
    const code = errorCode(error);
    if (code !== 'session_changed') {
      failure = {
        message: error instanceof TypeError ? '无法连接服务，请稍后重试。' : errorMessage(error),
        reauthenticate: code === 'reauthentication_required',
      };
    }
  } finally {
    delete owner.dataset.busy;
    controls.forEach(element => { element.disabled = false; });
    options.onSettled?.();
  }
  if (!failure) return;
  if (failure.reauthenticate) options.reauthenticate?.();
  const statusTarget = !target.isConnected && form.id === 'auth-form' ? $('#auth-status') : target;
  feedback(statusTarget, failure.message);
}
