"""The /var volume of a system-metal-var.apfs boot (build-metal.py --var) and the payload that carries it.

The volume is data-seeded-192.apfs's (data-tree and data-seeded.manifest, 192 MB of slack) with /private/var/hakios in it:
HakiosMetal, the plug-in's binary (components/metal/plugin/out/guest-plugin, built by tools/guest-metal.sh), and
metal-cache-seed/, the stage cache's seed (metal-cache-seed/ here, from metal-cache-from-log.py). The system volume's
/System/Library/Extensions/HakiosMetal.bundle/HakiosMetal and /hakios/share/hakios-metal-cache are links to them.

The payload is BASE's kernel and command line with this volume as its ramdisk: the volume's bytes up to its last block
that is not zeros (the kernel's md0 is rdsize long, zeros past the bytes the payload carries).

    build-var.py BASE OUT [--cmdline TEXT]     e.g. build-var.py metal-payload-r12.bin metal-payload-v1.bin
"""
from pathlib import Path
import argparse, os, stat, struct, sys, time
repo = Path(__file__).resolve().parents[2]
# the build's folder: its inputs (selected-name, the job caches, omitted-jobs, data-tree, the seeds) and its outputs;
# HEADLESS=DIR for another. Its mkapfs.py is used, not tools/apfs's: it recompresses a compressed file's data when
# it is written instead of keeping it in a spool file (the system volume has 4.5 GB of them)
d = Path(os.environ.get('HEADLESS', repo / 'build/visionos27/original-path/headless')).resolve()
sys.path.insert(0, str(d))
import mkapfs
plugin = repo / 'components/metal/plugin/out/guest-plugin/HakiosMetal.bundle/HakiosMetal'
BLOCK = 4096


def items(path):
    """A payload's items: (name, bytes) in order (mkpayload.py's format: <II magic, size; <16sII name, size, 0; data
    padded to 16)."""
    b = Path(path).read_bytes()
    magic, _ = struct.unpack_from('<II', b, 0)
    o, out = 8, []
    while o + 24 <= len(b):
        name, size, _ = struct.unpack_from('<16sII', b, o)
        name = name.rstrip(b'\0')
        if not name:
            break
        out.append((name.decode(), b[o + 24:o + 24 + size]))
        o += 24 + (size + 15) // 16 * 16
    return magic, out


def pack(magic, its):
    body = b''
    for name, data in its:
        body += struct.pack('<16sII', name.encode(), len(data), 0) + data + b'\0' * (-len(data) % 16)
    body += b'\0' * 24
    return struct.pack('<II', magic, len(body)) + body


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('base')
    ap.add_argument('out')
    ap.add_argument('--cmdline', help='the command line instead of BASE\'s')
    ap.add_argument('--kernel', help='a kernel instead of BASE\'s (kernel/build.sh\'s mach.development.bcm2837)')
    ap.add_argument('--seed', default='metal-cache-seed', help='the stage cache\'s seed directory (default metal-cache-seed)')
    ap.add_argument('--hakios-file', action='append', default=[], metavar='PATH',
                    help='a file put in /private/var/hakios under its own name (repeatable): for example a program '
                    'the boot-arg exec_swap=NAME:/private/var/hakios/NAME runs in place of the system image\'s')
    ap.add_argument('--identity', help='an identity blob (arch/arm64/boot/mkidentity.py --blob) for the payload\'s '
                    '"identity" entry, which wins over the loader\'s own: the Vision Pro\'s, from '
                    'build/visionos27/firmware/DeviceTree.bin, makes MobileGestalt answer a RealityDevice')
    args = ap.parse_args()
    t0 = time.time()

    seed = d / args.seed
    stages = sorted(seed.glob('*.stage')) if seed.is_dir() else []
    read = mkapfs.read_tree

    def tree(path, name_in=''):
        root = read(path, name_in)
        if not name_in:
            h = root.children.setdefault('hakios', mkapfs.Node('hakios', stat.S_IFDIR | 0o755))
            h.children['HakiosMetal'] = mkapfs.Node('HakiosMetal', stat.S_IFREG | 0o755, source=str(plugin))
            c = h.children.setdefault('metal-cache-seed', mkapfs.Node('metal-cache-seed', stat.S_IFDIR | 0o755))
            for s in stages:
                c.children[s.name] = mkapfs.Node(s.name, stat.S_IFREG | 0o644, source=str(s))
            for extra in args.hakios_file:
                p = Path(extra).resolve()
                h.children[p.name] = mkapfs.Node(p.name, stat.S_IFREG | 0o755, source=str(p))
        return root

    volume = d / 'data-var.apfs'
    mkapfs.read_tree = tree
    sys.argv = ['mkapfs', '-o', str(volume), '--slack', '49152', 'Data=' + str(d / 'data-tree') + ',manifest=' + str(d / 'data-seeded.manifest')]
    mkapfs.main()
    mkapfs.read_tree = read

    data = volume.read_bytes()
    end = len(data)
    while end >= BLOCK and not any(data[end - BLOCK:end]):
        end -= BLOCK
    end = (end + (1 << 20) - 1) >> 20 << 20          # (whole MB, as the 2 MB head of data-seeded-192 was)
    magic, its = items(args.base)
    names = [n for n, _ in its]
    if 'ramdisk' not in names or 'rdsize' not in names:
        sys.exit(f'build-var.py: {args.base} has no ramdisk and rdsize to replace')
    new = []
    for name, value in its:
        if name == 'ramdisk':
            value = data[:end]
        elif name == 'rdsize':
            value = f'{len(data):x}'.encode() + b'\0'
        elif name == 'kernel' and args.kernel is not None:
            value = Path(args.kernel).read_bytes()
        elif name == 'cmdline' and args.cmdline is not None:
            value = args.cmdline.encode() + b'\0'
        if name == 'identity' and args.identity is not None:
            continue
        new.append((name, value))
    if args.identity is not None:
        new.append(('identity', Path(args.identity).read_bytes()))
    Path(args.out).write_bytes(pack(magic, new))
    print(f'build-var.py: {args.out}: /var of {len(data) >> 20} MB, {end >> 20} MB of it carried; the plug-in '
          f'({plugin.stat().st_size >> 20} MB) and {len(stages)} seed stages in /private/var/hakios; '
          f'{time.time() - t0:.0f} s', flush=True)


if __name__ == '__main__':
    main()
