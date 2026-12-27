#!/usr/bin/env python3
"""Every guest-frame present in the project template's frame clock takes the flip.

templates/project/main.cpp presents a completed frame from three places. Two of
them take the pending flip with cellGcm_take_flip_pending() and present only if
one was pending. If a present does not take it, the flag stays set and the next
pass presents the same frame a second time, so each flip is shown twice and
anything counting presents counts every frame twice.

The check: each present_guest_frame() call in frame_clock() has a
cellGcm_take_flip_pending() call earlier in its own block or in the condition
that guards that block.
"""
from pathlib import Path
import re

root = Path(__file__).resolve().parents[1]
source = (root / 'templates/project/main.cpp').read_text(encoding='utf-8')
# Comments out, so a mention in prose neither satisfies nor trips the check.
source = re.sub(r'/\*.*?\*/', lambda m: re.sub(r'[^\n]', ' ', m.group(0)), source, flags=re.S)
source = re.sub(r'//[^\n]*', '', source)

start = source.index('frame_clock(')
body_open = source.index('{', start)
depth, end = 0, body_open
for end in range(body_open, len(source)):
    depth += {'{': 1, '}': -1}.get(source[end], 0)
    if depth == 0:
        break
body = source[body_open:end + 1]


def enclosing_block_start(text, at):
    """Offset of the '{' that opens the innermost block containing `at`."""
    depth = 0
    for i in range(at - 1, -1, -1):
        if text[i] == '}':
            depth += 1
        elif text[i] == '{':
            if depth == 0:
                return i
            depth -= 1
    return 0


calls = [m.start() for m in re.finditer(r'\bpresent_guest_frame\s*\(\s*\)\s*;', body)]
assert calls, 'frame_clock() no longer calls present_guest_frame(); update this test'
failures = []
for at in calls:
    block = enclosing_block_start(body, at)
    # The block's own statements before the call, plus the condition guarding it.
    guard = body[body.rfind('\n', 0, body.rfind('\n', 0, block)) + 1:block]
    if 'cellGcm_take_flip_pending()' not in guard + body[block:at]:
        line = source.count('\n', 0, body_open + at) + 1
        failures.append(line)

if failures:
    raise SystemExit('templates/project/main.cpp: present_guest_frame() without '
                     'cellGcm_take_flip_pending() at line(s) %s: that flip is presented twice'
                     % ', '.join(map(str, failures)))
print('template flip present: %d presents, each takes its flip' % len(calls))
