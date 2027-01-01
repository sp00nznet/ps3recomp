#!/usr/bin/env python3
"""--code-end must not drop calls to real functions in silence.

Twisted Metal's executable has four small code sections after the import stubs.
Its port passed the end of the stubs as --code-end, every call into those
sections lifted to a comment, and a physics agent was left without its
functions: a clean build that froze in a match."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

# 0x10000: bl 0x10010; blr; 0; 0    0x10010: li r3,1; blr
CODE = bytes.fromhex('48000011' '4e800020' '00000000' '00000000' '38600001' '4e800020')
FUNCS = [{'start': '0x10000', 'end': '0x10008'}, {'start': '0x10010', 'end': '0x10018'}]


def lift(root, code_end):
    out = root / code_end
    r = subprocess.run([sys.executable, str(Path(__file__).with_name('ppu_lifter.py')),
                        str(root / 'code.bin'), '--raw', '--base', '0x10000',
                        '--functions', str(root / 'functions.json'), '--jobs', '1',
                        '--code-end', code_end, '--output', str(out)],
                       check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    return r.stderr, ''.join(p.read_text() for p in out.glob('*.cpp'))


def main():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / 'code.bin').write_bytes(CODE)
        (root / 'functions.json').write_text(json.dumps(FUNCS))
        err, text = lift(root, '0x10008')
        assert 'non-code 0x00010010' in text
        assert 'drops 1 call(s) to 1 function(s) past it: 0x00010010' in err, err
        assert 'at least 0x00010018' in err, err
        err, text = lift(root, '0x10018')
        assert 'func_00010010(ctx)' in text and 'WARNING: --code-end' not in err, err
    print('PASS: --code-end names the calls it drops')


if __name__ == '__main__':
    main()
