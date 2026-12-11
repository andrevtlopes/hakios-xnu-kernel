#!/usr/bin/env python3
"""The stages a guest compiled, taken out of its console log into a directory: the seed of the stage cache for the next
system image (HM_CACHE_SEED, /hakios/share/hakios-metal-cache, which build-metal.py puts there).

A boot with boot-arg metal_cache_dump=1 writes every stage the plug-in compiles and keeps as lines
"HMSTAGE NAME PART/PARTS BASE64" (src/compiler.cpp, stageCacheDump). A stage all of whose parts are in the logs is
written as DIR/NAME; one with a part missing (a boot cut short, a line the console lost) is left out and counted. A
stage of another build of the compiler has another first part of its name (stageCacheGeneration) and is never found,
so only those of the plug-in now in the image are worth keeping: --generation HEX keeps those alone.

  metal-cache-from-log.py [--generation HEX] OUT_DIR LOG...
"""
import argparse, base64, os, re, sys

CHUNK = 768                                   # base64 characters a line, as compiler.cpp's stageCacheDump writes them
REST = re.compile(rb'[A-Za-z0-9+/=]+')
LINE = re.compile(rb'HMSTAGE (?P<name>[0-9a-f]{8}-[0-9a-f]{32}\.stage) (?P<k>\d+)/(?P<n>\d+) (?P<b64>[A-Za-z0-9+/=]+)')
MAGIC = b'HMCS'   # kCacheMagic 0x53434d48 as a stage file starts with it (little-endian)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('--generation', help='keep the stages of this build of the compiler alone (the 8 hex digits names start with)')
    ap.add_argument('out')
    ap.add_argument('logs', nargs='+')
    args = ap.parse_args()
    parts = {}   # name -> {k: bytes}, and how many
    total = {}
    repaired = 0
    for log in args.logs:
        with open(log, 'rb') as f:
            lines = f.read().split(b'\n')
        for i, line in enumerate(lines):
            m = LINE.search(line)
            if not m:
                continue
            name = m['name'].decode()
            if args.generation and not name.startswith(args.generation.lower() + '-'):
                continue
            k, n, b64 = int(m['k']), int(m['n']), m['b64']
            # A line another writer broke into: its message ends the line (its first letters, if they are base64's,
            # run on from the chunk) and the rest of the chunk is the next line, alone. Every chunk but a stage's
            # last is CHUNK characters, so the head is cut back to CHUNK less the rest; a last chunk broken into
            # has no length to go by and is left out (its stage then reads as having a part missing).
            rest = lines[i + 1].rstrip(b'\r') if i + 1 < len(lines) else b''
            if rest and REST.fullmatch(rest) and not LINE.search(rest):
                if k == n or len(rest) >= CHUNK or len(b64) < CHUNK - len(rest):
                    continue
                b64 = b64[:CHUNK - len(rest)] + rest
                repaired += 1
            total[name] = n
            parts.setdefault(name, {})[k] = b64
    os.makedirs(args.out, exist_ok=True)
    written = incomplete = bad = 0
    for name, got in sorted(parts.items()):
        if len(got) != total[name] or set(got) != set(range(1, total[name] + 1)):
            incomplete += 1
            continue
        try:
            data = base64.b64decode(b''.join(got[k] for k in range(1, total[name] + 1)), validate=True)
        except ValueError:
            bad += 1
            continue
        if not data.startswith(MAGIC):
            bad += 1
            continue
        with open(os.path.join(args.out, name), 'wb') as f:
            f.write(data)
        written += 1
    generations = sorted({n.split('-')[0] for n in parts})
    print(f'metal-cache-from-log.py: {written} stages into {args.out}; {incomplete} with a part missing, {bad} unreadable, '
          f'{repaired} lines broken into and mended; '
          f'generations {" ".join(generations) or "none"}')
    return 0 if written or not parts else 1


if __name__ == '__main__':
    sys.exit(main())
