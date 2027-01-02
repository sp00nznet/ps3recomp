#!/usr/bin/env python3
"""Compare the constants our headers define with the PS3 SDK's, name by name.

    python tools/check_sdk_constants.py <SDK>/target

A swapped or invented number is easy to miss: cellSysutil's "the user's music is
playing" and "stopped" were the wrong way round, and every FMOD title lost its own
music. Needs your own SDK; nothing of it belongs in this repo, and this prints only
the names whose value differs. Names the SDK does not have cannot be checked.
"""
import glob
import os
import re
import sys

NAME = r'(?:CELL|SCE|SYS)_\w+'
# Ours on purpose: pad buttons are one mask over both half-words, file name lengths
# count the terminating zero, and the sync2 queue holds the host's objects.
OURS = ('CELL_PAD_CTRL_', 'CELL_FS_MAX_', 'CELL_SYNC2_QUEUE_SIZE')


def collect(files):
    """{name: [expression, ...]} from #define lines and enums."""
    found = {}
    for path in files:
        with open(path, encoding='latin1') as f:
            text = re.sub(r'//[^\n]*', '', re.sub(r'/\*.*?\*/', ' ', f.read(), flags=re.S)).replace('\\\n', ' ')
        for m in re.finditer(r'^[ \t]*#[ \t]*define[ \t]+(%s(?:\(\w+\))?)[ \t]+([^\n]+)$' % NAME, text, re.M):
            found.setdefault(m[1], []).append(m[2].strip())
        for body in re.findall(r'\benum\b[^{;()]*\{([^}]*)\}', text):
            last, step = '0', 0                     # the enumerator with a value, and the distance from it
            for item in re.sub(r'^\s*#.*$', '', body, flags=re.M).split(','):
                name, _, expr = (s.strip() for s in item.partition('='))
                if not re.fullmatch(r'\w+', name):      # empty, or the rest of a macro call with a comma in it
                    continue
                if expr:
                    last, step = expr, 0
                found.setdefault(name, []).append('(%s)+%d' % (last, step))
                step += 1
    return found


def value(expr, names, depth=0):
    """The number a C expression stands for; None when it is not a plain one."""
    if depth > 20:
        return None
    for name, (body, *_) in names.items() if '(' in expr else ():
        if name.endswith(')') and name.split('(')[0] in expr:    # a one-argument macro such as CELL_ERROR_CAST(x)
            func, arg = name[:-1].split('(')
            expr = re.sub(r'\b%s\s*\(([^()]*)\)' % func,
                          lambda m: '(' + re.sub(r'\b%s\b' % arg, lambda _: m[1], body) + ')', expr)
    expr = re.sub(r'\(\s*(?:unsigned\s+)?(?:int|long|u?int\d+_t|[us]\d+|CellError)\s*\)', '', expr)
    expr = re.sub(r'\b(0[xX][0-9a-fA-F]+|\d+)[uUlL]+\b', r'\1', expr)
    for name in set(re.findall(r'\b[A-Za-z_]\w*', expr)):
        inner = value(names[name][0], names, depth + 1) if name in names else None
        if inner is None:
            return None
        expr = re.sub(r'\b%s\b' % name, str(inner), expr)
    if not re.fullmatch(r'[\dxXa-fA-F\s()+\-*|&~<>]+', expr):
        return None
    try:
        return eval(re.sub(r'\b0+(?=\d)', '', expr)) & 0xFFFFFFFF
    except (SyntaxError, TypeError):
        return None


def differences(sdk, repo):
    def headers(root, *subs):
        return [p for s in subs for p in glob.glob(os.path.join(root, s, '**', '*.h'), recursive=True)]
    theirs = collect(headers(sdk, 'ppu/include', 'common/include'))
    ours = collect(p for p in headers(repo, 'include', 'libs', 'runtime') if 'tests' not in p)
    checked, wrong = 0, []
    for name in sorted(set(theirs) & set(ours)):
        want = {value(e, theirs) for e in theirs[name]} - {None}
        have = {value(e, ours) for e in ours[name]} - {None}
        if want and have and not name.startswith(OURS):
            checked += 1
            if not have <= want:
                wrong.append((name, sorted(have), sorted(want)))
    return checked, wrong


if __name__ == '__main__':
    if len(sys.argv) != 2 or not os.path.isdir(os.path.join(sys.argv[1], 'ppu', 'include')):
        sys.exit(__doc__)
    n, bad = differences(sys.argv[1], os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    for name, have, want in bad:
        print('%-52s ours %-12s SDK %s' % (name, '/'.join(map(hex, have)), '/'.join(map(hex, want))))
    print('%d constants checked, %d differ' % (n, len(bad)))
    sys.exit(1 if bad or not n else 0)
