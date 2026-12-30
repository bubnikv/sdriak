#!/usr/bin/env python3
"""Check a change before it is called done: architecture rules, build, tests.

Usage: scripts/check.py [--no-build] [--tree DIR] [--config NAME]

    --no-build   architecture rules only (about a second)
    --tree DIR   build tree, configured with OPT_BUILD_TESTS=ON
                 (default: build-msvc-x64-bench on Windows, build-linux elsewhere)
    --config NAME  configuration, for a tree that holds several

Runs from any shell: on Windows the MSVC environment is set up when cl.exe is
not on PATH.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_TREE = 'build-msvc-x64-bench' if os.name == 'nt' else 'build-linux'

# convolutional_* compares a randomly seeded error rate with a limit and fails
# by chance; CI leaves it out too.
RANDOM_TESTS = 'convolutional_'
TEST_TIMEOUT_S = 300


def msvc_environment():
    """The environment after vcvarsall.bat x64."""
    vswhere = Path(os.environ['ProgramFiles(x86)']) / 'Microsoft Visual Studio/Installer/vswhere.exe'
    install = subprocess.run([str(vswhere), '-latest', '-products', '*', '-property', 'installationPath'],
                             check=True, capture_output=True, text=True).stdout.strip()
    vcvars = Path(install) / 'VC/Auxiliary/Build/vcvarsall.bat'
    if not install or not vcvars.is_file():
        sys.exit('No Visual Studio with C++ tools found.')
    out = subprocess.run(f'cmd /s /c ""{vcvars}" x64 >nul 2>&1 && set"',
                         check=True, capture_output=True, text=True, errors='replace').stdout
    return dict(line.split('=', 1) for line in out.splitlines() if '=' in line[1:])


def cache_value(cache, name):
    match = re.search(rf'^{name}:\w+=(.*)$', cache, re.M)
    return match[1].strip() if match else ''


def step(title, command, env=None):
    print(f'== {title}', flush=True)
    start = time.monotonic()
    code = subprocess.run(command, cwd=ROOT, env=env).returncode
    print(f'== {title}: {"ok" if code == 0 else "FAILED"} ({time.monotonic() - start:.0f} s)\n', flush=True)
    return code == 0


def main():
    parser = argparse.ArgumentParser(description='Architecture rules, build and tests.')
    parser.add_argument('--no-build', action='store_true', help='architecture rules only')
    parser.add_argument('--tree', default=DEFAULT_TREE, help='build tree (default: %(default)s)')
    parser.add_argument('--config', help='configuration, for a tree that holds several')
    args = parser.parse_args()

    # A failed rule does not stop the build: one run reports everything.
    rules_ok = step('Architecture', [sys.executable, str(ROOT / 'scripts/check_architecture.py')])
    if args.no_build:
        return 0 if rules_ok else 1

    tree = (ROOT / args.tree).resolve()
    cache_file = tree / 'CMakeCache.txt'
    if not cache_file.is_file():
        sys.exit(f'{tree} is not a configured build tree. Configure one with -DOPT_BUILD_TESTS=ON or pass --tree.')
    cache = cache_file.read_text(encoding='utf-8', errors='replace')
    if cache_value(cache, 'OPT_BUILD_TESTS').upper() not in ('ON', '1', 'TRUE', 'YES'):
        sys.exit(f'{tree} is configured without OPT_BUILD_TESTS=ON, so it has no tests to run.')

    # Visual Studio trees need the configuration named even when they have one.
    configs = [c for c in cache_value(cache, 'CMAKE_CONFIGURATION_TYPES').split(';') if c]
    if len(configs) > 1 and not args.config:
        sys.exit(f'{tree} holds several configurations. Pass --config with one of: {", ".join(configs)}.')
    if args.config and args.config not in (configs or [cache_value(cache, 'CMAKE_BUILD_TYPE')]):
        sys.exit(f'{tree} has no configuration {args.config}.')
    config = args.config or (configs[0] if configs else '')

    env = msvc_environment() if os.name == 'nt' and not shutil.which('cl') else None
    jobs = str(os.cpu_count() or 4)
    build = [cache_value(cache, 'CMAKE_COMMAND'), '--build', str(tree), '--parallel', jobs]
    if config:
        build += ['--config', config]
    if os.name != 'nt':
        # Outside MSVC the libcorrect tests are not part of the default target.
        build += ['--target', 'all', 'test_runners']
    if not step('Build', build, env):
        return 1

    tests = [cache_value(cache, 'CMAKE_CTEST_COMMAND'), '--test-dir', str(tree), '-j', jobs,
             '--output-on-failure', '--no-tests=error', '--timeout', str(TEST_TIMEOUT_S),
             '--progress', '-E', f'^{RANDOM_TESTS}']
    if config:
        tests += ['-C', config]
    tests_ok = step('Tests', tests, env)
    return 0 if rules_ok and tests_ok else 1


if __name__ == '__main__':
    sys.exit(main())
