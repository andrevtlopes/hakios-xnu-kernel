#!/usr/bin/env python3
"""What a visionOS program needs that the system volume does not have: every Mach-O under the given paths of the
firmware's rootfs (an app bundle: its executable, its frameworks, its plug-ins), and every library they link, followed
down: a library in the dyld shared cache is there (and so is all it links), one in the volume's tree is followed into,
and one in neither is reported, with whether the firmware has it (then --firmware PATH of build-metal.py puts it back).

    missing-deps.py --rootfs FIRMWARE_ROOTFS --tree IMAGE_TREE --cache-list LIST [--have PATH,...] PATH...

LIST: `ipsw dyld info --dylibs` of the volume's cache. --have: paths taken as on the volume although the tree has none
(build-metal.py's --apps and --firmware). Weak links are reported apart: a program starts without them."""
import argparse, os, plistlib, re, subprocess, sys
from pathlib import Path

MH_MAGICS = {b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe', b'\xbe\xba\xfe\xca'}


def is_macho(p):
    try:
        with open(p, 'rb') as f:
            return f.read(4) in MH_MAGICS
    except OSError:
        return False


def load_commands(p):
    """(links, rpaths): links are (kind, name) for LC_LOAD_DYLIB, LC_LOAD_WEAK_DYLIB, LC_REEXPORT_DYLIB,
    LC_LOAD_UPWARD_DYLIB."""
    out = subprocess.run(['otool', '-arch', 'arm64e', '-l', str(p)], capture_output=True, text=True).stdout
    if 'cmd LC_' not in out:
        out = subprocess.run(['otool', '-l', str(p)], capture_output=True, text=True).stdout
    links, rpaths, cmd = [], [], None
    for line in out.splitlines():
        line = line.strip()
        m = re.match(r'cmd (LC_\w+)', line)
        if m:
            cmd = m.group(1)
            continue
        m = re.match(r'(name|path) (\S+) \(offset', line)
        if m and cmd in ('LC_LOAD_DYLIB', 'LC_LOAD_WEAK_DYLIB', 'LC_REEXPORT_DYLIB', 'LC_LOAD_UPWARD_DYLIB'):
            links.append(('weak' if cmd == 'LC_LOAD_WEAK_DYLIB' else 'strong', m.group(2)))
        elif m and cmd == 'LC_RPATH':
            rpaths.append(m.group(2))
    return links, rpaths


def job_services(cache_path):
    """{service: (job file, program)} of a launchd job cache (System/Library/xpc/launchd.plist)."""
    out = {}
    for job, spec in plistlib.loads(Path(cache_path).read_bytes()).get('LaunchDaemons', {}).items():
        program = spec.get('Program') or (spec.get('ProgramArguments') or [None])[0]
        for name in spec.get('MachServices', {}):
            out[name] = (job, program)
    return out


def services(a, rootfs, on_volume, programs):
    """--jobs: the Mach services the programs look up (their sandbox's mach-lookup exceptions, and names of the
    firmware's services in their text) against the jobs of the volume's job cache: a service of a job the volume left
    out, or of a job whose program is not on the volume, is not there; launchd answers the lookup with nothing."""
    ours = job_services(a.jobs)
    theirs = job_services(rootfs / 'System/Library/xpc/launchd.plist')
    wanted = {}                                    # service -> (how found, by which program)
    for path in programs:
        src = rootfs / path.lstrip('/')
        ent = subprocess.run(['codesign', '-d', '--entitlements', '-', '--xml', str(src)], capture_output=True).stdout
        try:
            ent = plistlib.loads(ent) if ent else {}
        except Exception:
            ent = {}
        for key in ('com.apple.security.exception.mach-lookup.global-name',
                    'com.apple.security.temporary-exception.mach-lookup.global-name'):
            for name in ent.get(key, []):
                wanted.setdefault(name, ('entitlement', path))
        text = src.read_bytes()
        for m in set(re.findall(rb'com\.apple\.[\w.\-]+', text)):
            name = m.decode()
            if name in theirs:
                wanted.setdefault(name, ('text', path))
    rows = {'ok': [], 'job left out': [], 'program not on the volume': [], 'no job (registered at run time, or none)': []}
    for name, (how, by) in sorted(wanted.items()):
        if name in ours:
            program = ours[name][1]
            if program and not on_volume(program):
                rows['program not on the volume'].append((name, how, by, ours[name][0]))
            else:
                rows['ok'].append((name, how, by, ours[name][0]))
        elif name in theirs:
            rows['job left out'].append((name, how, by, theirs[name][0]))
        else:
            rows['no job (registered at run time, or none)'].append((name, how, by, ''))
    print(f'services looked up: {len(wanted)}')
    for title, row in rows.items():
        print(f'services, {title}: {len(row)}')
        if title != 'ok':
            for name, how, by, job in row:
                print(f'  {name}  [{how}, {os.path.basename(by)}]  {job}')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--rootfs', required=True)
    ap.add_argument('--tree', required=True)
    ap.add_argument('--cache-list', required=True)
    ap.add_argument('--have', default='')
    ap.add_argument('--jobs', help='the volume\'s launchd job cache (build-metal.py\'s --launchd): the services too')
    ap.add_argument('paths', nargs='+')
    a = ap.parse_args()
    rootfs, tree = Path(a.rootfs), Path(a.tree)
    cache = {m.group(1) for m in re.finditer(r'\s(/\S+)$', Path(a.cache_list).read_text(), re.M)}
    have = ['/' + h.strip('/') for h in a.have.split(',') if h]

    def on_volume(path):
        return any(path == h or path.startswith(h + '/') for h in have) or os.path.lexists(tree / path.lstrip('/'))

    def resolve(name, loader, exe, rpaths):
        """The install name as paths to try (more than one for @rpath)."""
        if name.startswith('@executable_path/'):
            return [os.path.normpath(os.path.dirname(exe) + name[16:])]
        if name.startswith('@loader_path/'):
            return [os.path.normpath(os.path.dirname(loader) + name[12:])]
        if name.startswith('@rpath/'):
            tries = []
            for r in rpaths:
                r = r.replace('@executable_path', os.path.dirname(exe)).replace('@loader_path', os.path.dirname(loader))
                tries.append(os.path.normpath(r + '/' + name[7:]))
            return tries or [name]                 # (no search path: reported under its own name)
        return [name]

    missing, weak_missing, followed, seen = {}, {}, set(), set()

    def visit(path, exe, inherited, chain):
        if path in seen:
            return
        seen.add(path)
        src = rootfs / path.lstrip('/')
        if not is_macho(src):
            return
        links, rpaths = load_commands(src)
        rpaths = rpaths + inherited
        for kind, name in links:
            tries = resolve(name, path, exe, rpaths)
            hit = next((t for t in tries if t in cache), None)
            if hit:
                continue
            hit = next((t for t in tries if on_volume(t)), None)
            if hit:
                followed.add(hit)
                visit(hit, exe, rpaths, chain + [path])
                continue
            fw = next((t for t in tries if (rootfs / t.lstrip('/')).exists()), None)
            book = weak_missing if kind == 'weak' else missing
            book.setdefault(fw or tries[0], (fw is not None, chain + [path]))
            if fw and kind != 'weak':          # what it links is needed too, once it is put back
                visit(fw, exe, rpaths, chain + [path])

    for p in a.paths:
        top = rootfs / p.lstrip('/')
        files = [top] if top.is_file() else sorted(f for f in top.rglob('*') if f.is_file() and not f.is_symlink())
        for f in files:
            if is_macho(f):
                rel = '/' + str(f.relative_to(rootfs))
                visit(rel, rel, [], [])

    if a.jobs:
        services(a, rootfs, on_volume, sorted(seen))
    for title, book in (('missing (a program that links one does not start)', missing),
                        ('missing, weak (the program starts; the feature is not there)', weak_missing)):
        print(f'{title}: {len(book)}')
        for name, (in_fw, chain) in sorted(book.items()):
            print(f'  {name}  [{"in firmware" if in_fw else "NOT in firmware"}]  needed by {chain[-1]}')
    print(f'followed outside the cache: {len(followed)}')
    for f in sorted(followed):
        print(f'  {f}')
    return 1 if missing else 0


if __name__ == '__main__':
    sys.exit(main())
