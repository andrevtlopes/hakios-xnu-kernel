"""build.py's system volume with the Metal plug-in in it: /System/Library/Extensions/HakiosMetal.bundle (HakiosMetal and
Info.plist from components/metal/plugin/out/guest-plugin, built by tools/guest-metal.sh), and the firmware's Metal
libraries under /System that image-tree left out, where their folder is on the volume (RealityKit's CoreRE
default.metallib among them: backboardd's render server asserts on a nil URL without it). Out: system-metal.apfs.

--var: the plug-in's binary and the stage cache's seed are links into /private/var/hakios (HakiosMetal and
metal-cache-seed), the /var volume the boot payload carries, which build-var.py makes: a plug-in or a seed changed
is a new payload of tens of MB, not a new system volume of 4.5 GB. Out: system-metal-var.apfs."""
from pathlib import Path
import os, stat, sys
repo = Path(__file__).resolve().parents[2]
# the build's folder: its inputs (selected-name, the job caches, omitted-jobs, data-tree, the seeds) and its outputs;
# HEADLESS=DIR for another. Its mkapfs.py is used, not tools/apfs's: it recompresses a compressed file's data when
# it is written instead of keeping it in a spool file (the system volume has 4.5 GB of them)
d = Path(os.environ.get('HEADLESS', repo / 'build/visionos27/original-path/headless')).resolve()
sys.path.insert(0, str(d))
import mkapfs
v = d.parents[1]
bundle = repo / 'components/metal/plugin/out/guest-plugin/HakiosMetal.bundle'
if __name__ == '__main__':
    in_var = '--var' in sys.argv[1:]
    def option(flag, default):
        # --launchd NAME: the job cache in this folder instead of launchd.plist (launchd-trim.plist: trimmed-jobs taken
        # out, the daemons a frame needs none of); --out NAME: the volume's file name
        args = sys.argv[1:]
        return args[args.index(flag) + 1] if flag in args else default
    launchd = option('--launchd', 'launchd.plist')
    # --omitted NAME: the list of job files taken off the volume (default omitted-jobs)
    omitted = option('--omitted', 'omitted-jobs')
    out = option('--out', 'system-metal-var.apfs' if in_var else 'system-metal.apfs')
    # --apps NAME,NAME: these bundles of /Applications kept (e.g. RealityEnvironment.app,RealityLauncher.app: the job
    # cache's LaunchAngel com.apple.RealityEnvironment runs /Applications/RealityEnvironment.app/RealityEnvironment);
    # without it /Applications is left out whole
    apps = [a for a in option('--apps', '').split(',') if a]
    # --firmware PATH,PATH: these files taken from the firmware's rootfs, where image-tree has none (select-system.py
    # left out framework binaries over 4 MB until it kept them: SystemEnvironments, which RealityEnvironment links);
    # a folder is taken whole, in place of the one image-tree has (CVCalibration.framework/NominalBlob: image-trees
    # made before select-system.py kept it have none of its calibration tables)
    firmware = [p for p in option('--firmware', '').split(',') if p]
    read = mkapfs.read_tree
    name = (d / 'selected-name').read_text()
    def tree(path, name_in=''):
        root = read(path, name_in)
        if not name_in:
            applications = root.children.pop('Applications')
            if apps:
                missing = [a for a in apps if a not in applications.children]
                if missing:
                    sys.exit(f'build-metal.py: --apps: not in /Applications: {", ".join(missing)}')
                applications.children = {a: applications.children[a] for a in apps}
                root.children['Applications'] = applications
                print(f'build-metal.py: /Applications with {", ".join(apps)} only', flush=True)
            for rel in firmware:
                src = v / 'firmware' / 'rootfs' / rel
                if not src.is_file() and not src.is_dir():
                    sys.exit(f'build-metal.py: --firmware: no file or folder {src}')
                *dirs, leaf = Path(rel).parts
                node = root
                for part in dirs:
                    node = node.children.setdefault(part, mkapfs.Node(part, stat.S_IFDIR | 0o755))
                if src.is_dir():
                    node.children[leaf] = read(str(src), leaf)
                else:
                    node.children[leaf] = mkapfs.Node(leaf, stat.S_IFREG | 0o755, source=str(src))
                print(f'build-metal.py: {rel} from the firmware', flush=True)
            library = root.children['System'].children['Library']
            library.children['xpc'].children['launchd.plist'].source = str(d / launchd)
            for job in (d / omitted).read_text().splitlines():
                _, folder, filename = job.rsplit('/', 2)
                library.children[folder].children.pop(filename)
            sb = root.children['sbin'].children
            sb['launchd'].source = sb['launchd.darwin'].source
            sb['launchd'].mode = sb['launchd.darwin'].mode
            node = root
            rel = Path('System/Library/Caches/com.apple.dyld') / name
            for part in rel.parts: node = node.children[part]
            node.source = str(v / 'rootfs' / rel)
            b = mkapfs.Node('HakiosMetal.bundle', stat.S_IFDIR | 0o755)
            if in_var:
                b.children['HakiosMetal'] = mkapfs.Node('HakiosMetal', stat.S_IFLNK | 0o755, target=b'/private/var/hakios/HakiosMetal')
            else:
                b.children['HakiosMetal'] = mkapfs.Node('HakiosMetal', stat.S_IFREG | 0o755, source=str(bundle / 'HakiosMetal'))
            b.children['Info.plist'] = mkapfs.Node('Info.plist', stat.S_IFREG | 0o644, source=str(bundle / 'Info.plist'))
            library.children['Extensions'].children['HakiosMetal.bundle'] = b
            added = 0
            for path in sorted((v / 'rootfs').glob('System/**/*.metallib')):
                rel = path.relative_to(v / 'rootfs')
                node = root
                for part in rel.parts[:-1]:
                    node = node.children.get(part)
                    if node is None or node.source is not None or node.target is not None:
                        break
                else:
                    if rel.parts[-1] not in node.children:
                        node.children[rel.parts[-1]] = mkapfs.Node(rel.parts[-1], stat.S_IFREG | 0o644, source=str(path))
                        added += 1
            print(f'build-metal.py: {added} Metal libraries added from the firmware', flush=True)
            # the seed of the plug-in's stage cache (HM_CACHE_SEED: /hakios/share/hakios-metal-cache, read-only): the
            # stages an earlier boot compiled and wrote out on the console (boot-arg metal_cache_dump=1), as
            # components/metal/plugin/tools/metal-cache-from-log.py takes them out of its log into metal-cache-seed/
            seed = d / 'metal-cache-seed'
            stages = sorted(seed.glob('*.stage')) if seed.is_dir() and not in_var else []
            if in_var:
                hakios = root.children.setdefault('hakios', mkapfs.Node('hakios', stat.S_IFDIR | 0o755))
                share = hakios.children.setdefault('share', mkapfs.Node('share', stat.S_IFDIR | 0o755))
                share.children['hakios-metal-cache'] = mkapfs.Node('hakios-metal-cache', stat.S_IFLNK | 0o755,
                                                                   target=b'/private/var/hakios/metal-cache-seed')
                print('build-metal.py: the plug-in and the seed are links into /private/var/hakios (build-var.py)', flush=True)
            elif stages:
                hakios = root.children.setdefault('hakios', mkapfs.Node('hakios', stat.S_IFDIR | 0o755))
                share = hakios.children.setdefault('share', mkapfs.Node('share', stat.S_IFDIR | 0o755))
                cache = share.children.setdefault('hakios-metal-cache', mkapfs.Node('hakios-metal-cache', stat.S_IFDIR | 0o755))
                for s in stages:
                    cache.children[s.name] = mkapfs.Node(s.name, stat.S_IFREG | 0o644, source=str(s))
            if not in_var:
                print(f'build-metal.py: {len(stages)} compiled stages as the seed of the stage cache', flush=True)
        return root
    mkapfs.read_tree = tree
    sys.argv = ['mkapfs', '-z', '-o', str(d / out), 'System=' + str(v / 'image-tree')]
    mkapfs.main()
