#!/usr/bin/env python3
"""Check shared site token usage through chat HTTP and a mock upstream."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
from pathlib import Path
import runpy
import socket
import subprocess
import time
import uuid


PERSONAL_SUITE = runpy.run_path(str(Path(__file__).with_name('test-personal-token-quota.py')))
SUITE = PERSONAL_SUITE['SUITE']
require = SUITE['require']
question = PERSONAL_SUITE['question']
stream = PERSONAL_SUITE['stream']


def usage(chat, personal, site, *, site_limit=2_000_000, personal_missing=False, site_missing=False):
    data, _ = chat.api('/api/token-usage', 200)
    require(data == {
        'personal': {'confirmed_tokens': personal, 'limit': 1_000_000,
                     'missing_usage': personal_missing, 'recover_at': None},
        'site': {'confirmed_tokens': site, 'limit': site_limit,
                 'missing_usage': site_missing, 'recover_at': None},
    }, f'unexpected usage: {data}')


def shared_usage(first, second, model, **_):
    usage(first, 0, 0)
    usage(second, 0, 0)
    request = question(first, 'nonstream')
    reply, _ = first.api('/api/chat', 200, request)
    usage(first, 18, 18)
    usage(second, 0, 18)
    replay, _ = first.api('/api/chat', 200, request)
    require(replay == reply and model.calls['nonstream'] == 1, 'replay called the upstream again')
    usage(first, 18, 18)
    with stream(second, question(second, 'missing', stream=True)) as events:
        require(list(events)[-1][0] == 'done', 'missing report prevented completion')
    usage(first, 18, 18, site_missing=True)
    usage(second, 0, 18, personal_missing=True, site_missing=True)
    other = {**question(second, 'other-user'), 'request_id': request['request_id']}
    second.api('/api/chat', 200, other)
    usage(first, 18, 36, site_missing=True)
    usage(second, 18, 36, personal_missing=True, site_missing=True)


def site_rejection(error, recover_at):
    require(error['code'] == 'site_token_quota_exceeded' and error['recover_at'] == recover_at,
            f'unexpected quota error {error}')


def site_limit(first, second, model, **_):
    queued_user = SUITE['Chat'](first.port, first.process)
    queued_user.login()
    waiting = question(queued_user, 'worker-queued', stream=True)
    with stream(first, question(first, 'worker-first', stream=True)) as first_events, \
            stream(first, question(first, 'worker-second', stream=True)) as second_events:
        require(model.started['worker-first'].wait(3) and model.started['worker-second'].wait(3),
                'upstream did not receive the running calls')
        with stream(queued_user, waiting) as waiting_events:
            charged = question(second, 'capped')
            reply, _ = second.api('/api/chat', 200, charged)
            snapshot, _ = queued_user.api('/api/token-usage', 200)
            recover_at = snapshot['site']['recover_at']
            now = time.time() * 1000
            require(snapshot['personal']['confirmed_tokens'] == 0 and snapshot['site']['confirmed_tokens'] == 18 and
                    snapshot['site']['limit'] == 18 and now + 86_395_000 < recover_at <= now + 86_400_000,
                    f'unexpected quota snapshot {snapshot}')
            rejected = question(queued_user, 'blocked-new')
            regenerate = {
                **{key: value for key, value in charged.items() if key != 'content'},
                'request_id': uuid.uuid4().hex, 'regenerate_message_id': reply['user_message_id'],
            }
            continuing = {
                'conversation_id': charged['conversation_id'], 'request_id': uuid.uuid4().hex, 'stream': False,
                'continue_message_id': reply['assistant_message_id'], 'continue_from': charged['request_id'],
            }
            for client, action in [(queued_user, rejected), (second, regenerate), (second, continuing)]:
                error, _ = client.api('/api/chat', 429, action)
                site_rejection(error, recover_at)
            replay, _ = second.api('/api/chat', 200, charged)
            require(replay == reply, 'site quota blocked a completed replay')
            model.gates['worker-first'].set()
            require(list(first_events)[-1][0] == 'done', 'first in-flight generation was stopped')
            received = list(waiting_events)
            event, error = received[-1]
            require(event == 'error', f'queued generation got unexpected events {received}')
            latest, _ = queued_user.api('/api/token-usage', 200)
            site_rejection(error, latest['site']['recover_at'])
            require(latest['site']['confirmed_tokens'] == 36, f'in-flight settlement was lost: {latest}')
        model.gates['worker-second'].set()
        require(list(second_events)[-1][0] == 'done', 'second in-flight generation was stopped')

    data, _ = queued_user.api('/api/conversation?id=' + waiting['conversation_id'], 200)
    require(data['conversation']['active_message_id'] is None and data['messages'][-1]['state'] == 'failed',
            f'blocked task kept its generation slot: {data}')
    latest, _ = queued_user.api('/api/token-usage', 200)
    require(latest['personal']['confirmed_tokens'] == 0 and latest['site']['confirmed_tokens'] == 54 and
            latest['site']['recover_at'] >= recover_at, f'unexpected settled usage {latest}')
    require(model.calls == {'worker-first': 1, 'worker-second': 1, 'capped': 1},
            f'blocked or replayed generation contacted upstream: {model.calls}')


def age_usage(redis_port, namespace, first, second):
    # Place HTTP-created records near expiry so the production 24-hour window runs at its usual setting.
    ids = [chat.api('/api/auth/me', 200)[0]['user']['id'] for chat in (first, second)]
    scope = f'{namespace}:auth:token-quota'
    script = '''
local time = redis.call('TIME')
local now = time[1] * 1000 + math.floor(time[2] / 1000)
local window = 86400000
for i = 1, 2 do
  local score = now - window + tonumber(ARGV[i])
  for _, member in ipairs(redis.call('ZRANGE', KEYS[i], 0, -1)) do
    redis.call('ZADD', KEYS[i], 'XX', score, member)
    redis.call('ZADD', KEYS[3], 'XX', score, member)
  end
end
return now + tonumber(ARGV[2])
'''
    args = ['EVAL', script, '3', *(f'{scope}:personal:{user}:times' for user in ids), f'{scope}:site:times',
            '1500', '4500']
    command = '*' + str(len(args)) + '\r\n' + ''.join(f'${len(arg)}\r\n{arg}\r\n' for arg in args)
    with socket.create_connection((SUITE['HOST'], redis_port), timeout=5) as connection:
        connection.sendall(command.encode())
        with connection.makefile('rb') as response:
            result = response.readline()
    require(result.startswith(b':'), f'could not age test usage records: {result}')
    return int(result[1:])


def rolling_expiry(first, second, model, *, redis_port, namespace):
    with stream(first, question(first, 'missing', stream=True)) as events:
        require(list(events)[-1][0] == 'done', 'missing report prevented completion')
    first.api('/api/chat', 502, question(first, 'body-error'))
    second.api('/api/chat', 200, question(second, 'other-user'))
    recovered_at = age_usage(redis_port, namespace, first, second)
    snapshot, _ = first.api('/api/token-usage', 200)
    require(snapshot['personal']['confirmed_tokens'] == 9 and snapshot['personal']['missing_usage'] and
            snapshot['site'] == {'confirmed_tokens': 27, 'limit': 18, 'missing_usage': True,
                                 'recover_at': recovered_at}, f'unexpected starting usage {snapshot}')
    rejected = question(first, 'allowed-after-expiry')

    def first_expired():
        snapshot, _ = first.api('/api/token-usage', 200)
        return snapshot if snapshot['site']['confirmed_tokens'] == 18 else None

    snapshot = SUITE['wait_for']('first usage record to expire', 4, first_expired)
    require(snapshot['personal']['confirmed_tokens'] == 0 and not snapshot['personal']['missing_usage'] and
            not snapshot['site']['missing_usage'], f'first charge or missing marker remained: {snapshot}')
    second_snapshot, _ = second.api('/api/token-usage', 200)
    require(second_snapshot['personal']['confirmed_tokens'] == 18, f'later charge expired first: {second_snapshot}')
    error, _ = first.api('/api/chat', 429, rejected)
    site_rejection(error, recovered_at)

    def second_expired():
        snapshot, _ = second.api('/api/token-usage', 200)
        return snapshot['site']['confirmed_tokens'] == 0

    SUITE['wait_for']('second usage record to expire', 5, second_expired)
    usage(second, 0, 0, site_limit=18)
    usage(first, 0, 0, site_limit=18)
    first.api('/api/chat', 200, rejected)
    require(model.calls['allowed-after-expiry'] == 1, 'a request did not resume after expiry')


CASES = {'shared-usage': (shared_usage, None),
         'site-limit': (site_limit, {'site_token_quota': 18, 'worker_threads': 2}),
         'rolling-expiry': (rolling_expiry, {'site_token_quota': 18})}


def run_backend(name, binary, ports, cases):
    failures = 0
    for case in cases:
        with ExitStack() as stack:
            model = stack.enter_context(PERSONAL_SUITE['model_server']())
            models = [{'provider': 'deepseek', 'model': 'deepseek-flash', 'api': 'openai-completions',
                       'base_url': f"http://{SUITE['HOST']}:{model.server_port}/v1", 'api_key': 'local-test'}]
            test, options = CASES[case]
            namespace = f'site-test:{uuid.uuid4().hex}'
            config = {'server_options': options, 'models': models, 'namespace': namespace}
            try:
                first = stack.enter_context(SUITE['chat_server'](binary, model, *ports, **config))
                second = stack.enter_context(SUITE['chat_server'](binary, model, *ports, **config))
                test(first, second, model, redis_port=ports[1], namespace=namespace)
            except Exception as error:
                print(f'FAIL {name}/{case}: {error}', flush=True)
                failures += 1
            else:
                print(f'PASS {name}/{case}', flush=True)
    return failures


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--reactor', type=Path, required=True)
    parser.add_argument('--proactor', type=Path, required=True)
    parser.add_argument('--case', action='append', choices=CASES)
    args = parser.parse_args()
    backends = {name: getattr(args, name).resolve() for name in ('reactor', 'proactor')}
    for name, binary in backends.items():
        actual = subprocess.check_output([binary, '--network-backend'], text=True, timeout=5).strip()
        require(actual == name, f'--{name} received a {actual} binary')
    cases = args.case or CASES
    with ExitStack() as stack, ThreadPoolExecutor(max_workers=2) as pool:
        ports = SUITE['start_databases'](stack)
        futures = [pool.submit(run_backend, name, binary, ports, cases) for name, binary in backends.items()]
        failures = sum(future.result() for future in futures)
    print(f'{2 * len(cases) - failures} passed, {failures} failed')
    return int(failures > 0)


if __name__ == '__main__':
    raise SystemExit(main())
