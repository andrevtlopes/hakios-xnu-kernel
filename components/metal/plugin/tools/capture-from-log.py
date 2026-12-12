#!/usr/bin/env python3
"""capture-from-log.py LOG OUT.cap: the "capture N WHAT ..." lines boot-arg metal_capture=NAME printed (HakiosMetalCA.m,
hakiosCapture:), in order, for tools/metal-replay.m. The lines are numbered; one the log lost is said, and a capture
with a line missing is not written (a replay of part of a draw says nothing)."""
import re
import sys


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    lines = {}
    pattern = re.compile(r'capture (\d+) (\S.*)$')
    with open(sys.argv[1], 'rb') as f:
        for raw in f:
            m = pattern.search(raw.decode('utf-8', 'replace').rstrip('\r\n'))
            if m:
                lines.setdefault(int(m.group(1)), m.group(2))
    if not lines:
        sys.exit('capture-from-log.py: no capture lines in %s' % sys.argv[1])
    last = max(lines)
    missing = [n for n in range(last + 1) if n not in lines]
    end = lines.get(last, '')
    if missing or not end.startswith('end '):
        sys.exit('capture-from-log.py: %d of %d lines missing (first %s), %s' %
                 (len(missing), last + 1, missing[:5], 'ended' if end.startswith('end ') else 'no end line'))
    with open(sys.argv[2], 'w') as out:
        for n in range(last + 1):
            out.write(lines[n] + '\n')
    print('capture-from-log.py: %d lines into %s: %s' % (last + 1, sys.argv[2], lines[0]))


if __name__ == '__main__':
    main()
