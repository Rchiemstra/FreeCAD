# SPDX-License-Identifier: LGPL-2.1-or-later
"""CI pytest plugin retaining native logs until the final Coin-error verdict."""

import os
from pathlib import Path

import pytest

from coin_errors import require_clean
from coin_observer import install


def pytest_configure(config):
    config._coin_native_logs = {}
    install(os.environ["FREECAD_CI_COIN_ERRORS"])
    Path(os.environ["FREECAD_CI_COIN_ERRORS"] + ".active").touch()


@pytest.hookimpl(hookwrapper=True)
def pytest_fixture_setup(fixturedef, request):
    outcome = yield
    if outcome.excinfo:
        return
    value = outcome.get_result()
    if fixturedef.argname == "live_gui":
        paths = value.logs
    elif fixturedef.argname == "throwaway_profile":
        paths = [value["debug_dir"] / "launcher.log"]
    else:
        return
    for path in paths:
        path = Path(path)
        if path not in request.config._coin_native_logs:
            request.config._coin_native_logs[path] = path.open(encoding="utf-8", errors="replace")


def pytest_sessionfinish(session, exitstatus):
    problems = []
    for path, stream in session.config._coin_native_logs.items():
        try:
            require_clean(stream.read())
        except ValueError as error:
            problems.append(f"{path}: {error}")
        finally:
            stream.close()
    marker = Path(os.environ["FREECAD_CI_COIN_ERRORS"])
    try:
        require_clean(marker.read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        problems.append(str(error))
    if problems:
        reporter = session.config.pluginmanager.getplugin("terminalreporter")
        reporter.write_sep("=", "Coin errors fail CI")
        for problem in problems:
            reporter.write_line(problem, red=True)
        if session.exitstatus == 0:
            session.exitstatus = 1
