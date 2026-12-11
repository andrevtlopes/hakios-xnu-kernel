#!/usr/bin/env python3
"""boot-times.py LOG...: when a visionOS boot on the Quest reached its graphics milestones, in seconds of guest uptime.

The console's lines carry no time of their own; the Metal plug-in's "tl: M made US committed US done US gpu US" lines
(boot-arg touch_lat=1) carry the guest's mach_absolute_time in microseconds, so each milestone is given the time of the
nearest such line after it (before it, at the log's end). Milestones: the first pipeline the window server links
(wakeboardd's composite_N_layers), SurfBoard's Metal device, the first swap (MiniIOMobileFramebuffer), and the time
the plug-in spent linking and compiling, summed from its "in N ms" lines, by process."""
import re, sys
from collections import defaultdict

MILESTONES = [
    ('backboardd device', re.compile(r'HakiosMetal\[backboardd \d+\]: device:')),
    ('compositor linked', re.compile(r'HakiosMetal\[wakeboardd \d+\]: linked composite_N_layers')),
    ('SurfBoard device', re.compile(r'HakiosMetal\[SurfBoard \d+\]: device:')),
    ('first swap', re.compile(r'MiniIOMobileFramebuffer: swap \d+ \(#0\)')),
]
TL = re.compile(r'^tl: M made \d+ committed \d+ done (\d+)')
SPENT = re.compile(r'HakiosMetal\[(\w+) \d+\]: (?:linked|compiled) .* in ([\d.]+) ms')

for path in sys.argv[1:]:
    lines = open(path, errors='replace').read().splitlines()
    clock = [None] * len(lines)
    nxt = None
    for i in range(len(lines) - 1, -1, -1):
        m = TL.match(lines[i])
        if m: nxt = int(m.group(1)) / 1e6
        clock[i] = nxt
    prev = None
    for i in range(len(lines)):
        m = TL.match(lines[i])
        if m: prev = int(m.group(1)) / 1e6
        if clock[i] is None: clock[i] = prev
    print(path)
    for name, rx in MILESTONES:
        at = next((i for i, l in enumerate(lines) if rx.search(l)), None)
        print(f'  {name:18} ' + (f'{clock[at]:8.1f} s  (line {at + 1})' if at is not None and clock[at] is not None else '      --'))
    spent = defaultdict(float)
    for l in lines:
        m = SPENT.search(l)
        if m: spent[m.group(1)] += float(m.group(2)) / 1e3
    print('  compiling and linking: ' + ', '.join(f'{p} {s:.0f} s' for p, s in sorted(spent.items(), key=lambda x: -x[1])))
