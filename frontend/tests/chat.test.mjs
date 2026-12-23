import assert from 'node:assert/strict';
import test from 'node:test';
import { apiOrigin } from '../src/browser';
import { createClient } from '../src/client';
import { createDrafts } from '../src/chat/drafts';
import { readEvents } from '../src/chat/events';
import { createHistoryPages } from '../src/chat/history-pages';
import { readHistory } from '../src/chat/history-sync';
import { createReply, preservePartialReply } from '../src/chat/reply';
import { withinContextLimit } from '../src/chat/request';
import { ChatState } from '../src/chat/state';
import { retryAction } from '../src/chat/retry';
import { ApiError, generationError } from '../src/errors';

test('a Chat server on the preview port keeps its own origin', () => {
  for (const host of ['127.0.0.1', '[::1]', 'localhost']) {
    const url = new URL(`http://${host}:8000/`);
    assert.equal(apiOrigin(url, 'dev'), url.origin);
    assert.equal(apiOrigin(url, ''), `http://${host}:53411`);
  }
});

function stream(...chunks) {
  return new Response(new ReadableStream({
    start(controller) {
      for (const chunk of chunks) controller.enqueue(chunk);
      controller.close();
    },
  }), { headers: { 'Content-Type': 'text/event-stream; charset=utf-8' } });
}

function conversation(messages = []) {
  return { id: '42', loaded: true, messages };
}

const model = { provider: 'test', model: 'small' };
const send = { requestId: 'r1', content: '问题', raw: ' 问题 ', model, parentId: null, error: '' };
const meta = { user_message_id: '91', assistant_message_id: '92' };

test('title search discards late pages after typing, clearing or switching accounts', async t => {
  t.mock.timers.enable({ apis: ['setTimeout'] });
  const requests = [];
  const state = new ChatState();
  const pages = createHistoryPages({
    session: {},
    api(path, _, signal) {
      const response = Promise.withResolvers();
      requests.push({ path, signal, ...response });
      return response.promise;
    },
  }, state, { render() {}, renderList() {} });

  pages.setQuery('山');
  pages.setQuery('山茶');
  t.mock.timers.runAll();
  assert.equal(requests.length, 1);
  assert.equal(new URL(requests[0].path, 'http://localhost').searchParams.get('q'), '山茶');
  pages.setQuery('会议');
  t.mock.timers.runAll();
  assert.ok(requests[0].signal.aborted);
  requests[0].resolve({ items: [{ id: '1' }], next: null });
  await requests[0].promise;
  assert.deepEqual(state.conversations, []);
  assert.ok(pages.current.loading);
  pages.setQuery('');
  requests[1].resolve({ items: [{ id: '2' }], next: null });
  await requests[1].promise;
  assert.deepEqual(state.conversations, []);
  assert.equal(pages.current.query, '');

  const loading = pages.load();
  pages.clear();
  requests[2].resolve({ items: [{ id: '3' }], next: null });
  await loading;
  assert.deepEqual(state.conversations, []);
});
const done = { assistant_message_id: '92', finish_reason: 'stop' };
const question = { role: 'user', id: '91', parent_id: null, content: '问题' };
const answer = { role: 'assistant', id: '92', parent_id: '91', content: '前文', reasoning: '想', continue_from: 'v1' };
const resume = { requestId: 'r2', answerId: '92', revision: 'v1', error: '' };

test('incremental history merges against the confirmed snapshot and retires a former continuation', async () => {
  const chat = conversation([question, answer]);
  const snapshot = { token: 'first', messages: chat.messages.slice() };
  const next = { ...question, id: '93', parent_id: '92' };
  const reply = { ...answer, id: '94', parent_id: '93' };
  chat.messages.push(next, { ...reply, content: '本地流式内容' });
  const result = await readHistory(async path => {
    assert.equal(path, '/api/conversation?id=42&sync=first');
    return { conversation: { current_message_id: '94' }, retained: 2, messages: [next, reply], sync_token: 'next' };
  }, chat.id, snapshot, () => true);
  assert.equal(result.messages[0], question);
  assert.equal(result.messages[1].continue_from, undefined);
  assert.equal(snapshot.messages[1].continue_from, 'v1');
  assert.deepEqual(result.messages.slice(2), [next, reply]);
  assert.equal(result.sync_token, 'next');
});

test('polling preserves unchanged messages and replaces a continued reply with the same ID', async () => {
  const snapshot = { token: 'first', messages: [question, answer] };
  const data = { conversation: { current_message_id: '92' }, sync_token: 'next' };
  const read = delta => readHistory(async () => ({ ...data, ...delta }), '42', snapshot, () => true);
  const idle = await read({ retained: 2, messages: [] });
  assert.equal(idle.messages[1], answer);
  const continued = { ...answer, content: '前文续写', continue_from: 'v2' };
  const changed = await read({ retained: 1, messages: [continued] });
  assert.deepEqual(changed.messages, [question, continued]);
  const switched = await read({ messages: [question, { ...answer, id: '95' }] });
  assert.equal(switched.messages[1].id, '95');
});

test('invalid prefixes and old servers fall back once, stale responses and auth errors do not', async () => {
  const snapshot = { token: 'old', messages: [question, answer] };
  const full = { conversation: { current_message_id: '92' }, messages: [question, answer] };
  for (const invalid of [{ retained: 3, messages: [] }, { retained: 1, messages: [question] },
    { ...full, retained: 1, messages: [] }, new ApiError('旧服务', 'invalid_request', 400)]) {
    const requests = [];
    const result = await readHistory(async path => {
      requests.push(path);
      if (requests.length > 1) return full;
      if (invalid instanceof Error) throw invalid;
      return invalid;
    }, '42', snapshot, () => true);
    assert.deepEqual(requests, ['/api/conversation?id=42&sync=old', '/api/conversation?id=42']);
    assert.equal(result, full);
  }
  assert.equal(await readHistory(async () => full, '42', snapshot, () => false), undefined);
  await assert.rejects(readHistory(async () => { throw new ApiError('登录失效', 'unauthenticated', 401); },
    '42', snapshot, () => true), { status: 401 });
});

test('retry chooses the same original, draft, refresh or regeneration action for each state', () => {
  const state = new ChatState();
  const chat = conversation([question, answer]);
  state.conversations.push(chat);
  state.activeId = chat.id;
  const activity = state.activity(chat.id);
  const choose = (options = {}) => retryAction(state, { hasModel: true, ...options });
  assert.equal(choose(), undefined);
  activity.loadFailed('无法加载');
  assert.deepEqual(choose(), { kind: 'refresh', id: chat.id });
  assert.equal(choose({ send }).request, send);
  assert.deepEqual(choose({ send: { ...send, rejected: true } }), { kind: 'submit' });
  assert.equal(choose({ send: { ...send, rejected: true }, hasModel: false }).kind, 'refresh');
  chat.loaded = false;
  assert.equal(choose({ send }).kind, 'refresh');
  chat.loaded = true;
  chat.active_message_id = '92';
  assert.equal(choose({ send }).kind, 'refresh');
  chat.active_message_id = null;
  activity.loaded(chat);
  chat.messages = [question];
  assert.deepEqual(choose(), { kind: 'regenerate', conversation: chat });
  state.conversationLoad = { id: chat.id };
  assert.equal(choose(), undefined);
  state.conversationLoad = null;
  state.activeId = null;
  assert.deepEqual(choose({ retryCreate: true }), { kind: 'submit' });
  assert.equal(choose({ retryCreate: true, creating: true }), undefined);
});

test('confirmation only clears the matching send and retry respects the current continuation revision', () => {
  const state = new ChatState();
  const chat = conversation([question, { ...answer }]);
  state.conversations.push(chat);
  state.activeId = chat.id;
  const activity = state.activity(chat.id);
  const request = { ...send, attachments: [{ id: '1', mode: 'text' }] };
  const reply = createReply(chat, request);
  activity.begin(reply);
  assert.equal(retryAction(state, { send: request }), undefined);
  assert.equal(activity.matchingSend('问题', [{ id: '1', mode: 'image' }]), undefined);
  assert.equal(activity.matchingSend('问题', request.attachments), request);
  activity.confirm({ ...request });
  assert.equal(activity.send, request);
  activity.confirm(request);
  assert.equal(activity.send, undefined);
  const continuation = createReply(chat, { ...resume });
  activity.begin(continuation);
  activity.confirm(continuation.request);
  activity.finishReply(chat, continuation, { refreshed: false, savedFlightError: '', quotaError: '' });
  assert.equal(retryAction(state, {}).request, continuation.request);
  chat.messages.at(-1).continue_from = 'v2';
  activity.loaded(chat);
  assert.equal(activity.action, undefined);
  assert.equal(retryAction(state, {}), undefined);
});


test('SSE handles every byte boundary in UTF-8, comments, multiline data and CRLF', async () => {
  const bytes = new TextEncoder().encode(': keepalive\r\nevent: delta\r\ndata: {\r\ndata: "text":"回复🙂"}\r\n\r\nevent: done\ndata: {}\n\n');
  for (let split = 1; split < bytes.length; ++split) {
    const events = [];
    await readEvents(stream(bytes.slice(0, split), bytes.slice(split)), (name, data) => {
      events.push([name, data]);
      return name === 'done';
    });
    assert.deepEqual(events, [['delta', { text: '回复🙂' }], ['done', {}]]);
  }
});

test('SSE rejects incomplete, malformed and oversized events and releases the reader', async () => {
  for (const [text, error] of [
    ['data: {}\n\n', { code: 'stream_incomplete' }],
    ['data: []\n\n', /回复事件格式异常/],
    ['data: ' + 'x'.repeat(1024 * 1024), /回复事件过大/],
  ]) {
    const response = stream(new TextEncoder().encode(text));
    await assert.rejects(readEvents(response, () => false), error);
    assert.equal(response.body.locked, false);
  }
});

test('sending binds one question, keeps attachment metadata local and respects later model choices', () => {
  const chat = conversation();
  const attachments = [{ id: '11', name: 'a.txt', mode: 'text' }];
  const { body, consume } = createReply(chat, { ...send, attachments });
  assert.deepEqual(body.attachments, [{ id: '11', mode: 'text' }]);
  assert.equal(body.request_id, 'r1');
  assert.equal(chat.messages.length, 0);
  Object.assign(chat, { model: 'large', modelManual: true, modelManualVersion: 1 });
  assert.equal(consume('meta', meta).first, true);
  assert.equal(consume('meta', meta).first, false);
  assert.throws(() => consume('meta', { ...meta, user_message_id: '99' }), /消息 ID/);
  consume('reasoning_delta', { text: '思考' });
  consume('delta', { text: '回答' });
  consume('done', done);
  assert.equal(chat.messages.length, 2);
  assert.deepEqual(chat.messages[0].attachments, attachments);
  assert.equal(chat.messages[1].reasoning, '思考');
  assert.equal(chat.messages[1].content, '回答');
  assert.equal(chat.model, 'large');
  assert.equal(chat.modelManual, true);
});

test('retry reuses the request ID without appending a replay to the current branch', () => {
  const chat = conversation([question, answer]);
  const { body, consume } = createReply(chat, send, true);
  assert.equal(body.request_id, send.requestId);
  consume('meta', meta);
  consume('delta', { text: '回放' });
  consume('done', done);
  assert.deepEqual(chat.messages, [question, answer]);
});

test('continuation extends the current answer once, while a snapshot defers to history', () => {
  const chat = conversation([question, answer]);
  const snapshot = createReply(chat, resume, true);
  snapshot.consume('meta', { ...meta, snapshot: true });
  assert.equal(snapshot.flight.finished, true);
  assert.deepEqual(chat.messages, [question, answer]);
  const { body, consume } = createReply(chat, resume);
  assert.deepEqual(body, {
    stream: true, request_id: 'r2', conversation_id: '42', continue_message_id: '92', continue_from: 'v1',
  });
  consume('meta', meta);
  consume('reasoning_delta', { text: '法' });
  consume('delta', { text: '后文' });
  consume('done', done);
  assert.equal(chat.messages.length, 2);
  assert.equal(chat.messages[1].content, '前文后文');
  assert.equal(chat.messages[1].reasoning, '想法');
  assert.equal(chat.messages[1].continue_from, undefined);
});

test('regeneration only replaces the last answer on a matching terminal event', () => {
  const chat = conversation([question, answer]);
  const { body, consume } = createReply(chat, { requestId: 'r3', questionId: '91', model });
  assert.equal(body.regenerate_message_id, '91');
  consume('meta', { ...meta, assistant_message_id: '93' });
  consume('delta', { text: '另一个版本' });
  assert.throws(() => consume('done', done), /消息 ID/);
  assert.deepEqual(chat.messages, [question, answer]);
  consume('done', { ...done, assistant_message_id: '93' });
  assert.equal(chat.messages.length, 2);
  assert.equal(chat.messages[1].content, '另一个版本');
});

test('partial continuation survives a failed history refresh without duplicating the prefix', () => {
  const chat = conversation([question, answer]);
  const { flight, consume } = createReply(chat, resume);
  consume('meta', meta);
  consume('delta', { text: '后文' });
  preservePartialReply(chat, flight, '中断', '', false);
  assert.equal(chat.messages.length, 2);
  assert.equal(chat.messages[1].state, 'interrupted');
  assert.equal(chat.messages[1].content, '前文后文');
  assert.equal(chat.messages[1].continue_from, undefined);
});

test('a retry conflict confirms only the same saved question and attachments', () => {
  const state = new ChatState();
  const chat = conversation([question, { ...answer, state: 'completed' }]);
  const error = generationError({ code: 'conflict', reason: 'request_already_recorded', error: '请刷新。' }, 409);
  assert.equal(state.activity(chat.id).reconcileUnconfirmedReply(chat, send, error, true, true, false), send);
  const other = { ...send, attachments: [{ id: '11', mode: 'text' }] };
  assert.equal(state.activity(chat.id).reconcileUnconfirmedReply(chat, other, error, true, true, false), undefined);
  assert.ok(state.activity(chat.id).notice);
});

test('queue rejection regenerates the saved question or retries the original draft after rollback', () => {
  for (const chatCredentialEnabled of [false, true]) {
    const state = new ChatState();
    const chat = conversation();
    state.conversations.push(chat);
    state.activeId = chat.id;
    const activity = state.activity(chat.id);
    const attachments = [{ id: '11', mode: 'text' }];
    const request = { ...send, attachments };
    const reply = createReply(chat, request);
    activity.begin(reply);
    request.error = '模型任务队列已满，请稍后重试。';
    const responseError = generationError({ code: 'unavailable', reason: 'model_queue_full', error: request.error }, 503);
    if (!chatCredentialEnabled) {
      chat.messages = [{ ...question, attachments }, {
        role: 'assistant', id: '92', parent_id: '91', state: 'failed', content: '', reasoning: '',
        error: '请求未开始生成，请重试。',
      }];
    }
    activity.loaded(chat);
    const confirmed = activity.finishReply(chat, reply, {
      refreshed: true, chatCredentialEnabled, responseError, savedFlightError: '', quotaError: '',
    });
    const retry = retryAction(state, { send: activity.matchingSend(send.content, attachments), hasModel: true });
    if (chatCredentialEnabled) {
      assert.equal(confirmed, undefined);
      assert.equal(retry.kind, 'request');
      assert.equal(retry.request, request);
      assert.equal(retry.request.requestId, send.requestId);
      assert.deepEqual(retry.request.model, model);
      assert.deepEqual(retry.request.attachments, [{ id: '11', mode: 'text' }]);
    } else {
      assert.equal(confirmed, request);
      assert.equal(activity.send, undefined);
      assert.equal(activity.failure, '模型任务队列已满，请稍后重试。');
      assert.deepEqual(retry, { kind: 'regenerate', conversation: chat });
    }
  }
});

test('send recovery depends on the response reason, saved history and credential mode', () => {
  function pending(error, { refreshed = true, credential = false, retry = true, generating = false } = {}) {
    const state = new ChatState();
    const chat = conversation();
    if (generating) chat.active_message_id = '92';
    const activity = state.activity(chat.id);
    activity.send = { ...send };
    state.activity(chat.id).reconcileUnconfirmedReply(chat, activity.send, error, refreshed, retry, credential);
    return activity.send?.requestId;
  }

  for (const [status, code, reason, message] of [
    [503, 'unavailable', 'model_queue_full', '模型任务队列已满，请稍后重试。'],
    [409, 'conflict', 'request_already_recorded', '该请求已处理或正在生成，请刷新历史后重试。'],
  ]) {
    for (const error of [message, '请稍后重试。']) {
      const failure = generationError({ code, reason, error }, status);
      assert.equal(pending(failure), undefined);
      assert.equal(pending(failure, { refreshed: false }), send.requestId);
      assert.equal(pending(failure, { generating: true }), send.requestId);
      assert.equal(pending(generationError({ code, error }, status)), send.requestId);
      if (status === 503) {
        assert.equal(pending(failure, { credential: true }), send.requestId);
        assert.equal(pending(failure, { retry: false }), undefined);
      }
    }
  }
});

test('continuation retries stop on a changed or unsupported reply, even if history cannot refresh', () => {
  for (const [status, code, reason, message] of [
    [409, 'conflict', 'reply_changed', '当前回复已变化，请刷新历史后继续生成。'],
    [400, 'invalid_request', 'cannot_continue', '此回复无法继续生成。'],
  ]) {
    for (const error of [message, '请刷新。']) {
      const chat = conversation([question, answer]);
      const state = new ChatState();
      const activity = state.activity(chat.id);
      activity.action = resume;
      state.activity(chat.id).reconcileUnconfirmedReply(chat, resume, generationError({ code, error }, status), false, true, false);
      assert.equal(activity.action, resume);
      state.activity(chat.id).reconcileUnconfirmedReply(chat, resume, generationError({ code, reason, error }, status), false, true, false);
      assert.equal(activity.action, undefined);
    }
  }
});

test('stopping after the server completed a reply clears the stream without a false cancellation notice', () => {
  const state = new ChatState();
  const chat = conversation();
  const reply = createReply(chat, send);
  const activity = state.activity(chat.id);
  activity.flight = reply.flight;
  reply.consume('meta', meta);
  reply.flight.stopped = true;
  chat.messages.push({ ...answer, state: 'completed' });
  state.activity(chat.id).finishReply(chat, reply, {
    refreshed: true, savedFlightError: '', quotaError: '', chatCredentialEnabled: false,
  });
  assert.equal(activity.flight, undefined);
  assert.equal(activity.notice, undefined);
  assert.equal(state.busy(chat), false);
});

test('quota rejection keeps a continuation retry only while the answer revision still matches', () => {
  const state = new ChatState();
  const chat = conversation([question, answer]);
  const outcome = { refreshed: true, savedFlightError: '', quotaError: '额度不足', chatCredentialEnabled: false };
  const activity = state.activity(chat.id);
  const reply = createReply(chat, resume);
  state.activity(chat.id).finishReply(chat, reply, outcome);
  assert.equal(activity.action, resume);
  assert.equal(activity.failure, '额度不足');
  chat.messages[1] = { ...answer, continue_from: 'v2' };
  state.activity(chat.id).finishReply(chat, createReply(chat, resume, true), outcome);
  assert.equal(activity.action, undefined);
});

test('context checks count UTF-8 bytes independently for each role', () => {
  const user = { role: 'user', content: '中'.repeat(80 * 1024) };
  const assistant = { role: 'assistant', content: 'x'.repeat(4 * 1024 * 1024) };
  assert.equal(withinContextLimit([user, assistant]), true);
  assert.equal(withinContextLimit([user, question]), false);
  assert.equal(withinContextLimit([assistant, answer]), false);
  assert.equal(withinContextLimit(Array(201).fill(question)), false);
});

test('forget and reset cancel only the affected streams and discard stale retry state', () => {
  const state = new ChatState();
  const chat = conversation([question, answer]);
  const a = createReply(chat, resume).flight;
  const b = createReply(conversation(), send).flight;
  Object.assign(state.activity(chat.id), { flight: a, action: resume });
  state.activity('43').flight = b;
  assert.equal(state.activity(chat.id).matchingAction(chat), resume);
  chat.messages[1] = { ...answer, continue_from: 'v2' };
  assert.equal(state.activity(chat.id).matchingAction(chat), undefined);
  state.forget(chat.id);
  assert.equal(state.isCurrent(chat.id, a), false);
  assert.equal(a.controller.signal.aborted, true);
  assert.equal(b.controller.signal.aborted, false);
  assert.equal(state.activity(chat.id).action, undefined);
  state.reset();
  assert.equal(b.controller.signal.aborted, true);
  assert.equal(state.isCurrent('43', b), false);
});

test('a delayed unauthorized response cannot sign out a new session', async t => {
  const onSignOut = t.mock.fn();
  const client = createClient('', onSignOut);
  const response = Promise.withResolvers();
  const fetch = t.mock.method(globalThis, 'fetch', () => response.promise);
  client.setSession({ session_id: 'old' });
  const pending = client.api('/api/models');
  assert.equal(fetch.mock.calls[0].arguments[1].headers['X-Chat-Session'], 'old');
  client.setSession({ session_id: 'new' });
  response.resolve(Response.json({ code: 'unauthenticated' }, { status: 401 }));
  await assert.rejects(pending, { code: 'session_changed' });
  assert.equal(onSignOut.mock.callCount(), 0);
  assert.equal(client.session.session_id, 'new');
});

test('draft confirmation preserves edits and drafts are isolated by session', () => {
  const drafts = createDrafts();
  drafts.setSession('a');
  drafts.write('42', '改过的草稿');
  drafts.confirm('42', '旧草稿');
  assert.equal(drafts.visible('42'), '改过的草稿');
  drafts.setSession('b');
  assert.equal(drafts.restore('42'), '');
});
