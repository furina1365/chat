#!/usr/bin/env python3
"""Check personal token usage through chat HTTP and a Chat Completions upstream."""

from tests.support import http as SUITE

from tests.support.quota import model_server, question, run_suite, snapshot, stream

import time
import uuid


HOST = SUITE.HOST
require = SUITE.require


def nonstream(chat, model):
    anonymous = SUITE.Chat(chat.port, chat.process)
    anonymous.api('/api/token-usage', 401)
    snapshot(chat, 0)
    request = question(chat, 'nonstream')
    original, _ = chat.api('/api/chat', 200, request)
    snapshot(chat, 18)
    replay, _ = chat.api('/api/chat', 200, request)
    require(replay == original, f'replay changed the saved reply {replay}')
    snapshot(chat, 18)
    require(model.calls['nonstream'] == 1, 'replay made another upstream request')


def personal_limit(chat, model):
    request = question(chat, 'capped')
    reply, _ = chat.api('/api/chat', 200, request)
    data, _ = chat.api('/api/token-usage', 200)
    recover_at = data['personal']['recover_at']
    now = time.time() * 1000
    require(isinstance(recover_at, int) and now + 86_395_000 < recover_at <= now + 86_400_000,
            f'unexpected recovery time: {recover_at}')
    snapshot(chat, 18, limit=18, recover_at=recover_at)
    replay, _ = chat.api('/api/chat', 200, request)
    require(replay == reply and model.calls['capped'] == 1, 'exhaustion blocked completed replay')

    new = question(chat, 'blocked-new')
    for action in [new, {
        **{key: value for key, value in request.items() if key != 'content'},
        'request_id': uuid.uuid4().hex, 'regenerate_message_id': reply['user_message_id'],
    }, {
        'conversation_id': request['conversation_id'], 'request_id': uuid.uuid4().hex, 'stream': False,
        'continue_message_id': reply['assistant_message_id'], 'continue_from': request['request_id'],
    }]:
        error, _ = chat.api('/api/chat', 429, action)
        require(error['code'] == 'personal_token_quota_exceeded' and error['recover_at'] == recover_at,
                f'unexpected quota error {error}')
    conversation, _ = chat.api(f"/api/conversation?id={new['conversation_id']}", 200)
    require(conversation['messages'] == [], f'rejected turn posted messages: {conversation}')
    conversation, _ = chat.api(f"/api/conversation?id={request['conversation_id']}", 200)
    answer = conversation['messages'][-1]
    require(answer['state'] == 'completed' and answer['continue_from'] == request['request_id'],
            f'rejected actions changed the existing answer: {answer}')
    require(sum(model.calls.values()) == 1, f'rejected action contacted the model: {model.calls}')
    snapshot(chat, 18, limit=18, recover_at=recover_at)

    device = SUITE.Chat(chat.port, chat.process)
    account, _ = chat.api('/api/auth/me', 200)
    _, cookie = device.api('/api/auth/login', 200, {'identifier': account['user']['username'],
                                                    'password': 'isolated SSE regression password'})
    device.cookie = cookie.split(';', 1)[0]
    snapshot(device, 18, limit=18, recover_at=recover_at)

    other_user = SUITE.Chat(chat.port, chat.process)
    other_user.login()
    snapshot(other_user, 0, limit=18)
    other_user.api('/api/chat', 200, question(other_user, 'other-user'))
    require(model.calls['other-user'] == 1, 'another account was blocked by personal quota')


def stream_usage(chat, _model):
    for name, total, missing in [('detached', 18, False), ('with-choices', 36, False), ('missing', 36, True)]:
        with stream(chat, question(chat, name, stream=True)) as events:
            received = list(events)
        require([event for event, _ in received] == ['meta', 'delta', 'done'], f'unexpected stream {received}')
        snapshot(chat, total, missing=missing)


def error_usage(chat, _model):
    chat.api('/api/chat', 502, question(chat, 'body-error'))
    snapshot(chat, 9, missing=True)
    with stream(chat, question(chat, 'asynchronous-error', stream=True)) as events:
        received = list(events)
    require([event for event, _ in received] == ['meta', 'delta', 'error'], f'unexpected stream {received}')
    snapshot(chat, 17, missing=True)


def detail_usage(chat, _model):
    with stream(chat, question(chat, 'details-after-totals', stream=True)) as events:
        require(list(events)[-1][0] == 'done', 'later usage details prevented completion')
    snapshot(chat, 18)
    chat.api('/api/chat', 200, question(chat, 'detail-only'))
    snapshot(chat, 34, missing=True)


def queued_limit(chat, model):
    first = question(chat, 'worker-first', stream=True)
    second = question(chat, 'worker-second', stream=True)
    waiting = question(chat, 'worker-queued', stream=True)
    with stream(chat, first) as first_events, stream(chat, second) as second_events:
        require(model.started['worker-first'].wait(3) and model.started['worker-second'].wait(3),
                'workers did not contact the upstream')
        with stream(chat, waiting) as waiting_events:
            model.gates['worker-first'].set()
            require(list(first_events)[-1][0] == 'done', 'first worker failed to settle')
            received = list(waiting_events)
            event, rejection = received[-1]
            require(event == 'error' and rejection['code'] == 'personal_token_quota_exceeded',
                    f'queued request got unexpected stream {received}')
            require(model.calls['worker-queued'] == 0, 'queued request reached the upstream')
        snapshot(chat, 18, limit=18, recover_at=rejection['recover_at'])
        model.gates['worker-second'].set()
        require(list(second_events)[-1][0] == 'done', 'an already dispatched request was stopped')
    data, _ = chat.api('/api/conversation?id=' + waiting['conversation_id'], 200)
    require(data['conversation']['active_message_id'] is None and data['messages'][-1]['state'] == 'failed',
            f'rejected queue task kept its generation slot: {data}')
    usage, _ = chat.api('/api/token-usage', 200)
    snapshot(chat, 36, limit=18, recover_at=usage['personal']['recover_at'])
    require(usage['personal']['recover_at'] >= rejection['recover_at'], 'recovery discarded a later charge')


CASES = {'nonstream': nonstream, 'personal-limit': personal_limit, 'stream-usage': stream_usage,
         'error-usage': error_usage, 'detail-usage': detail_usage, 'queued-limit': queued_limit}


if __name__ == '__main__':
    limit = {'personal_token_quota': 18, 'worker_threads': 2}
    raise SystemExit(run_suite(__doc__, CASES, model_server, 'openai-completions',
                               {'personal-limit': limit, 'queued-limit': limit}))
