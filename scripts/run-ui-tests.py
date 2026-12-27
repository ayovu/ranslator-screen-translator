#!/usr/bin/env python3
"""Run the interface tests (ui_tests) in a few processes at once.

    scripts/run-ui-tests.py [--processes N] [BINARY]

One after another they take over a minute, most of it waiting for timers and animations. Every
process has its own runtime, settings, data, cache and temporary directories and no session bus,
so the processes share nothing but the computer. That one can be late for a timer when it is
busy: a test that fails beside others runs once more alone, and only a second failure counts.
A process that ends early (a crash) is always a failure, also when its tests pass alone.
"""
import argparse
import concurrent.futures
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

RESULT = re.compile(r"^(PASS|SKIP|XFAIL|BPASS|BFAIL|FAIL!|XPASS|QFATAL)\s*: \w+::(\w+)\(", re.M)
FAILED = {"FAIL!", "XPASS", "QFATAL"}
# QTest itself ends a function that hangs after five minutes.
LONGEST_RUN = 15 * 60


def run(binary, work, arguments):
    """Runs the test program in directories of its own. Returns its output and exit status."""
    environment = dict(os.environ, QT_QPA_PLATFORM="offscreen")
    for name, directory in (
        ("XDG_RUNTIME_DIR", "runtime"),
        ("XDG_CONFIG_HOME", "config"),
        ("XDG_DATA_HOME", "data"),
        ("XDG_CACHE_HOME", "cache"),
        ("XDG_STATE_HOME", "state"),
        ("TMPDIR", "tmp"),
    ):
        path = work / directory
        path.mkdir(parents=True, mode=0o700)
        environment[name] = str(path)
    environment["DBUS_SESSION_BUS_ADDRESS"] = f"unix:path={work / 'no-bus'}"
    try:
        result = subprocess.run(
            [binary, *arguments],
            env=environment,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            timeout=LONGEST_RUN,
            check=False,
        )
        return result.stdout.decode("utf-8", "replace"), result.returncode
    except subprocess.TimeoutExpired as error:
        return (error.stdout or b"").decode("utf-8", "replace") + "\nStopped: too slow", -1


def outcome(names, output):
    """The functions that failed, and those without a result because the process ended first."""
    results = {}
    for result, name in RESULT.findall(output):
        results.setdefault(name, set()).add(result)
    failed = [name for name in names if results.get(name, set()) & FAILED]
    return failed, [name for name in names if name not in results]


def reason(name, output):
    """The lines of QTest about a failed function."""
    lines = output.splitlines()
    for number, line in enumerate(lines):
        found = RESULT.match(line)
        if found and found[1] in FAILED and found[2] == name:
            details = [line]
            for more in lines[number + 1 : number + 5]:
                if not more.startswith("   "):
                    break
                details.append(more)
            return "\n".join(details)
    return ""


def crash(output):
    """The signal and the calls that led to it. QTest asks a debugger, if there is one, which
    also lists every other thread and hundreds of lines about the memory."""
    calls = [part for part in output.split("\n\n") if "<signal handler called>" in part]
    if not calls:
        return "\n".join(output.splitlines()[-25:])
    signal = re.findall(r"^Received signal .*", output, re.M)
    return "\n".join(signal + calls)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--processes", type=int, default=4)
    parser.add_argument("binary", nargs="?", default="build/native-checks/ui_tests", type=Path)
    options = parser.parse_args()
    binary = options.binary.resolve()
    started = time.monotonic()
    with tempfile.TemporaryDirectory(prefix="ranslator-ui-") as work:
        work = Path(work)
        listed, _ = run(binary, work / "list", ["-functions"])
        names = re.findall(r"^(\w+)\(\)$", listed, re.M)
        if not names:
            print(listed, file=sys.stderr)
            sys.exit(f"{binary} lists no tests")
        processes = max(1, min(options.processes, len(names)))
        # Neighbours in the file are often alike and equally slow: deal them out in turn.
        shares = [names[number::processes] for number in range(processes)]
        with concurrent.futures.ThreadPoolExecutor(processes) as pool:
            directories = [work / str(number) for number in range(processes)]
            results = list(pool.map(lambda s, d: run(binary, d, s), shares, directories))
        again, problems = [], []
        for share, (output, status) in zip(shares, results):
            failed, missing = outcome(share, output)
            again += [(name, reason(name, output)) for name in failed]
            if missing:
                # The first one without a result was running when the process ended.
                again += [(name, "") for name in missing]
                problems.append(f"a process ended early in {missing[0]} (status {status})")
                print(f"{problems[-1]}, after {' '.join(share[: share.index(missing[0])])}")
                print(crash(output))
        for number, (name, details) in enumerate(again):
            output, status = run(binary, work / f"alone-{number}", [name])
            failed, missing = outcome([name], output)
            if failed or missing or status != 0:
                problems.append(name)
                print(output)
            elif details:
                print(f"Failed beside others, passed alone:\n{details}")
    print(
        f"{len(names)} interface tests in {processes} processes, "
        f"{time.monotonic() - started:.0f} s: "
        + (f"FAILED: {'; '.join(problems)}" if problems else "all passed")
    )
    sys.exit(1 if problems else 0)


if __name__ == "__main__":
    main()
