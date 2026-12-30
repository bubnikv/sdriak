#!/usr/bin/env python3
"""Check the source tree against the architecture rules.

Known violations are counted in scripts/architecture_baseline.json. A count
above the baseline fails, and so does one below it until the baseline is
lowered with --update, so that a place once cleaned up stays clean.

Usage: scripts/check_architecture.py [--update]

--update only lowers counts. To accept a new violation, edit the baseline by
hand; the change is then visible in the commit.

Files that git ignores are skipped; new files not yet added to git are checked.
"""
import argparse
import json
import re
import subprocess
import sys
from collections import defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BASELINE = ROOT / 'scripts/architecture_baseline.json'

GUI_INCLUDE = re.compile(r'^[ \t]*#[ \t]*include[ \t]*[<"](?:[^>"]*/)?(?:gui/|imgui)[^>"]*[>"]', re.M)
GUI_USE = re.compile(r'\bgui::')
WATERFALL = re.compile(r'\bgui::waterfall\b')
MAIN_WINDOW = re.compile(r'\bgui::mainWindow\b')
SOURCE_REGISTRATION = re.compile(r'\bregisterSource\s*\(')
SINGLE_INSTANCE = re.compile(r'\bSDRPP_MOD_INFO\s*\{[^}]*,\s*1\s*\}')
PRIVATE_PATH = re.compile(r'(?<![\w.:-])private/\w')
MODULE = re.compile(r'^(\w+_modules/[^/]+)/')
# Comments, or string literals (kept, so that "//" inside one is not a comment)
COMMENT_OR_STRING = re.compile(r'//[^\n]*|/\*.*?\*/|("(?:\\.|[^"\\\n])*")', re.S)

RULES = {
    'dsp-utils-gui-include': 'core/src/dsp and core/src/utils must not include GUI headers',
    'signal-path-gui-include': 'core/src/signal_path must not include GUI headers',
    'signal-path-gui-access': 'core/src/signal_path must not use gui::; the GUI sets or reads the state that the signal path owns',
    'module-waterfall-access': 'modules must not use gui::waterfall directly',
    'main-window-access': 'only core/src/gui may use gui::mainWindow; a source reports its play state through sources::PlaybackRequest or playbackSession()',
    'source-not-unregistered': 'a module that registers a source must call unregisterSource() in its destructor',
    'source-instance-limit': 'a module that registers a source must declare 1 as its max instances: a source name has one owner',
    'module-without-tests': 'every module needs a test (add_test() in its CMakeLists.txt)',
    'private-reference': 'public files must not refer to files in the private folder',
}


def listed_files():
    out = subprocess.run(['git', 'ls-files', '-z', '--cached', '--others', '--exclude-standard'],
                         cwd=ROOT, check=True, capture_output=True).stdout
    names = sorted(set(out.decode('utf-8').split('\0')) - {''})
    return [name for name in names if (ROOT / name).is_file()]


def read(name):
    """The text of a file, or None for a binary one."""
    data = (ROOT / name).read_bytes()
    if b'\0' in data[:8000]:
        return None
    return data.decode('utf-8', errors='replace').replace('\r\n', '\n')


def without_comments(source):
    """Blank the comments and keep the line numbers."""
    return COMMENT_OR_STRING.sub(lambda m: m.group(1) or '\n' * m.group(0).count('\n'), source)


def scan():
    """{rule: {file or module: [location, ...]}}"""
    found = {rule: defaultdict(list) for rule in RULES}

    def add(rule, key, name, content, pattern):
        for match in pattern.finditer(content):
            line = content.count('\n', 0, match.start()) + 1
            found[rule][key].append(f'{name}:{line}')

    for name in listed_files():
        content = read(name)
        if content is None:
            continue
        add('private-reference', name, name, content, PRIVATE_PATH)

        module = MODULE.match(name)
        if module and name == f'{module[1]}/CMakeLists.txt' and not re.search(r'^\s*add_test\s*\(', content, re.M):
            found['module-without-tests'][module[1]].append(name)

        if not name.endswith(('.cpp', '.h', '.hpp', '.c', '.cc', '.mm')):
            continue
        code = without_comments(content)
        if name.startswith(('core/src/dsp/', 'core/src/utils/')):
            add('dsp-utils-gui-include', name, name, code, GUI_INCLUDE)
        elif name.startswith('core/src/signal_path/'):
            add('signal-path-gui-include', name, name, code, GUI_INCLUDE)
            add('signal-path-gui-access', name, name, code, GUI_USE)
        elif module:
            add('module-waterfall-access', module[1], name, code, WATERFALL)
            if '/tests/' not in name:
                if 'unregisterSource' not in code:
                    add('source-not-unregistered', module[1], name, code, SOURCE_REGISTRATION)
                if not SINGLE_INSTANCE.search(code):
                    add('source-instance-limit', module[1], name, code, SOURCE_REGISTRATION)
        if (name.startswith('core/') or module) and not name.startswith('core/src/gui/') and '/tests/' not in name:
            add('main-window-access', module[1] if module else name, name, code, MAIN_WINDOW)
    return found


def main():
    parser = argparse.ArgumentParser(description='Check the source tree against the architecture rules.')
    parser.add_argument('--update', action='store_true', help='lower the baseline to the current counts')
    args = parser.parse_args()

    found = scan()
    baseline = json.loads(BASELINE.read_text(encoding='utf-8'))
    worse = better = 0
    for rule, description in RULES.items():
        known = baseline.setdefault(rule, {})
        for key in sorted(set(known) | set(found[rule])):
            places = found[rule].get(key, [])
            allowed = known.get(key, 0)
            if len(places) > allowed:
                worse += 1
                print(f'FAIL {rule}: {key} has {len(places)}, allowed {allowed}\n     {description}')
                for place in places:
                    print(f'     {place}')
            elif len(places) < allowed:
                better += 1
                if not args.update:
                    print(f'LOWER {rule}: {key} went from {allowed} to {len(places)}')
                elif places:
                    known[key] = len(places)
                else:
                    del known[key]

    if args.update and better:
        BASELINE.write_text(json.dumps(baseline, indent=4, sort_keys=True) + '\n', encoding='utf-8', newline='\n')
        print(f'Baseline lowered in {better} place(s).')
    elif better:
        print('Fewer violations than the baseline: run scripts/check_architecture.py --update')
    if worse or (better and not args.update):
        return 1
    print(f'Architecture: ok ({sum(sum(v.values()) for v in baseline.values())} known violations)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
