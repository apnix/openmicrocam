#!/usr/bin/env python3
"""The release set of OpenMicroCam 1.0 (the camera's writer: crates/omc-flash); the sets of a capture and the rescue
card's files for install.py.

usage: release.py set OUT [--release R] [--candidate] [--owner DIR]
  set   OUT emptied, then the set: kernel.img (KERNEL), rootfs.img, miservice.img (SquashFS, xz), customer.img (the
        whole /customer, JFFS2: the release R in rel/R-1 with `current` and, unless --candidate, `proven` naming it,
        the owner's files of DIR beside it), release/ (the release's files), trigger.bin (the card's script),
        RESCUE.IMG, and the manifest naming each with its length and sha256, what the writer's gate compares the
        flash with, and U-Boot's environment it requires. Each image is checked against its region, the release's
        programs against the root's libraries, the vendor paths our parts open against /config; the sizes printed.
The rescue card's files: install.py rescue --card.
The kernel images come from kernel/build.sh DIR release and DIR rescue; the modules, busybox and glibc from the
same DIR; microcamd and the menu from target/armv7-unknown-linux-gnueabihf/release, omc-flash from
target/armv7-unknown-linux-musleabihf/release.
"""
import hashlib, os, shutil, struct, subprocess, sys, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, 'tools'))
sys.path.insert(0, os.path.join(REPO, 'kernel'))

# the flash's regions the writer writes, offset and size (MXPT), and the erase block
REGIONS = {'KERNEL': (0x70000, 0x210000), 'rootfs': (0x280000, 0x200000), 'miservice': (0x480000, 0x400000),
           'customer': (0x880000, 0x610000)}
BLOCK = 0x10000
# what the writer's gate holds the flash to (the bytes nothing writes, U-Boot's environment) is omc-flash's own
# (crates/omc-flash/src/gate.rs), not the set's
TRIGGERS = ['H161X.bin', 'SigmastarUpgrade.bin']
# the camera's writer, as the builder builds it (docs/INSTALL.md); its sources: the crate's own
FLASHER = os.path.join(REPO, 'target', 'armv7-unknown-linux-musleabihf', 'release', 'omc-flash')
FLASHER_BUILD = 'cargo zigbuild --release -p omc-flash --target armv7-unknown-linux-musleabihf'


def check_flasher():
    """omc-flash as its sources are now: a binary missing or older than any of them is refused, never built here."""
    crate = os.path.join(REPO, 'crates', 'omc-flash')
    sources = [os.path.join(crate, 'Cargo.toml')] + [os.path.join(d, f) for d, _, fs in os.walk(os.path.join(crate, 'src'))
                                                     for f in fs]
    if not os.path.exists(FLASHER):
        sys.exit(f'{os.path.relpath(FLASHER, REPO)} is not built: {FLASHER_BUILD}')
    newer = [s for s in sources if os.path.getmtime(s) > os.path.getmtime(FLASHER)]
    if newer:
        sys.exit(f'{os.path.relpath(FLASHER, REPO)} is older than {os.path.relpath(newer[0], REPO)}: build it again: '
                 f'{FLASHER_BUILD}')
OWNER_FILES = ['config.toml', 'settings.json', 'shadow']
JFFS2_RESERVE = 5 * BLOCK  # [I] the blocks JFFS2 keeps free for its garbage collection on a 97-block NOR partition


def sha(data):
    return hashlib.sha256(data).hexdigest()


def pad(data, region):
    size = REGIONS[region][1]
    if len(data) > size:
        sys.exit(f'release: the {region} image has {len(data)} bytes, the region {size}')
    return data + b'\xff' * (size - len(data))


def jffs2(tree, region='customer'):
    """The JFFS2 image of the directory, little endian, 64 KiB erase, padded to the region."""
    out = tree.rstrip('/') + '.jffs2'
    subprocess.run(['mkfs.jffs2', '-l', '-e', str(BLOCK), f'--pad={REGIONS[region][1]}', '-d', tree, '-o', out,
                    '--squash-uids'], check=True)
    data = open(out, 'rb').read()
    os.unlink(out)
    return pad(data, region)


def tree_files(top):
    """(path, mode, bytes) of every file under top, sorted."""
    out = []
    for d, dirs, files in os.walk(top):
        dirs.sort()
        for f in sorted(files):
            p = os.path.join(d, f)
            out.append((os.path.relpath(p, top), os.stat(p).st_mode & 0o7777, open(p, 'rb').read()))
    return out


def customer_tree(at, release, files, proven, owner):
    """/customer of the 1.0 layout: rel/R-1/ with the release's files and its manifest, `current` (and `proven`)
    naming it, the owner's files beside."""
    d = os.path.join(at, 'rel', f'{release}-1')
    os.makedirs(d)
    for path, mode, data in files:
        os.makedirs(os.path.dirname(os.path.join(d, path)), exist_ok=True)
        with open(os.path.join(d, path), 'wb') as f:
            f.write(data)
        os.chmod(os.path.join(d, path), mode)
    with open(os.path.join(d, 'MANIFEST'), 'w') as f:
        f.write(release_manifest(release, files))
    os.symlink(f'rel/{release}-1', os.path.join(at, 'current'))
    if proven:
        os.symlink(f'rel/{release}-1', os.path.join(at, 'proven'))
    for name, data in owner:
        with open(os.path.join(at, name), 'wb') as f:
            f.write(data)
        # the writer's modes for the owner's files (crates/omc-flash/src/customer.rs put_owner_files)
        os.chmod(os.path.join(at, name), 0o600 if name == 'shadow' else 0o644)


def release_manifest(release, files):
    return f'omc-release 1\nrelease {release}\n' + ''.join(
        f'file {p} {m:o} {len(d)} {sha(d)}\n' for p, m, d in files)


def write_set(out, set_id, images, release=None, files=(), proven=True, trigger=None, rescue=None, write=None):
    """The set in OUT: images {region: bytes}, the release's files [(path, mode, bytes)], the manifest; `write` the
    regions the job may change (None: the four), always written: the writer refuses a manifest without the line."""
    check_rescue(rescue, trigger)
    os.makedirs(out, exist_ok=True)
    lines = ['omc-set 1', f'id {set_id}', f'form {"release" if release else "whole"}']
    for region, data in images.items():
        name = f'{region}.img'
        open(os.path.join(out, name), 'wb').write(data)
        lines.append(f'image {region} {name} {len(data)} {sha(data)}')
    if release:
        lines.append(f'release {release} {"proven" if proven else "candidate"}')
        for path, mode, data in files:
            p = os.path.join(out, 'release', path)
            os.makedirs(os.path.dirname(p), exist_ok=True)
            open(p, 'wb').write(data)
            lines.append(f'file {path} {mode:o} {len(data)} {sha(data)}')
    for kind, name, data in (('trigger', 'trigger.bin', trigger), ('rescue', 'RESCUE.IMG', rescue)):
        if data is not None:
            if kind == 'trigger':
                open(os.path.join(out, name), 'wb').write(data)
            lines.append(f'{kind} {name} {len(data)} {sha(data)}')
    lines.append(' '.join(['write'] + list(REGIONS if write is None else write)))
    with open(os.path.join(out, 'manifest'), 'w') as f:
        f.write('\n'.join(lines) + '\n')


def card_files(out, set_dir, rescue, trigger):
    """The card's root: RESCUE.IMG, SET/, the two trigger files."""
    shutil.rmtree(out, ignore_errors=True)
    shutil.copytree(set_dir, os.path.join(out, 'SET'))
    open(os.path.join(out, 'RESCUE.IMG'), 'wb').write(rescue)
    for t in TRIGGERS:
        open(os.path.join(out, t), 'wb').write(trigger)


def regions_of(prefix):
    """The four regions of a flash read from 0 (a capture, a dump)."""
    return {r: prefix[a:a + n] for r, (a, n) in REGIONS.items()}


def capture_set(out, images, rescue, set_id, write=None):
    """The whole set of the four regions as a camera had them (its capture, a fresh read, a dump), the rescue image
    and its trigger beside them."""
    shutil.rmtree(out, ignore_errors=True)
    trigger, _ = rescue_script(len(rescue))
    write_set(out, set_id, images, trigger=trigger, rescue=rescue, write=write)
    open(os.path.join(out, 'RESCUE.IMG'), 'wb').write(rescue)


# --------------------------------------------------------------------------------------- the release set's build
TARGET = os.path.join(REPO, 'target', 'armv7-unknown-linux-gnueabihf', 'release')
EPOCH = 1764806400  # every file's time in the images, so the same inputs give the same bytes
KV = '7.3.6'
# the libraries microcamd opens at run time, not named in its ELF (crates/microcamd/src/main.rs)
DLOPEN = ['libm.so.6', 'librt.so.1', 'libpthread.so.0', 'libdl.so.2']
# the vendor's files in /config our parts open by their vendor path
VENDOR = ['config_tool', 'mmap.ini', 'config.ini', 'fbdev.ini', 'venc_fw/chagall.bin', 'iqfile', 'dla/ipu_firmware.bin']
X = None  # the cross toolchain's prefix


def run(*cmd, **kw):
    return subprocess.run(cmd, check=True, capture_output=True, text=True, **kw).stdout


def busybox_links(build):
    """(path, applet) of every busybox applet, from the build's applet table: its names, then a nibble per applet
    naming its directory (/, /bin, /sbin, /usr/bin, /usr/sbin)."""
    t = open(os.path.join(build, 'obj-busybox', 'include', 'applet_tables.h')).read()
    names_part = t.split('applet_names[] ALIGN1 = ""')[1].split(';')[0]
    names = [n for n in (x.strip().strip('"') for x in names_part.split('"\\0"')) if n]
    names = [l.strip()[1:-1] for l in names_part.strip().splitlines() if l.strip().startswith('"')]
    names = [n[:-len('" "\\0')] if n.endswith('" "\\0') else n for n in names]
    loc_part = t.split('applet_install_loc[] ALIGN1 = {')[1].split('}')[0]
    locs = []
    for byte in (int(x, 16) for x in loc_part.replace('\n', '').split(',') if x.strip()):
        locs += [byte & 0xF, byte >> 4]
    dirs = ['', 'bin', 'sbin', 'usr/bin', 'usr/sbin']
    return [(os.path.join(dirs[locs[i]], n), n) for i, n in enumerate(names)]


def stamp(top):
    for d, dirs, files in os.walk(top):
        for n in dirs + files:
            os.utime(os.path.join(d, n), (EPOCH, EPOCH), follow_symlinks=False)
    os.utime(top, (EPOCH, EPOCH))


def squashfs(tree, region):
    stamp(tree)
    out = tree + '.sqfs'
    run('mksquashfs', tree, out, '-noappend', '-comp', 'xz', '-all-root', '-no-xattrs', '-mkfs-time', str(EPOCH),
        '-all-time', str(EPOCH), '-quiet')
    data = open(out, 'rb').read()
    os.unlink(out)
    return data, pad(data, region)


def lib_into(src_lib, name, dst_lib):
    """The library under the name the programs ask for, as the toolchain links it (a link to its file)."""
    p = os.path.join(src_lib, name)
    if os.path.islink(p):
        t = os.readlink(p)
        os.symlink(t, os.path.join(dst_lib, name))
        lib_into(src_lib, t, dst_lib)
    elif not os.path.exists(os.path.join(dst_lib, name)):
        shutil.copy(p, os.path.join(dst_lib, name))
        if name.startswith('libgcc_s'):
            run(X + 'strip', os.path.join(dst_lib, name))


def elf_needs(path):
    out = run(X + 'readelf', '-l', '-d', path)
    interp = [l.split(': ')[1].rstrip(']') for l in out.splitlines() if 'Requesting program interpreter' in l]
    needed = [l.split('[')[1].rstrip(']') for l in out.splitlines() if '(NEEDED)' in l]
    rpath = [l.split('[')[1].rstrip(']') for l in out.splitlines() if '(RUNPATH)' in l or '(RPATH)' in l]
    return interp, needed, rpath


def is_elf(path):
    return os.path.isfile(path) and not os.path.islink(path) and open(path, 'rb').read(4) == b'\x7fELF'


def rootfs_tree(at, build):
    ro = os.path.join(build, 'rootfs-out')
    for d in ('bin', 'sbin', 'usr/bin', 'usr/sbin', 'lib', 'etc/init.d', 'proc', 'sys', 'dev', 'tmp', 'var', 'config',
              'customer', 'mnt', 'root'):
        os.makedirs(os.path.join(at, d), exist_ok=True)
    shutil.copy(os.path.join(ro, 'bin', 'busybox'), os.path.join(at, 'bin', 'busybox'))
    for path, _ in busybox_links(build):
        if path != 'bin/busybox':
            os.symlink(os.path.relpath('/bin/busybox', '/' + os.path.dirname(path)), os.path.join(at, path))
    # splash (camera/tools/splash.c), which rcS starts first, on the root's glibc only
    run(X + 'gcc', '-O2', '-s', '-o', os.path.join(at, 'bin', 'splash'), os.path.join(REPO, 'camera', 'tools', 'splash.c'))
    shutil.copy(os.path.join(REPO, 'rootfs', 'rcS'), os.path.join(at, 'etc', 'init.d', 'rcS'))
    shutil.copy(os.path.join(REPO, 'rootfs', 'ours.sh'), os.path.join(at, 'etc', 'init.d', 'ours.sh'))
    os.chmod(os.path.join(at, 'etc', 'init.d', 'rcS'), 0o755)
    etc = {'inittab': '::sysinit:/etc/init.d/rcS\n::respawn:-/bin/sh\n::ctrlaltdel:/sbin/reboot\n',
           'passwd': 'root:x:0:0:root:/root:/bin/sh\n', 'group': 'root:x:0:\n', 'hostname': 'openmicrocam\n'}
    for n, t in etc.items():
        open(os.path.join(at, 'etc', n), 'w').write(t)
    os.symlink('/customer/shadow', os.path.join(at, 'etc', 'shadow'))
    # busybox's rmmod and modprobe work in /lib/modules/<kernel>: the modules are /config's
    os.symlink('/config/modules', os.path.join(at, 'lib', 'modules'))
    return ro


def miservice_tree(at, build, stock):
    mods = os.path.join(build, 'obj-linux-7.3.6', 'modroot', 'lib', 'modules', KV)
    shutil.copytree(mods, os.path.join(at, 'modules', KV), symlinks=True, ignore=shutil.ignore_patterns('build', 'source'))
    os.makedirs(os.path.join(at, 'lib'))
    for p in sorted(glob('libs/*/lib*.so')):
        shutil.copy(p, os.path.join(at, 'lib'))
    for v in VENDOR:
        src, dst = os.path.join(stock, v), os.path.join(at, v)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        if os.path.isdir(src):
            shutil.copytree(src, dst, symlinks=True)
        elif os.path.exists(src):
            shutil.copy(src, dst)


def glob(pattern):
    import glob as g
    return g.glob(os.path.join(REPO, pattern))


def release_tree(microcamd, menu):
    """[(path, mode, bytes)] of the release: microcamd and the menu (xz), the IQ file, policy.toml."""
    def xz(p):
        return subprocess.run(['xz', '-9e', '-c', '--check=crc32', p], check=True, capture_output=True).stdout
    iq = subprocess.run([sys.executable, os.path.join(REPO, 'camera/iq/iq-api-bin.py'),
                         os.path.join(REPO, 'camera/iq/gc8613.iqapi'), '/dev/stdout'], check=True, capture_output=True).stdout
    return [('microcamd.xz', 0o644, xz(microcamd)), ('microcam-menu.xz', 0o644, xz(menu)),
            ('iq_file_gc8613.bin', 0o644, iq),
            ('policy.toml', 0o644, open(os.path.join(REPO, 'camera', 'policy.toml'), 'rb').read())]


# where the 1.0 layout keeps what microcamd's [paths] name: the running release's policy.toml and IQ file, the owner's
# settings beside the owner's config.toml
LAYOUT = {'tables': '/customer/current', 'iq_bin': '/customer/current/iq_file_gc8613.bin',
          'settings': '/customer/settings.json'}


def layout_config(data):
    """The owner's config.toml with its [paths] keys of the 1.0 layout, set in place or added; the rest as it is."""
    out, section, done = [], None, set()
    lines = data.decode().splitlines()
    for line in lines + ['[end]']:
        head = line.strip()
        if head.startswith('[') and section == 'paths':
            out += [f'{k} = "{v}"' for k, v in LAYOUT.items() if k not in done]
            done.update(LAYOUT)
        if head.startswith('['):
            section = head.strip('[]').strip()
        key = head.lstrip('#').split('=')[0].strip() if '=' in head else None
        if section == 'paths' and key in LAYOUT and key not in done:
            out.append(f'{key} = "{LAYOUT[key]}"')
            done.add(key)
            continue
        if line != '[end]':
            out.append(line)
    if len(done) < len(LAYOUT):
        out += ['', '[paths]'] + [f'{k} = "{v}"' for k, v in LAYOUT.items()]
    return ('\n'.join(out) + '\n').encode()


def owner_files(owner_dir, stock):
    """The owner's files of owner_dir; without its config.toml the repository's, without its shadow the stock root's
    login (the root's /etc/shadow is a link to /customer/shadow)."""
    files = [(n, open(os.path.join(owner_dir, n), 'rb').read()) for n in OWNER_FILES
             if owner_dir and os.path.exists(os.path.join(owner_dir, n))]
    if not any(n == 'config.toml' for n, _ in files):
        files.insert(0, ('config.toml', open(os.path.join(REPO, 'camera', 'config.toml'), 'rb').read()))
    if not any(n == 'shadow' for n, _ in files):
        files.append(('shadow', open(os.path.join(os.path.dirname(stock), 'rootfs', 'etc', 'shadow'), 'rb').read()))
    files = [(n, layout_config(d) if n == 'config.toml' else d) for n, d in files]
    import tomllib
    cfg = tomllib.loads(dict(files)['config.toml'].decode())
    if not cfg.get('watchdog', {}).get('device'):
        sys.exit('release: the owner\'s config.toml has no [watchdog] device: the camera would run unwatched')
    return files


def check_rescue(rescue, trigger):
    """The card's contract, checked on the laptop: the uImage's magic, its header CRC, ih_size + 64 = the file's
    length, the payload's CRC, the load span below U-Boot's arena, and the trigger the script for that length."""
    if rescue is None or trigger is None:
        sys.exit('release: a set carries the rescue image and its trigger')
    f = struct.unpack('>7I', rescue[:28]) if len(rescue) >= 64 else None
    if not f or f[0] != 0x27051956 or zlib.crc32(rescue[:4] + bytes(4) + rescue[8:64]) != f[1] \
            or f[3] + 64 != len(rescue) or zlib.crc32(rescue[64:]) != f[6]:
        sys.exit('release: the rescue image is not a whole uImage (magic, header CRC, length, payload CRC)')
    if rescue_script(len(rescue))[0] != trigger:
        sys.exit('release: the trigger is not the script for this rescue image')


def rescue_script(image_len):
    """The trigger: the watchdog armed for the load, the load span cleared, the image loaded and booted; bootm back
    (no file, a bad CRC): the watchdog stopped, U-Boot boots the flash."""
    import trial
    import install
    words = (image_len + 3) // 4
    if trial.LOAD + 4 * words > trial.UBOOT_FREE_END:
        sys.exit(f'release: the rescue image ({image_len} B) would reach U-Boot\'s memory at {trial.UBOOT_FREE_END:#x}')
    lines = trial.watchdog_arm(60) + [f'mw.l {trial.LOAD:#x} 0x0 {words:#x}',
                                      f'fatload mmc 0 {trial.LOAD:#x} RESCUE.IMG {image_len:#x}',
                                      f'bootm {trial.LOAD:#x}'] + trial.watchdog_stop()
    return install.card_script(lines), trial.LOAD + 4 * words


def build_set(out, a):
    global X
    build = a.build
    X = os.path.join(build, 'toolchain-9.1.0', 'bin', 'arm-linux-gnueabihf-')
    shutil.rmtree(out, ignore_errors=True)
    tmp = out + '.work'
    shutil.rmtree(tmp, ignore_errors=True)
    os.makedirs(tmp)
    sizes, problems = [], []
    kimg = open(os.path.join(build, 'kernel-out', 'release.img'), 'rb').read()
    # the rescue image carries the writer: the writer as its sources are now, the image built after it
    check_flasher()
    if os.path.getmtime(os.path.join(build, 'kernel-out', 'rescue.img')) < os.path.getmtime(FLASHER):
        sys.exit(f'release: {build}/kernel-out/rescue.img is older than omc-flash: build it again: '
                 f'kernel/build.sh {build} rescue')
    rimg = open(os.path.join(build, 'kernel-out', 'rescue.img'), 'rb').read()
    # the images
    root = os.path.join(tmp, 'rootfs')
    ro = rootfs_tree(root, build)
    mis = os.path.join(tmp, 'miservice')
    miservice_tree(mis, build, a.stock)
    files = release_tree(a.microcamd, a.menu)
    owner = owner_files(a.owner, a.stock)
    # the libraries every ELF of the root, of /config and of the release asks for, from the toolchain's
    progs = [os.path.join(root, 'bin', 'busybox'), os.path.join(root, 'bin', 'splash'), a.microcamd, a.menu]
    # every file of /config but its modules: our libraries and the vendor's programs (config_tool needs libgcc_s)
    progs += sorted(os.path.join(d, n) for d, _, ns in os.walk(mis) if '/modules' not in d for n in ns)
    for name in ['ld-linux-armhf.so.3'] + DLOPEN:
        lib_into(os.path.join(ro, 'lib'), name, os.path.join(root, 'lib'))
    tc_lib = os.path.join(build, 'toolchain-9.1.0', 'arm-linux-gnueabihf', 'lib')
    for _ in range(3):
        for p in progs + [os.path.join(root, 'lib', n) for n in os.listdir(os.path.join(root, 'lib'))]:
            if not is_elf(p):
                continue
            _, needed, rpath = elf_needs(p)
            for n in needed:
                if any(os.path.exists(os.path.join(mis, 'lib', n)) for r in rpath if r == '/config/lib'):
                    continue
                if not os.path.lexists(os.path.join(root, 'lib', n)):
                    src = os.path.join(ro, 'lib') if os.path.lexists(os.path.join(ro, 'lib', n)) else tc_lib
                    if os.path.lexists(os.path.join(src, n)):
                        lib_into(src, n, os.path.join(root, 'lib'))
    rootfs_raw, rootfs_img = squashfs(root, 'rootfs')
    mis_raw, mis_img = squashfs(mis, 'miservice')
    ctree = os.path.join(tmp, 'customer')
    customer_tree(ctree, a.release, files, not a.candidate, owner)
    stamp(ctree)
    customer_img = jffs2(ctree)
    trigger, rescue_end = rescue_script(len(rimg))
    images = {'KERNEL': pad(kimg, 'KERNEL'), 'rootfs': rootfs_img, 'miservice': mis_img, 'customer': customer_img}
    write_set(out, f'{a.release}', images, release=a.release, files=files, proven=not a.candidate,
              trigger=trigger, rescue=rimg)
    open(os.path.join(out, 'RESCUE.IMG'), 'wb').write(rimg)
    # --- the checks of the set before it is written
    def used(raw, region):
        sizes.append((region, len(raw), REGIONS[region][1]))
    used(kimg, 'KERNEL'); used(rootfs_raw, 'rootfs'); used(mis_raw, 'miservice')
    # two releases and the owner's files with JFFS2's reserve
    two = os.path.join(tmp, 'two')
    customer_tree(two, a.release, files, True, owner)
    shutil.copytree(os.path.join(two, 'rel', f'{a.release}-1'), os.path.join(two, 'rel', f'{a.release}-2'))
    stamp(two)
    run('mkfs.jffs2', '-l', '-e', str(BLOCK), '-d', two, '-o', two + '.jffs2', '--squash-uids')
    two_len = -(-os.path.getsize(two + '.jffs2') // BLOCK) * BLOCK
    sizes.append(('customer: two releases + owner + reserve', two_len + JFFS2_RESERVE, REGIONS['customer'][1]))
    sizes.append(('rescue span 0x22000000…', rescue_end - 0x22000000, __import__('trial').UBOOT_FREE_END - 0x22000000))
    for what, n, room in sizes:
        print(f'  {what:44} {n:>9} of {room:>9} B, {room - n:>8} free')
        if n > room:
            problems.append(f'{what} does not fit')
    # every ELF finds its interpreter and libraries
    lib_dirs = {'/lib': os.path.join(root, 'lib'), '/config/lib': os.path.join(mis, 'lib')}
    for p in progs:
        if not is_elf(p):
            continue
        interp, needed, rpath = elf_needs(p)
        for i in interp:
            if not os.path.lexists(root + i):
                problems.append(f'{os.path.basename(p)}: no interpreter {i}')
        for n in needed:
            if not any(os.path.lexists(os.path.join(lib_dirs[d], n)) for d in ['/lib'] + [r for r in rpath if r in lib_dirs]):
                problems.append(f'{os.path.basename(p)}: no {n}')
    for n in DLOPEN:
        if not os.path.lexists(os.path.join(root, 'lib', n)):
            problems.append(f'microcamd opens {n}: not in the root')
    # every vendor path our parts open that the stock /config holds exists in ours (the ones the stock lacks, the
    # vendor's modules open and go on without, as ours do)
    import re
    for src in glob('kmods/**/*.c') + glob('libs/**/*.c') + glob('kmods/*/*/*/*.c') + glob('kmods/*/*/*/*/*.c'):
        for path in re.findall(r'"(/config/[^"%]+)"', open(src, errors='replace').read()):
            rest = path[len('/config'):]
            if not os.path.lexists(mis + rest) and os.path.lexists(a.stock + rest):
                problems.append(f'{os.path.relpath(src, REPO)} opens {path}: not in /config')
    # modules.dep resolves every module rcS loads
    dep = {l.split(':')[0]: l.split(':')[1].split() for l in open(os.path.join(mis, 'modules', KV, 'modules.dep'))}
    rcs = open(os.path.join(REPO, 'rootfs', 'rcS')).read() + open(os.path.join(REPO, 'rootfs', 'ours.sh')).read()
    names = [n for n in re.findall(r'^\s*ko (\S+)', rcs, re.M) if '$' not in n]
    names += ['microcam_' + n for n in re.search(r'for n in ([^;]+); do\s+ko microcam_', rcs).group(1).split()]
    for n in names:
        f = f'extra/{n}.ko'
        if f not in dep or any(d not in dep for d in dep.get(f, [])):
            problems.append(f'rcS loads {n}: modules.dep does not resolve it')
    shutil.rmtree(tmp)
    os.unlink(two + '.jffs2') if os.path.exists(two + '.jffs2') else None
    return problems


def main():
    import argparse
    p = argparse.ArgumentParser(usage=__doc__)
    p.add_argument('cmd', choices=['set'])
    p.add_argument('out')
    p.add_argument('--release', default='1.0beta')
    p.add_argument('--candidate', action='store_true')
    p.add_argument('--owner')
    p.add_argument('--build', default=os.path.dirname(os.environ.get('KTREE', '/nonexistent/x')))
    p.add_argument('--stock', default=os.path.join(os.environ.get('MICROCAM_SYSROOT', ''), 'miservice'))
    p.add_argument('--microcamd', default=os.path.join(TARGET, 'microcamd'))
    p.add_argument('--menu', default=os.path.join(TARGET, 'microcam-menu'))
    a = p.parse_args()
    # the writer's rule for a release id (crates/omc-flash/src/set.rs): a directory rel/R-N
    if not a.release or any(c in a.release for c in '/ -') or a.release.startswith('.') or a.release.endswith('.'):
        sys.exit(f'release: {a.release!r}: a release id holds no /, space or - and neither starts nor ends with a dot')
    problems = build_set(a.out, a)
    for f in sorted(os.listdir(a.out)):
        if os.path.isfile(os.path.join(a.out, f)):
            print(f'  {f:16} {sha(open(os.path.join(a.out, f), "rb").read())}')
    for x in problems:
        print(f'PROBLEM {x}')
    return 1 if problems else 0


if __name__ == '__main__':
    sys.exit(main())
