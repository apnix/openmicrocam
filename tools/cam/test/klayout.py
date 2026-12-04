"""The kernel's structure layouts and constants for the laptop testers, taken from the kernel tree a module was built
against: a tester's layouts/<name>.c lists them (KL(NAME, expression)), it is built as a module against that tree with
Kbuild, and the values are read back from its object. So a tester runs one module's 4.9 and 7.3 builds with the
offsets of each kernel, and no tester keeps a table of numbers of its own.
usage (as a library): L = klayout.load(ko_path or release, 'i2c'); L['ADAP_NR'], L['RELEASE'];
  klayout.build(release, name, {file: bytes}, kbuild) builds other sources against that tree the same way;
  klayout.release(ko_path) is the module's kernel release ('4.9.227', '7.3.6') from its vermagic;
  klayout.dtb(release, name, dts) builds a device tree as kernel/build.sh builds camera.dts.
  The trees: $KTREE (4.9.227, build-ko.sh's) and linux-7.3.6 beside it with obj-linux-7.3.6 (kernel/build.sh's)."""
import contextlib
import fcntl
import hashlib
import os
import struct
import subprocess

from elftools.elf.elffile import ELFFile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))


def _settings():
    out = subprocess.run(['python3', os.path.join(REPO, 'tools/hostconf.py')], capture_output=True, text=True,
                         check=True).stdout
    return dict(line.split('=', 1) for line in out.splitlines() if '=' in line)


def release(ko):
    with open(ko, 'rb') as f:
        mi = ELFFile(f).get_section_by_name('.modinfo').data()
    for field in mi.split(b'\0'):
        if field.startswith(b'vermagic='):
            return field[9:].split()[0].decode()
    raise SystemExit(f'{ko}: no vermagic')


def _make(rel):
    ktree = os.environ.get('KTREE') or _settings()['KTREE']
    if rel == '4.9.227':
        return ['make', '-C', ktree, 'ARCH=arm', 'CROSS_COMPILE=arm-linux-gnueabihf-'], os.path.dirname(ktree)
    top = os.path.dirname(ktree)
    tree = os.path.join(top, 'linux-' + rel)
    if not os.path.isdir(tree):
        raise SystemExit(f'no kernel tree for {rel}: {tree} (kernel/build.sh)')
    return ['make', '-C', tree, 'O=' + os.path.join(top, 'obj-linux-' + rel), 'ARCH=arm',
            'CROSS_COMPILE=' + os.path.join(top, 'toolchain-9.1.0/bin/arm-linux-gnueabihf-')], top


def tree(rel):
    """The kernel tree of `rel`: its sources, its object tree (none for 4.9.227, built in place) and the compiler
    prefix."""
    make, top = _make(rel)
    src = make[2]
    obj = next((a[2:] for a in make if a.startswith('O=')), src)
    cross = next(a.split('=', 1)[1] for a in make if a.startswith('CROSS_COMPILE='))
    return src, obj, cross


@contextlib.contextmanager
def _held(out):
    """`out` for this process alone: testers run in parallel build the same sources at the same time."""
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out + '.lock', 'w') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        yield


def build(rel, name, files, kbuild):
    """Build `files` ({file name: bytes}) as an external module directory with the Kbuild text `kbuild` against the
    tree of `rel`, once for each content of them and of the tree's configuration; the directory,
    <trees>/klayout/<rel>/<name>-<content hash>: work trees with other sources never build into each other's."""
    make, top = _make(rel)
    with open(os.path.join(tree(rel)[1], 'include/generated/autoconf.h'), 'rb') as f:
        conf = f.read()
    sum_ = hashlib.sha256(conf + kbuild.encode() +
                          b''.join(k.encode() + v for k, v in sorted(files.items()))).hexdigest()
    out = os.path.join(top, 'klayout', rel, name + '-' + sum_[:16])
    stamp = os.path.join(out, '.sum')
    with _held(out):
        if os.path.exists(stamp) and open(stamp).read() == sum_:
            return out
        os.makedirs(out, exist_ok=True)
        for f, data in files.items():
            with open(os.path.join(out, f), 'wb') as w:
                w.write(data)
        with open(os.path.join(out, 'Kbuild'), 'w') as w:
            w.write(kbuild)
        r = subprocess.run(make + ['M=' + out, 'KBUILD_MODPOST_WARN=1', 'modules'], capture_output=True, text=True)
        if r.returncode:
            raise SystemExit(f'klayout: {name} for {rel}:\n{r.stdout[-3000:]}{r.stderr[-3000:]}')
        open(stamp, 'w').write(sum_)
    return out


def dtb(rel, name, dts):
    """The device tree source `dts` (kernel/camera.dts or one that includes it) built as kernel/build.sh builds
    camera.dts, again only when it or camera.dts changed: <trees>/klayout/<rel>/<name>/board.dtb."""
    src, obj, cross = tree(rel)
    out = os.path.join(os.path.dirname(obj), 'klayout', rel, name)
    with _held(out):
        return _dtb(src, obj, cross, out, dts)


def _dtb(src, obj, cross, out, dts):
    os.makedirs(out, exist_ok=True)
    blob = os.path.join(out, 'board.dtb')
    ins = [dts, os.path.join(REPO, 'kernel/camera.dts')]
    if os.path.exists(blob) and all(os.path.getmtime(f) < os.path.getmtime(blob) for f in ins):
        return blob
    base, size = subprocess.run(['python3', os.path.join(REPO, 'kernel/trial.py'), 'log-region'], check=True,
                                capture_output=True, text=True).stdout.split()
    pre = os.path.join(out, 'board.dts.i')
    subprocess.run([cross + 'gcc', '-E', '-nostdinc', '-undef', '-D__DTS__', '-x', 'assembler-with-cpp',
                    '-I', os.path.join(src, 'include'), '-I', os.path.join(REPO, 'kernel'), f'-DLOG_BASE={base}',
                    f'-DLOG_SIZE={size}', '-o', pre, dts], check=True)
    subprocess.run([os.path.join(obj, 'scripts/dtc/dtc'), '-q', '-I', 'dts', '-O', 'dtb', '-o', blob, pre], check=True)
    return blob


def load(ko, name):
    """The values of layouts/<name>.c, {NAME: value}, for the kernel the module `ko` was built for or the release
    `ko` names."""
    rel = release(ko) if ko.endswith('.ko') else ko
    layout = os.path.join(HERE, 'layouts')
    out = build(rel, name, {'klayout.h': open(os.path.join(layout, 'klayout.h'), 'rb').read(),
                            'kl_' + name + '.c': open(os.path.join(layout, name + '.c'), 'rb').read()},
                f'obj-m := kl_{name}.o\n'	# a layout may include a module's border (<microcam-sata/…>)
                f'ccflags-y := -I$(src) -I{REPO}/kmods -I{REPO}/kmods/include -I$(srctree)/drivers/ata -I$(srctree)/drivers/dma -I$(srctree)/drivers/usb/gadget/function\n')
    vals = {'RELEASE': rel}
    with open(os.path.join(out, 'kl_' + name + '.o'), 'rb') as f:
        elf = ELFFile(f)
        for s in elf.get_section_by_name('.symtab').iter_symbols():
            if s.name.startswith('klayout_') and s['st_info']['type'] == 'STT_OBJECT':
                data = elf.get_section(s['st_shndx']).data()
                vals[s.name[8:]] = struct.unpack_from('<i', data, s['st_value'])[0]
    return vals
