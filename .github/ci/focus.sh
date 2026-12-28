# Sourced by tests.sh; same steps as the gitlab.com lane.
resolve_focus_targets() {
cat >build-test/focus-read-tests.cmake <<'CMAKE' || return
# Trace the generated CTest registrations without executing the tests.
cmake_minimum_required(VERSION 3.19)
function(add_test)
endfunction()
function(set_tests_properties)
endfunction()
function(subdirs)
  foreach(dir IN LISTS ARGN)
    include("${CMAKE_CURRENT_LIST_DIR}/${dir}/CTestTestfile.cmake" OPTIONAL)
  endforeach()
endfunction()
include("${BUILD_DIR}/CTestTestfile.cmake")
CMAKE
local python
# Older test refs don't include Python in their development shell.
python=$(nix build --no-link --print-out-paths --inputs-from . nixpkgs#python3) || return
nix develop -c "$python/bin/python3" - "$CTEST_REGEX" <<'PY'
import json
import os
import subprocess
import sys
from collections import defaultdict
from pathlib import Path

build = Path('build-test').resolve()
target_list = Path('out/focus-targets.txt')
target_list.write_text('')

def ctest_list(*selection):
    return json.loads(subprocess.check_output([
        'ctest', '--test-dir', str(build), '-N', '--show-only=json-v1', *selection,
    ]))['tests']

selected = ctest_list('-R', sys.argv[1])
if not selected:
    sys.exit(0)
tests = {test['name']: test for test in ctest_list()}
properties = {
    name: {prop['name']: prop['value'] for prop in test.get('properties', [])}
    for name, test in tests.items()
}
fixtures = defaultdict(set)
for name, props in properties.items():
    for fixture in (*props.get('FIXTURES_SETUP', []), *props.get('FIXTURES_CLEANUP', [])):
        fixtures[fixture].add(name)

pending = [test['name'] for test in selected]
needed = set()
while pending:
    name = pending.pop()
    if name in needed or name not in tests:
        continue
    needed.add(name)
    props = properties[name]
    pending.extend(props.get('DEPENDS', []))
    for fixture in props.get('FIXTURES_REQUIRED', []):
        pending.extend(fixtures[fixture])

# CTest omits a command from JSON when its executable hasn't been built.
registered = {}
if any('command' not in tests[name] for name in needed):
    trace = build / 'focus-test-commands.jsonl'
    subprocess.run([
        'cmake', '--trace-expand', '--trace-format=json-v1', f'--trace-redirect={trace}',
        f'-DBUILD_DIR={build}', '-P', str(build / 'focus-read-tests.cmake'),
    ], check=True, stdout=subprocess.DEVNULL)
    with trace.open() as stream:
        for line in stream:
            entry = json.loads(line)
            if entry.get('cmd') == 'add_test':
                name, *command = entry['args']
                registered[name] = command

targets = {}
executables = defaultdict(set)
listing = subprocess.check_output(['ninja', '-C', str(build), '-t', 'targets', 'all'], text=True)
for line in listing.splitlines():
    target, _, rule = line.rpartition(': ')
    if target and rule != 'phony':
        path = Path(os.path.normpath(build / target))
        targets.setdefault(path, target)
        if '_EXECUTABLE_LINKER' in rule or (rule == 'CUSTOM_COMMAND' and not path.suffix):
            executables[path.name].add(path)

def target_for(value, directory):
    for base in (directory, build):
        target = targets.get(Path(os.path.normpath(base / value)))
        if target is not None:
            return target
    if '/' not in value and len(executables[value]) == 1:
        return targets[next(iter(executables[value]))]
    return None

resolved = set()
for name in sorted(needed):
    props = properties[name]
    command = tests[name].get('command') or registered.get(name)
    if not command:
        sys.exit(f'focus: no registered command for {name}')
    directory = Path(props.get('WORKING_DIRECTORY', build))
    paths = [*command, *props.get('REQUIRED_FILES', [])]
    # Tool paths also appear in --flag=path arguments and NAME=value
    # assignments, including CTest environment modifications.
    paths.extend(arg.split('=', 1)[1] for arg in command if '=' in arg)
    for assignment in props.get('ENVIRONMENT', []):
        paths.extend(assignment.partition('=')[2].split(':'))
    for assignment in props.get('ENVIRONMENT_MODIFICATION', []):
        paths.extend(assignment.partition('=')[2].partition(':')[2].split(':'))
    for value in filter(None, paths):
        target = target_for(value, directory)
        if target is not None:
            resolved.add(target)

target_list.write_text(''.join(f'{target}\n' for target in sorted(resolved)))
PY
}
