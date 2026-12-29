#!/usr/bin/env python3
"""Claude Code Stop hook: send architecture violations back to the agent.

Exit code 2 keeps the agent working and shows it stderr. That happens once per
stop: when the agent stops again (stop_hook_active), it is let go, so a
violation it must not fix cannot trap it.
"""
import json
import subprocess
import sys
from pathlib import Path

if json.load(sys.stdin).get('stop_hook_active'):
    sys.exit(0)

check = subprocess.run([sys.executable, str(Path(__file__).with_name('check_architecture.py'))],
                       capture_output=True, text=True)
if check.returncode != 0:
    print(check.stdout + check.stderr
          + '\nFix what your own changes caused. If you did not cause it, or were asked not to edit, '
            'change nothing and tell the user.', file=sys.stderr)
    sys.exit(2)
