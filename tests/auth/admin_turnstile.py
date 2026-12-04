#!/usr/bin/env python3
"""Run the administrator Turnstile browser scenarios with isolated services."""

from tests.support.databases import start_databases
from tests.support import http as SSE
from tests.support import registration as REGISTRATION

from tests.auth.admin_turnstile_fixture import siteverify
from tests.support.admin import PASSWORD, configuration

import argparse
from contextlib import ExitStack
import os
from pathlib import Path
import subprocess


HERE = Path(__file__).parent


def browser_regression(binary, databases, env, browser, enabled, screenshot=None):
    config = configuration(databases, False)
    with SSE.server_process(binary, config, env=env) as (port, process, _):
        client = REGISTRATION.chat_ready(port, process)
        client.login()
        env = {**env, "CHAT_ADMIN_TEST_PASSWORD": PASSWORD, "CHAT_ORDINARY_TEST_COOKIE": client.cookie}
    config["auth"]["turnstile"]["enabled"] = enabled
    with SSE.server_process(binary, config, env=env, serve_frontend=True) as (port, process, _):
        REGISTRATION.chat_ready(port, process)
        args = ["node", HERE / "admin-turnstile-browser.cjs", f"http://{SSE.HOST}:{port}", browser,
                "on" if enabled else "off"]
        if screenshot:
            args.append(screenshot)
        subprocess.run(args, check=True, timeout=60, env=env)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reactor", type=Path)
    parser.add_argument("--proactor", type=Path)
    parser.add_argument("--browser", type=Path, required=True, help="Chrome executable for Playwright")
    parser.add_argument("--screenshot", type=Path, help="capture the enabled admin login form during Playwright")
    args = parser.parse_args()
    binaries = [(name, binary.resolve()) for name, binary in
                (("reactor", args.reactor), ("proactor", args.proactor)) if binary]
    if not binaries:
        parser.error("pass --reactor and/or --proactor")
    with ExitStack() as stack:
        databases = start_databases(stack)
        for name, binary in binaries:
            assert subprocess.check_output([binary, "--network-backend"], text=True, timeout=5).strip() == name
            with siteverify() as mock:
                env = {**os.environ, "CHAT_TEST_SITEVERIFY_PORT": str(mock.server_port)}
                browser_regression(binary, databases, env, args.browser, True, args.screenshot)
                browser_regression(binary, databases, env, args.browser, False)
                print(f"PASS {name}/browser", flush=True)



if __name__ == "__main__":
    main()
