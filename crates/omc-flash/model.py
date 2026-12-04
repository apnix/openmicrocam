#!/usr/bin/env python3
"""The model test of omc-flash: the writer on a model of the camera's flash on this computer, cut at each kind of call.

usage: sudo python3 -I crates/omc-flash/model.py WORK DUMP [DUMP...]
  WORK  a directory for the test's files (sets, the card's image), emptied first
  DUMP  a whole-flash dump of a stock camera (nor.bin): the first is the model's flash, each is a gate case
The model: mtdram, 16 MiB with 64 KiB erase, cut by cmdlinepart into the stock map or 7.3's (with `tail`), JFFS2 on
its customer, a FAT image on a loop device as the card, all mounted in the model's own mount namespace. It refuses to
start when the computer has an MTD device of its own, and unloads its modules at the end. omc-flash is target/release/omc-flash (cargo build --release -p omc-flash).
Each case prints PASS or FAIL with what it saw; the exit status is the number of FAILs.
"""
import fcntl, os, random, shutil, struct, subprocess, sys, tempfile, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, 'tools', 'install'))
import release as R  # noqa: E402

OMC = os.path.join(REPO, 'target', 'release', 'omc-flash')
STOCK = [('BOOT', 0x0, 0x70000), ('KERNEL', 0x70000, 0x210000), ('rootfs', 0x280000, 0x200000),
         ('miservice', 0x480000, 0x400000), ('customer', 0x880000, 0x610000), ('MISC', 0xE90000, 0xA0000)]
TAIL = ('tail', 0xF30000, 0xD0000)
MEMERASE = 0x40084D02
fails = []
step_no = [0]


def show(msg):
    print(f'@show {msg}', flush=True)


def check(name, ok, seen=''):
    print(f'{"PASS" if ok else "FAIL"} {name}{": " + seen if seen and not ok else ""}', flush=True)
    if not ok:
        fails.append(name)


def sh(*cmd, ok=True):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if ok and r.returncode:
        sys.exit(f'model: {" ".join(cmd)}: {r.stderr.strip()}')
    return r


# --- the model flash
def mtd_lines():
    return open('/proc/mtd').read().splitlines()[1:] if os.path.exists('/proc/mtd') else []


def load(parts):
    unload()
    spec = ','.join(f'{s >> 10}k({n})' for n, _, s in parts)
    sh('modprobe', 'cmdlinepart', f'mtdparts=mtdram test device:{spec}')
    sh('modprobe', 'mtdram', 'total_size=16384', 'erase_size=64')
    sh('udevadm', 'settle')
    names = [l.split('"')[1] for l in mtd_lines()]
    if names != [p[0] for p in parts]:
        sys.exit(f'model: the model map is {names}')


def unload():
    for m in ('mtdram', 'cmdlinepart'):
        sh('modprobe', '-r', m, ok=False)


def put(nor, parts=STOCK):
    for i, (n, off, size) in enumerate(parts):
        with open(f'/dev/mtd{i}', 'r+b', buffering=0) as f:
            fcntl.ioctl(f, MEMERASE, struct.pack('II', 0, size))
            f.write(nor[off:off + size])


def get(name):
    i = [p[0] for p in STOCK + [TAIL]].index(name)
    return open(f'/dev/mtd{i}', 'rb').read()


# --- runs of the writer
ONLY = 'KERNEL rootfs miservice customer'


def run(*args, fault=None, timeout=120, trace=False, pid1=True):
    """The writer as PID 1 of its own PID namespace (the hand-over's), or with --rescue as the rescue's /init starts it:
    the child of PID 1, taking the lock, the image's write limit (--only) given."""
    env = dict(os.environ)
    env.pop('OMC_FAULT', None)
    if fault:
        env['OMC_FAULT'] = fault
    if trace:
        env['OMC_TRACE'] = '1'
    ns = ['unshare', '--pid', '--fork', '--kill-child'] if pid1 else []
    if '--rescue' in args:
        ns += ['sh', '-c', '"$0" "$@"; exit $?']
        if '--only' not in args:
            args += ('--only', ONLY)
    try:
        r = subprocess.run([*ns, OMC, *args, '--work', WORK + '/mnt', '--hold', '0'], capture_output=True, text=True,
                           env=env, timeout=timeout)
    except subprocess.TimeoutExpired as e:
        return None, (e.stderr or b'').decode()
    finally:
        if '--rescue' in args:
            sh('rmdir', '/tmp/omc.lock', ok=False)
    if r.returncode == 137:
        power_cut()
    for m in ('card', 'customer'):
        sh('umount', f'{WORK}/mnt/{m}', ok=False)
    return r.returncode, r.stderr


def power_cut():
    """A cut: the card keeps only what its device had (what the file system had not written out is lost), so its
    image is taken before the writer's mount is let go, and put back after."""
    img = WORK + '/card.img'
    if not os.path.exists(img) or sh('losetup', CARD, ok=False).returncode:
        return
    at_cut = open(img, 'rb').read()
    sh('umount', f'{WORK}/mnt/card', ok=False)
    sh('losetup', '-d', CARD)
    open(img, 'wb').write(at_cut)
    sh('losetup', CARD, img)


def calls(*args):
    code, err = run(*args, trace=True)
    out = []
    for l in err.splitlines():
        if l.startswith('call ') and ' failed: ' not in l:
            n, kind, what = (l.split(' ', 3) + [''])[1:4]
            out.append((int(n), kind, what))
    return code, out, err


# --- the sets
rnd = random.Random(7)


def blob(n):
    return bytes(rnd.getrandbits(8) for _ in range(n))


FILES = {}


def release_files(tag, big=1 << 20):
    if tag not in FILES:
        FILES[tag] = _release_files(tag, big)
    return FILES[tag]


def _release_files(tag, big):
    return [('microcamd', 0o755, blob(big) + tag.encode()), ('microcam-menu', 0o755, blob(300_000) + tag.encode()),
            ('policy.toml', 0o644, f'# {tag}\n'.encode()), ('iq/iq_file_gc8613.bin', 0o644, blob(40_000))]


OWNER = [('config.toml', b'[watchdog]\ndevice = "/dev/watchdog0"\n'), ('settings.json', b'{"owner": 1}\n'),
         ('shadow', b'root:x:0:0:99999:7:::\n')]


def customer_image(release=None, files=(), proven=True, owner=OWNER, extra=None):
    d = tempfile.mkdtemp(dir=WORK)
    if release:
        R.customer_tree(d, release, files, proven, owner)
    else:
        for n, data in owner:
            open(os.path.join(d, n), 'wb').write(data)
    if extra:
        extra(d)
    img = R.jffs2(d)
    shutil.rmtree(d)
    return img


SYS = {}


def make_set(name, release=None, files=(), proven=True, whole_customer=None, form_whole=False, images=None, write=None):
    out = os.path.join(WORK, 'sets', name)
    shutil.rmtree(out, ignore_errors=True)
    img = dict(images or SYS)
    img['customer'] = whole_customer or customer_image(release, files, proven)
    R.write_set(out, name, img, release=None if form_whole else release, files=files, proven=proven,
                trigger=TRIGGER, rescue=RESCUE, write=write)
    return out


def uimage(payload):
    head = struct.pack('>7I4B32s', 0x27051956, 0, 0, len(payload), 0x22000040, 0x22000040, zlib.crc32(payload), 5, 2, 2, 0, b'model')
    return head[:4] + struct.pack('>I', zlib.crc32(head)) + head[8:] + payload


RESCUE = uimage(bytes(range(256)) * 20)
TRIGGER = R.rescue_script(len(RESCUE))[0]


# --- the card
def card_make(set_dir=None, triggers=(), rescue=RESCUE, owner=None, spc=None, pads=0, utf8=False):
    img = WORK + '/card.img'
    if os.path.exists(img):
        sh('losetup', '-d', CARD, ok=False)
    sh('dd', 'if=/dev/zero', f'of={img}', 'bs=1M', 'count=48')
    sh('mkfs.vfat', '-F', '32', *(['-s', str(spc)] if spc else []), img)
    sh('losetup', CARD, img)
    m = WORK + '/cardmnt'
    os.makedirs(m, exist_ok=True)
    sh('mount', *(['-o', 'utf8'] if utf8 else []), CARD, m)
    if set_dir:
        shutil.copytree(set_dir, m + '/SET')
    if rescue is not None:
        open(m + '/RESCUE.IMG', 'wb').write(rescue)
    for i in range(pads):  # entries before the triggers', so these land past the root directory's first sector
        open(f'{m}/PAD{i:02d}', 'wb').close()
    for t in triggers:
        open(f'{m}/{t}', 'wb').write(TRIGGER)
    if owner:
        os.makedirs(f'{m}/OWNER/{owner[0]}')
        for n, d in owner[1]:
            open(f'{m}/OWNER/{owner[0]}/{n}', 'wb').write(d)
    sh('umount', m)


def card_ls(set_dir=None):
    """The card as U-Boot and the next job find it; `boots`: the active trigger whole and RESCUE.IMG and the set
    readable whole (U-Boot loads the rescue)."""
    m = WORK + '/cardmnt'
    if sh('mount', '-o', 'ro', CARD, m, ok=False).returncode:
        return None
    names = sorted(os.listdir(m))
    read = lambda p: open(p, 'rb').read() if os.path.isfile(p) else None
    boots = read(m + '/H161X.bin') == TRIGGER and read(m + '/RESCUE.IMG') == RESCUE and (
        set_dir is None or all(read(f'{m}/SET/{n}') == read(f'{set_dir}/{n}') for n in os.listdir(set_dir) if n != 'RESCUE.IMG'))
    owner = sorted(os.listdir(m + '/OWNER')) if os.path.isdir(m + '/OWNER') else []
    trig = {n: open(f'{m}/{n}', 'rb').read() == TRIGGER for n in R.TRIGGERS + ['ARM.TMP'] if os.path.exists(f'{m}/{n}')}
    sh('umount', m)
    return {'names': names, 'owner': owner, 'trig': trig, 'boots': boots}


# --- /customer as the model has it
def customer_state():
    m = WORK + '/custmnt'
    os.makedirs(m, exist_ok=True)
    if sh('mount', '-t', 'jffs2', '-o', 'ro', 'mtd4', m, ok=False).returncode:
        return None
    st = {'current': os.readlink(m + '/current') if os.path.islink(m + '/current') else None,
          'proven': os.readlink(m + '/proven') if os.path.islink(m + '/proven') else None,
          'rel': sorted(os.listdir(m + '/rel')) if os.path.isdir(m + '/rel') else None,
          'owner': {n: open(f'{m}/{n}', 'rb').read() for n, _ in OWNER if os.path.exists(f'{m}/{n}')},
          'files': {}}
    if st['current'] and os.path.isdir(f"{m}/{st['current']}"):
        for p, _, _ in release_files('x'):
            q = f"{m}/{st['current']}/{p}"
            st['files'][p] = open(q, 'rb').read() if os.path.exists(q) else None
    sh('umount', m)
    return st


def release_ok(st, files, proven_name=None, owner=dict(OWNER)):
    if not st or not st['current']:
        return False
    good = all(st['files'].get(p) == d for p, _, d in files)
    pr = st['proven'] is None if proven_name is None else st['proven'] == proven_name
    return good and pr and st['owner'] == owner and len(st['rel']) <= 2


def as_before(nor):
    """Every region the writer may write as it was in `nor`."""
    return all(get(n) == nor[o:o + z] for n, o, z in STOCK if n in ('KERNEL', 'rootfs', 'miservice', 'customer'))


def sys_equal(images=None):
    return all(get(r) == d for r, d in (images or SYS).items() if r != 'customer')


# ------------------------------------------------------------------- the cases
def gate_cases(dumps):
    s = make_set('gate', 'G1', release_files('g'))
    for d in dumps:
        put(open(d, 'rb').read())
        code, err = run('gate', s)
        check(f'gate passes on {os.path.basename(os.path.dirname(d))}/{os.path.basename(d)}', code == 0, err[-300:])
    base = open(dumps[0], 'rb').read()

    def env_with(change):
        e = base[0x6F004:0x70000].split(b'\0\0')[0].split(b'\0')
        kv = dict(x.decode().split('=', 1) for x in e)
        change(kv)
        body = b'\0'.join(f'{k}={v}'.encode() for k, v in kv.items()) + b'\0\0'
        body += b'\0' * (0x1000 - 4 - len(body))
        return base[:0x6F000] + struct.pack('<I', zlib.crc32(body)) + body + base[0x70000:]

    def flip(at):
        return base[:at] + bytes([base[at] ^ 1]) + base[at + 1:]

    altered = {
        'IPL byte': flip(0x100), 'U-Boot byte': flip(0x50000), 'MXPT byte': flip(0x20010), 'MISC byte': flip(0xEA0000),
        'environment CRC': flip(0x6F010),
        'bootcmd changed': env_with(lambda kv: kv.update(bootcmd=kv['bootcmd'].replace('bootm', 'bootz'))),
        'sf_kernel_size changed': env_with(lambda kv: kv.update(sf_kernel_size='200000')),
        'verify set': env_with(lambda kv: kv.update(verify='y')),
        'sdautoupgrade set': env_with(lambda kv: kv.update(sdautoupgrade='1')),
        'OTA pending': env_with(lambda kv: kv.update(ota_upgrade_status='1')),
        'SdUpgradeImage other': env_with(lambda kv: kv.update(SdUpgradeImage='X.bin')),
        'mmap_reserved other': env_with(lambda kv: kv.update(bootargs=kv['bootargs'].replace('sz=0x800000', 'sz=0x400000'))),
        'bootcmd gone': env_with(lambda kv: kv.pop('bootcmd')),
    }
    for name, nor in altered.items():
        put(nor)
        code, err = run('gate', s)
        check(f'gate refuses: {name}', code == 10, err[-200:])
    put(base)
    for what, edit in (('missing', lambda p: os.unlink(p)), ('short', lambda p: os.truncate(p, os.path.getsize(p) - 1)),
                       ('wrong', lambda p: open(p, 'r+b').write(b'X'))):
        for item in ('KERNEL.img', 'release/microcamd'):
            bad = make_set('bad', 'G1', release_files('g'))
            edit(os.path.join(bad, item))
            code, err = run('write', bad, trace=True)
            erased = 'erase' in err.split('the gate passed')[0] or ' erase ' in err
            check(f'manifest refuses {item} {what}, before any erase', code == 10 and not erased and as_before(base), err[-200:])
    drop = lambda kind: lambda m: ''.join(l for l in m.splitlines(True) if not l.startswith(kind))
    for name, change in (('a region outside the four', lambda m: m.replace('form release\n', 'form release\nimage BOOT BOOT.img 458752 00\n')),
                         ('an image not its region\'s size', lambda m: m.replace('image KERNEL KERNEL.img 2162688', 'image KERNEL KERNEL.img 2162000')),
                         ('no rootfs image row', drop('image rootfs')), ('no form', drop('form ')),
                         ('no trigger row', drop('trigger ')), ('no rescue row', drop('rescue ')),
                         ('a second KERNEL row', lambda m: m + [l for l in m.splitlines(True) if l.startswith('image KERNEL')][0]),
                         ('a gate rule of its own', lambda m: m + 'known BOOT 0x0 0x10 00\n'),
                         ('an environment rule of its own', lambda m: m + 'unset bootcmd\n'),
                         ('no write row', drop('write')),
                         ('write naming a region outside the four', lambda m: drop('write')(m) + 'write BOOT\n')):
        bad = make_set('bad', 'G1', release_files('g'))
        m = change(open(bad + '/manifest').read())
        open(bad + '/manifest', 'w').write(m)
        code, err = run('write', bad)
        check(f'manifest refuses {name}, nothing written', code == 10 and as_before(base), err[-200:])
    # the write boundary: a region the job may not change differs → refused before any change
    s1 = make_set('w1', 'W1', release_files('w1'), form_whole=True, write=['customer'])
    code, err = run('write', s1)
    check('write customer, KERNEL differs: refused before any change', code == 10 and as_before(base) and 'may not change' in err, err[-200:])
    sys_now = {r: base[o:o + z] for r, o, z in STOCK if r in ('KERNEL', 'rootfs', 'miservice')}
    s2 = make_set('w2', 'W2', release_files('w2'), form_whole=True, images=sys_now, write=['customer'])
    code, err = run('write', s2)
    check('write customer, only /customer differs: /customer written, the rest untouched',
          code == 0 and sys_equal(sys_now) and get('customer') == open(s2 + '/customer.img', 'rb').read(), err[-200:])
    put(base)
    s3 = make_set('w3', 'W3', images={r: base[o:o + z] for r, o, z in STOCK if r in ('KERNEL', 'rootfs', 'miservice')},
                  whole_customer=base[0x880000:0xE90000], form_whole=True, write=[])
    code, err = run('write', s3, trace=True)
    check('write (nothing may change), the flash equal: passes, no erase', code == 0 and ' erase ' not in err and as_before(base), err[-200:])
    # exclusive: not PID 1; a region mounted by another name
    code, err = run('write', s3, pid1=False)
    check('the writer outside PID 1 and the rescue: refused', code == 10 and 'only as PID 1' in err, err[-200:])
    os.makedirs(WORK + '/custmnt', exist_ok=True)
    sh('mount', '-t', 'jffs2', '-o', 'ro', 'mtd:customer', WORK + '/custmnt')
    code, err = run('write', s3)
    sh('umount', WORK + '/custmnt')
    check('/customer mounted as mtd:customer: refused', code == 10 and 'is mounted' in err, err[-200:])
    hold = subprocess.Popen(['sleep', '30'], stdin=open('/dev/mtd1', 'rb'))
    code, err = run('write', s3)
    hold.kill()
    check('another process holding KERNEL open: refused', code == 10 and 'holds a region' in err, err[-200:])
    return base


def map_cases(base):
    s = make_set('map', 'M1', release_files('m'))
    load(STOCK + [TAIL])
    put(base)
    code, err = run('write', s)
    check('7.3 map: a write passes and reads back', code == 0 and sys_equal(), err[-300:])
    check('7.3 map: tail and MISC untouched', get('tail') == b'\xff' * TAIL[2] and get('MISC') == base[0xE90000:0xF30000])
    third = [list(p) for p in STOCK]
    third[4][2] -= 0x10000
    third.append(['spare', 0, 0x10000])
    load([tuple(p) for p in third])
    code, err = run('write', s)
    check('a third map refused', code == 10 and 'neither of the two' in err, err[-200:])
    load(STOCK)
    put(base)


def region_cases(base):
    s = make_set('r1', 'R1', release_files('r1'))
    code, cs, err = calls('write', s)
    check('a first write: every region, read back', code == 0 and sys_equal() and release_ok(customer_state(), release_files('r1'), 'rel/R1-1'), err[-300:])
    code, cs2, err = calls('write', s)
    erases = [c for c in cs2 if c[1] in ('erase', 'write')]
    check('equal regions skipped: a second run erases nothing', code == 0 and not erases, f'{len(erases)} erases')
    # the write descriptors are the map's devices: a descriptor check fails → refused
    put(base)
    _, cs, _ = calls('write', s)
    first = next(i for i, c in enumerate(cs) if c[1] == 'erase')
    opens = [c[0] for c in cs[:first] if c[1] == 'open' and '/dev/mtd' in c[2]][-4:]
    for at in opens:
        put(base)
        code, err = run('write', s, fault=f'{at}:eio')
        check(f'a write descriptor not opened (call {at}): refused, nothing written', code == 10 and get('KERNEL') == base[0x70000:0x280000], err[-200:])
    # errors stop it
    for kind in ('erase', 'write', 'read'):
        put(base)
        _, cs, _ = calls('write', s)
        # a read error of the write's read-back (the reads before the first erase are the boundary's comparison)
        at = [c[0] for c in cs if c[1] == kind and 'KERNEL' in c[2] and (kind != 'read' or c[2].endswith(' back'))][3]
        put(base)
        code, err = run('write', s, fault=f'{at}:eio')
        check(f'an {kind} error in KERNEL stops the job', code == 11 and 'KERNEL' in err.split('\n')[-2], err[-200:])
        code, err = run('write', s)
        check(f'… and the next run finishes it', code == 0 and sys_equal(), err[-200:])
    # a cut in each region, a torn block too, then a second run finishes it
    put(base)
    _, cs, _ = calls('write', s)
    for region in ('miservice', 'KERNEL', 'rootfs'):
        writes = [c[0] for c in cs if c[1] == 'write' and c[2].startswith(region + ' ')]
        for at, how in ((writes[0], 'cut'), (writes[len(writes) // 2], 'torn'), (writes[-1] + 1, 'cut')):
            put(base)
            code, _ = run('write', s, fault=f'{at}:{how}')
            code2, err = run('write', s)
            check(f'{how} in {region} at call {at}, then a second run finishes it', code == 137 and code2 == 0 and sys_equal(), err[-200:])


def whole_cases(base):
    """The whole form: the conversion of a first install, the stock dump's /customer."""
    stock_customer = base[0x880000:0xE90000]
    s = make_set('w1', whole_customer=customer_image('W1', release_files('w1')), form_whole=True)
    put(base)
    _, cs, _ = calls('write', s)
    writes = [c[0] for c in cs if c[1] == 'write' and c[2].startswith('customer ')]
    for at in (writes[0], writes[len(writes) // 2], writes[-1]):
        put(base)
        code, _ = run('write', s, fault=f'{at}:cut')
        code2, err = run('write', s)
        check(f'a whole /customer write cut at call {at}, a second run finishes it', code == 137 and code2 == 0 and get('customer') == open(s + '/customer.img', 'rb').read() and release_ok(customer_state(), release_files('w1'), 'rel/W1-1'), err[-200:])
    back = make_set('stock', whole_customer=stock_customer, form_whole=True,
                    images={r: base[o:o + n] for r, o, n in STOCK if r in R.REGIONS})
    code, err = run('write', back)
    check('the stock dump\'s set written back whole: the flash equals the dump', code == 0 and all(get(n) == base[o:o + z] for n, o, z in STOCK), err[-200:])


def release_cases(base):
    f1, f2, f3 = release_files('r1'), release_files('r2'), release_files('r3')
    s1 = make_set('r1', 'R1', f1)
    s2 = make_set('r2', 'R2', f2, proven=False)
    s3 = make_set('r3', 'R3', f3, proven=False)

    def fresh(after=None):
        put(base)
        run('write', s1)
        if after:
            after()

    def mnt_do(fn):
        m = WORK + '/custmnt'
        sh('mount', '-t', 'jffs2', 'mtd4', m)
        try:
            fn(m)
        finally:
            sh('umount', m)

    fresh()
    code, err = run('write', s2)
    st = customer_state()
    check('an update to a candidate: current R2, proven R1 kept', code == 0 and st['current'].startswith('rel/R2-') and st['proven'] == 'rel/R1-1' and release_ok(st, f2, 'rel/R1-1'), str(st)[:300])
    code, err = run('write', s3)
    st = customer_state()
    check('an update while current is an unconfirmed candidate: R2 deleted, R1 kept', code == 0 and release_ok(st, f3, 'rel/R1-1') and len(st['rel']) == 2, str(st)[:300])
    # a damaged candidate: rolled forward by the proven set
    mnt_do(lambda m: open(f"{m}/{os.readlink(m + '/current')}/policy.toml", 'wb').write(b'damaged'))
    code, err = run('write', s1)
    st = customer_state()
    check('a damaged candidate: the proven set brings current back to R1', code == 0 and release_ok(st, f1, 'rel/R1-1') and st['current'] == 'rel/R1-1', str(st)[:300])
    # the kept (proven) directory damaged: the default set stages it anew, both links moved
    fresh(lambda: mnt_do(lambda m: open(f'{m}/rel/R1-1/microcamd', 'r+b').write(b'XX')))
    code, err = run('write', s1)
    st = customer_state()
    check('the proven release damaged: staged anew, current and proven moved, the owner\'s files kept', code == 0 and release_ok(st, f1, st['current']) and st['current'] != 'rel/R1-1' and st['proven'] == st['current'], str(st)[:300])
    # the links removed or dangling on a mounted rel/: a repair of the links
    for what, edit in (('current missing', lambda m: os.unlink(m + '/current')),
                       ('both links missing', lambda m: (os.unlink(m + '/current'), os.unlink(m + '/proven'))),
                       ('current dangling', lambda m: (os.unlink(m + '/current'), os.symlink('rel/R9-9', m + '/current'))),
                       ('a leftover staging and link', lambda m: (os.makedirs(m + '/rel/.staging'), open(m + '/rel/.staging/x', 'w').write('x'), os.symlink('rel/R7-1', m + '/current.new')))):
        fresh(lambda: mnt_do(edit))
        code, cs, err = calls('write', s1)
        erased = [c for c in cs if c[1] == 'erase' and c[2].startswith('customer')]
        st = customer_state()
        check(f'{what}: repaired on the mounted rel/, no raw write, the owner\'s files kept', code == 0 and not erased and release_ok(st, f1, 'rel/R1-1') and st['rel'] == ['R1-1'], str(st)[:300])
    # no rel/ (an unconverted tree) and no mount: the whole image, the owner's files of the tree put back
    newer = [(n, d + b'# newer\n') for n, d in OWNER]
    s1o = make_set('r1o', 'R1', f1)
    os.makedirs(s1o + '/owner')
    for n, d in newer:
        open(f'{s1o}/owner/{n}', 'wb').write(d)
    for what, cust in (('no rel/', customer_image(None, owner=newer)), ('no mount', b'\0' * 0x610000)):
        put(base[:0x880000] + cust + base[0xE90000:])
        code, err = run('write', s1o if what == 'no rel/' else s1)
        st = customer_state()
        want = dict(newer) if what == 'no rel/' else dict(OWNER)
        check(f'{what}: the whole image, the owner\'s files {"put back" if what == "no rel/" else "the set\'s"}', code == 0 and release_ok(st, f1, 'rel/R1-1', want), str(st)[:300])
    # a cut at each step of the staging, publication, cleanup and each link's replacement, then a second run
    for name, s, files, setup, proven_after in (('an update R1→R2', s2, f2, fresh, 'rel/R1-1'),
                                                ('the default rescue of a damaged R1', s1, f1, lambda: fresh(lambda: mnt_do(lambda m: open(f'{m}/rel/R1-1/policy.toml', 'wb').write(b'x'))), None)):
        setup()
        nor0 = {r: get(r) for r in R.REGIONS}
        code, cs, err = calls('write', s)
        start = next(i for i, c in enumerate(cs) if c[1] == 'mount' and 'customer' in c[2])
        sweep = [c for c in cs[start:] if c[1] not in ('read', 'hash', 'open', 'file-read', 'dir-read') and not c[2].startswith(('miservice', 'KERNEL', 'rootfs'))]
        bad = []
        for n, kind, what in sweep:
            for how in ('cut', 'after') if kind in ('rename', 'symlink', 'unlink', 'rmdir') else ('cut',):
                put(b''.join(nor0[r] if r in nor0 else base[o:o + z] for r, o, z in STOCK) + base[0xF30000:])
                c1, _ = run('write', s, fault=f'{n}:{how}')
                c2, e2 = run('write', s)
                st = customer_state()
                ok = c2 == 0 and release_ok(st, files, proven_after or st['current'])
                if not ok:
                    bad.append(f'{how}@{n} {kind} {what}: {c1}/{c2} {str(st)[:160]} {e2[-160:]}')
        check(f'{name}: a cut at each of {len(sweep)} calls of /customer (and a failure after each rename, link and unlink), then a second run finishes it', not bad, '; '.join(bad[:3]))
    # /customer at its limit: two releases and the owner's files with JFFS2's reserve
    big = [('microcamd', 0o755, blob(2_300_000))] + release_files('L')[1:]
    big2 = [('microcamd', 0o755, blob(2_300_000))] + release_files('L2')[1:]
    sL, sL2 = make_set('L1', 'L1', big), make_set('L2', 'L2', big2, proven=False)
    put(base)
    c1, e1 = run('write', sL)
    c2, e2 = run('write', sL2)
    st = customer_state()
    check('/customer at its limit: two releases of 2.6 MB and the owner\'s files', c1 == 0 and c2 == 0 and release_ok(st, big2, 'rel/L1-1'), (e1 + e2)[-300:])


def card_cases(base):
    s = make_set('c1', 'C1', release_files('c1'))
    # refused before the arming: the card stays inert, the flash as it was
    put(base)
    bad = make_set('cbad', 'C1', release_files('c1'))
    card_make(s)
    open(bad + '/rootfs.img', 'r+b').write(b'X')
    code, err = run('write', bad, '--card', CARD)
    st = card_ls()
    check('a job refused at its gate leaves the bench card inert', code == 10 and not st['trig'] and as_before(base), err[-200:])
    card_make(s, triggers=['H161X.bin'])
    code, err = run('write', s, '--card', CARD)
    check('a card with a trigger on it before the job: refused, nothing written', code == 10 and as_before(base), err[-200:])
    card_make(s, triggers=['h161x.BIN'])
    code, err = run('write', s, '--card', CARD)
    check('a trigger in another case before the job (FAT finds it): refused, nothing written', code == 10 and as_before(base), err[-200:])
    # U+0148's low byte is 'H': the stock U-Boot reads this long name as H161X.bin, Linux does not
    card_make(s, triggers=['\u0148161X.bin'], utf8=True)
    code, err = run('write', s, '--card', CARD)
    check('a long name the stock U-Boot reads as the trigger (low bytes of its UTF-16): refused, nothing written', code == 10 and as_before(base) and 'H161X.bin' in err, err[-200:])
    card_make(s)
    with open(CARD, 'r+b') as f:  # the root cluster moved to 3: U-Boot would read cluster 2 as the root
        f.seek(44)
        f.write(struct.pack('<I', 3))
    code, err = run('write', s, '--card', CARD)
    check('a card whose root is not at cluster 2: refused, nothing written', code == 10 and as_before(base) and 'not 2' in err, err[-200:])
    # a long name's file entry with the volume-label bit: Linux skips it, the stock U-Boot matches the long name
    card_make(s, triggers=['H161X-long-name.bin'])
    img = open(WORK + '/card.img', 'rb').read()
    at = img.index(b'H161X-~1BIN')
    with open(CARD, 'r+b') as f:
        f.seek(at + 11)
        f.write(bytes([img[at + 11] | 0x08]))
    code, err = run('write', s, '--card', CARD)
    check('a long name whose file entry has the volume-label bit: refused as read differently, nothing written', code == 10 and as_before(base) and 'read differently' in err, err[-200:])
    card_make(s)
    code, cs, err = calls('write', s, '--card', CARD)
    st = card_ls()
    check('the bench card armed after the gate, then the write', code == 0 and st['trig'] == {'H161X.bin': True} and sys_equal(), err[-300:])
    gate_end = max(c[0] for c in cs if c[1] == 'open' and '/dev/mtd' in c[2])
    first_write = next(c[0] for c in cs if c[0] > gate_end and (c[1] == 'erase' or 'mtd4' in c[2]))
    arm = [c for c in cs if gate_end < c[0] < first_write]
    seen, bad = set(), []
    for n, kind, what in arm:
        for how in ('cut', 'eio', 'after') if kind not in ('read', 'hash', 'open', 'file-read', 'dir-read') else ('eio',):
            put(base)
            card_make(s)
            code, err = run('write', s, '--card', CARD, fault=f'{n}:{how}')
            st = card_ls()
            if how == 'cut':
                # the next power-on as the card left by the cut decides it: U-Boot runs the rescue, or boots the
                # unchanged flash and the next job arms again
                st = card_ls(s)
                runs = {t: v for t, v in st['trig'].items() if t in R.TRIGGERS}
                state = 'armed' if st['boots'] else 'inert' if not runs else 'other'
                if state == 'armed':
                    code2, err2 = run('write', 'SET', '--card', CARD, '--rescue')
                    ok2 = code2 == 0 and sys_equal() and not card_ls()['trig']
                else:
                    flash_kept = as_before(base)
                    code2, err2 = run('write', s, '--card', CARD)
                    ok2 = flash_kept and code2 == 0 and sys_equal()
                ok = code == 137 and state in ('armed', 'inert') and ok2
                seen.add(f'cut→{state}')
            else:
                res = {0: 'verified armed', 10: 'definitely inert', 12: 'unknown'}.get(code, str(code))
                seen.add(res)
                ok = (code == 0 and st['trig'] == {'H161X.bin': True} and sys_equal()) or \
                     (code == 10 and not st['trig'] and as_before(base))
            if not ok:
                bad.append(f'{how}@{n} {kind} {what}: {code} {st["trig"]} {err[-120:]}')
    check(f'the arming cut and failed at each of its {len(arm)} calls: the card\'s state read after each, nothing written unless verified armed', not bad, '; '.join(bad[:3]))
    # unknown: the card made unreadable from the rename on
    put(base)
    card_make(s)
    ren = next(c[0] for c in arm if c[1] == 'rename')
    code, err = run('write', s, '--card', CARD, fault=f'{ren + 1}+:eio:mount')
    check('the card unreadable after the rename: unknown, no write, the message', code == 12 and as_before(base) and 'take the card out' in err, err[-200:])
    seen.add('unknown, unreadable')
    # a card that mounts, its trigger's directory entry in an unreadable sector: Linux's lookup skips the sector and
    # answers ENOENT, the kernel's log names the failed read — the card is not taken as inert
    put(base)
    card_make(s, triggers=['H161X.bin'], spc=8, pads=20)
    b = open(WORK + '/card.img', 'rb').read(512)
    bps, spc, res, nfat = struct.unpack('<HBHB', b[11:17])
    fatsz, root = struct.unpack('<I', b[36:40])[0], struct.unpack('<I', b[44:48])[0]
    at = (res + nfat * fatsz + (root - 2) * spc) * bps // 512 + 1
    total = os.path.getsize(WORK + '/card.img') // 512
    table = f'0 {at} linear {CARD} 0\n{at} 7 error\n{at + 7} {total - at - 7} linear {CARD} {at + 7}\n'
    subprocess.run(['dmsetup', 'create', 'omccard'], input=table, text=True, check=True)
    try:
        code, err = run('write', s, '--card', '/dev/mapper/omccard')
    finally:
        sh('dmsetup', 'remove', 'omccard', ok=False)
    check('an unreadable root directory sector: refused as not known inert, nothing written',
          code == 10 and 'read error' in err and as_before(base) and card_ls()['trig'] == {'H161X.bin': True}, err[-200:])
    check(f'the arming\'s three results reached ({", ".join(sorted(seen))})', {'verified armed', 'definitely inert'} <= seen and 'unknown, unreadable' in seen)


def rescue_cases(base):
    s = make_set('x1', 'X1', release_files('x1'))
    put(base)
    card_make(s, triggers=R.TRIGGERS)
    code, cs, err = calls('write', 'SET', '--card', CARD, '--rescue')
    st = card_ls()
    if code:
        print(err[-1500:])
    check('the rescue writes the set and deletes both triggers', code == 0 and not st['trig'] and sys_equal() and release_ok(customer_state(), release_files('x1'), 'rel/X1-1'), err[-300:])
    card_make(s, triggers=R.TRIGGERS)
    code, cs, err = calls('write', 'SET', '--card', CARD, '--rescue')  # the flash equal to the set: only the triggers
    last = max(c2[0] for c2 in cs if 'customer' in c2[2] or 'mtd4' in c2[2])
    tail = [c for c in cs if c[0] > last]
    bad = []
    for n, kind, what in tail:
        put(base)
        card_make(s, triggers=R.TRIGGERS)
        run('write', s)  # the flash equal to the set already: only the triggers are left to the rescue
        c1, _ = run('write', 'SET', '--card', CARD, '--rescue', fault=f'{n}:cut')
        left = card_ls(s)
        if left['boots']:  # U-Boot runs the rescue again
            c2, e2 = run('write', 'SET', '--card', CARD, '--rescue')
        else:  # U-Boot boots the flash: the write was done before the deletions began
            c2, e2 = (0 if 'H161X.bin' not in left['trig'] else 'a trigger without its rescue'), ''
        st = card_ls()
        left = left['trig']
        if not (c1 == 137 and c2 == 0 and not set(st['trig']) & set(R.TRIGGERS) and sys_equal()
                and release_ok(customer_state(), release_files('x1'), 'rel/X1-1')):
            bad.append(f'cut@{n} {kind} {what}: {c1}, left {left}, then {c2} {st["trig"]} {e2[-120:]}')
    check(f'the triggers\' deletion cut before, between and inside ({len(tail)} calls): the next rescue finds the flash equal and finishes', not bad, '; '.join(bad[:3]))
    # a failure before the completion: triggers kept, RESCUE.LOG
    put(base)
    card_make(make_set('x1bad', 'X1', release_files('x1')), triggers=R.TRIGGERS)
    m = WORK + '/cardmnt'
    sh('mount', CARD, m); open(m + '/SET/miservice.img', 'r+b').write(b'X'); sh('umount', m)
    code, err = run('write', 'SET', '--card', CARD, '--rescue')
    st = card_ls()
    check('a rescue with a wrong set file: nothing written, the triggers kept, RESCUE.LOG on the card', code == 10 and len(st['trig']) == 2 and 'RESCUE.LOG' in st['names'] and as_before(base), err[-200:])
    # the rescue's gate: the card's RESCUE.IMG and active trigger are the set's, else nothing written
    for what, edit in (('RESCUE.IMG', lambda m: open(m + '/RESCUE.IMG', 'r+b').write(b'X')),
                       ('H161X.bin', lambda m: open(m + '/H161X.bin', 'r+b').write(b'X'))):
        put(base)
        card_make(s, triggers=R.TRIGGERS)
        sh('mount', CARD, m); edit(m); sh('umount', m)
        code, err = run('write', 'SET', '--card', CARD, '--rescue')
        check(f'a rescue whose card {what} is not the set\'s: nothing written', code == 10 and as_before(base), err[-200:])
    # the owner's files kept on the card across a cut between the erase and their return
    newer = [(n, d + b'# newer than the set\n') for n, d in OWNER]
    put(base[:0x880000] + customer_image(None, owner=newer) + base[0xE90000:])
    card_make(s, triggers=R.TRIGGERS)
    _, cs, _ = calls('write', 'SET', '--card', CARD, '--rescue')
    put(base[:0x880000] + customer_image(None, owner=newer) + base[0xE90000:])
    card_make(s, triggers=R.TRIGGERS)
    first_erase = next(c[0] for c in cs if c[1] == 'erase' and c[2].startswith('customer'))
    c1, _ = run('write', 'SET', '--card', CARD, '--rescue', fault=f'{first_erase + 30}:cut')
    kept = card_ls()['owner']
    c2, e2 = run('write', 'SET', '--card', CARD, '--rescue')
    st = customer_state()
    check('no rel/ in a rescue: the owner\'s files kept on the card; a cut after the erase, the next rescue puts them back', c1 == 137 and len(kept) == 1 and c2 == 0 and st['proven'] == st['current'] and release_ok(st, release_files('x1'), st['current'], dict(newer)) and card_ls()['owner'] == [], f'{c1} {kept} {c2} {str(st)[:200]} {e2[-200:]}')


def armed_cases(base):
    """Leg b of the bench: a whole set whose write line names only /customer; the install's writer arms the card and
    is cut inside its /customer write, the rescue is cut inside its own; each time the card as the cut left it decides
    the next entry. Then a card that turns unreadable at each of the directory reads of the arming and of the
    deletions."""
    img = R.regions_of(base)
    img['customer'] = customer_image(None, owner=[(n, d + b'# leg b\n') for n, d in OWNER])
    out = os.path.join(WORK, 'sets', 'legb')
    shutil.rmtree(out, ignore_errors=True)
    R.write_set(out, 'legb', img, trigger=TRIGGER, rescue=RESCUE, write=['customer'])
    done = lambda: all(get(r) == d for r, d in img.items()) and not set(card_ls()['trig']) & set(R.TRIGGERS)

    def until_done(first):
        """The next power-ons after a cut: the rescue while the card boots it, else the flash as it is."""
        codes = [first]
        for _ in range(3):
            if not card_ls(out)['boots']:
                break
            codes.append(run('write', 'SET', '--card', CARD, '--rescue', '--only', 'customer')[0])
        return codes

    def points(cs):
        w = [c[0] for c in cs if c[1] in ('erase', 'write') and c[2].startswith('customer')]
        return sorted({w[0], w[-1], *w[::max(1, len(w) // 8)]}) if w else []

    put(base)
    card_make(out)
    _, cs, err = calls('write', out, '--card', CARD)
    check('leg b: armed, then only /customer written', done() is False and card_ls(out)['boots'] and get('customer') == img['customer'], err[-300:])
    bad, at = [], points(cs)
    for n in at:
        put(base)
        card_make(out)
        c1, _ = run('write', out, '--card', CARD, fault=f'{n}:cut')
        codes = until_done(c1)
        if not (c1 == 137 and codes[1:] == [0] and done()):
            bad.append(f'cut@{n}: {codes}')
    check(f'leg b: the install\'s writer cut at {len(at)} points of its /customer write: the armed card\'s rescue finishes it', at and not bad, '; '.join(bad[:3]))
    put(base)
    card_make(out, triggers=R.TRIGGERS)
    _, cs, err = calls('write', 'SET', '--card', CARD, '--rescue', '--only', 'customer')
    bad, at = [], points(cs)
    for n in at:
        put(base)
        card_make(out, triggers=R.TRIGGERS)
        c1, _ = run('write', 'SET', '--card', CARD, '--rescue', '--only', 'customer', fault=f'{n}:cut')
        codes = until_done(c1)
        if not (c1 == 137 and codes[1:] == [0] and done()):
            bad.append(f'cut@{n}: {codes}')
    check(f'leg b: the rescue cut at {len(at)} points of its /customer write: the card still boots it, and it finishes', at and not bad, '; '.join(bad[:3]))
    # the card unreadable from a directory read of the arming on: never taken as inert, nothing written
    none = os.path.join(WORK, 'sets', 'none')
    shutil.rmtree(none, ignore_errors=True)
    R.write_set(none, 'none', R.regions_of(base), trigger=TRIGGER, rescue=RESCUE, write=[])
    put(base)
    card_make(none)
    _, cs, _ = calls('write', none, '--card', CARD)
    arm_start = next(c[0] for c in cs if c[1] == 'create' and 'ARM.TMP' in c[2])
    bad, at = [], [c[0] for c in cs if c[1] == 'dir-read' and c[0] > arm_start]
    for n in at:
        put(base)
        card_make(none)
        code, err = run('write', none, '--card', CARD, fault=f'{n}+:eio:dir-read')
        if not (code == 12 and as_before(base) and 'take the card out' in err):
            bad.append(f'eio@{n}+: {code} {err[-120:]}')
    check(f'the card unreadable from each of the arming\'s {len(at)} directory reads on: unknown, nothing written', at and not bad, '; '.join(bad[:3]))
    # ... and from a directory read of the rescue's deletions on: failed, the triggers kept or gone, the next power-on
    # as the card decides
    put(base)
    card_make(out, triggers=R.TRIGGERS)
    _, cs, _ = calls('write', 'SET', '--card', CARD, '--rescue', '--only', 'customer')
    last = max(c[0] for c in cs if c[2].startswith('customer'))
    bad, at = [], [c[0] for c in cs if c[1] == 'dir-read' and c[0] > last]
    for n in at:
        put(base)
        card_make(out, triggers=R.TRIGGERS)
        c1, _ = run('write', 'SET', '--card', CARD, '--rescue', '--only', 'customer', fault=f'{n}+:eio:dir-read')
        codes = until_done(c1)
        if not (c1 == 11 and codes[1:] in ([], [0]) and done()):
            bad.append(f'eio@{n}+: {codes}')
    check(f'the card unreadable from each of the deletions\' {len(at)} directory reads on: failed, then finished', at and not bad, '; '.join(bad[:3]))
    # the rescue image's own limit, whatever the card's set says: a set that may write all four, KERNEL differing
    wide = os.path.join(WORK, 'sets', 'wide')
    shutil.rmtree(wide, ignore_errors=True)
    img2 = dict(img, KERNEL=SYS['KERNEL'])
    R.write_set(wide, 'wide', img2, trigger=TRIGGER, rescue=RESCUE)
    put(base)
    card_make(wide, triggers=R.TRIGGERS)
    code, err = run('write', 'SET', '--card', CARD, '--rescue', '--only', 'customer')
    check('a rescue image limited to /customer, its card\'s set allowing all four with KERNEL differing: refused, nothing written', code == 10 and as_before(base) and 'may not change' in err, err[-200:])


def watchdog_cases(base):
    s = make_set('wd', 'WD1', release_files('wd'))
    put(base)
    wd = WORK + '/watchdog'
    open(wd, 'w').close()
    code, cs, err = calls('write', s, '--watchdog', wd)
    feeds = open(wd).read().split()
    failed = [l for l in err.splitlines() if l.startswith('call ') and ' failed: ' in l]
    check(f'a progress event at each call: one feed per call that succeeds ({len(cs)} calls, {len(failed)} failed)',
          code == 0 and len(feeds) // 2 == len(cs) - len(failed) + 1, f'{len(feeds) // 2} feeds')
    print('failed calls of a normal run:', [l.split(' ', 2)[2][:90] for l in failed])
    put(base)
    open(wd, 'w').close()
    at = [c[0] for c in cs if c[1] == 'write'][5]
    code, err = run('write', s, '--watchdog', wd, fault=f'{at}:stall', timeout=5)
    last = open(wd).read().split()[-1]
    check('a call that stalls feeds nothing more', code is None and int(last) == at - 1, f'last feed after call {last}, stall at {at}')


def record_cases(base):
    top = WORK + '/records'
    rec = os.path.join(R.REPO, 'tools', 'install', 'record.py')

    def rec_run(*a, cut=False):
        env = dict(os.environ, RECORD_CUT='state') if cut else dict(os.environ)
        return subprocess.run([sys.executable, '-I', rec, *a, top, '--local'], capture_output=True, text=True, env=env)
    put(base)
    r = rec_run('capture')
    mac = os.listdir(top)[0]
    p = open(f'{top}/{mac}/prefix.bin', 'rb').read()
    check('the capture in the stock map: prefix.bin is the flash to MISC\'s end', r.returncode == 0 and p == base[:0xF30000], r.stderr[-200:])
    r = rec_run('capture')
    check('the capture is never replaced', r.returncode != 0 and 'never replaced' in r.stderr)
    shutil.rmtree(top)
    load(STOCK + [TAIL])
    put(base)
    with open('/dev/mtd6', 'r+b', buffering=0) as f:
        f.write(base[0xF30000:])
    r = rec_run('capture')
    check('the capture in 7.3\'s map', r.returncode == 0 and open(f'{top}/{mac}/prefix.bin', 'rb').read() == p, r.stderr[-200:])
    r1 = rec_run('complete', cut=True)
    st1 = open(f'{top}/{mac}/state').read().strip()
    r2 = rec_run('complete')
    st2 = open(f'{top}/{mac}/state').read().strip()
    check('--complete cut between its rename and its state; the retry finishes', r1.returncode == 137 and st1 == 'prefix' and r2.returncode == 0 and st2 == 'full' and open(f'{top}/{mac}/nor.bin', 'rb').read() == base, r2.stderr[-200:])
    load(STOCK)
    put(base)


def main():
    global WORK, CARD
    if len(sys.argv) < 3 or os.geteuid() != 0:
        sys.exit(__doc__)
    if mtd_lines():
        sys.exit('model: this computer has MTD devices of its own: the model does not run beside them')
    # the model's mounts its own: the computer's systemd does not take them up, nor do they spread to binds of WORK's
    # file system, either of which holds a mount for a moment and makes the writer's umount busy (EBUSY)
    os.unshare(os.CLONE_NEWNS)
    sh('mount', '--make-rprivate', '/')
    WORK = os.path.abspath(sys.argv[1])
    shutil.rmtree(WORK, ignore_errors=True)
    os.makedirs(WORK + '/sets')
    dumps = sys.argv[2:]
    CARD = sh('losetup', '-f').stdout.strip()
    print('@stall 300', flush=True)
    sh('modprobe', 'jffs2')
    load(STOCK)
    base = open(dumps[0], 'rb').read()
    SYS.update(KERNEL=R.pad(blob(1_939_643), 'KERNEL'), rootfs=R.pad(blob(1_200_000), 'rootfs'),
               miservice=R.pad(blob(2_500_000), 'miservice'))
    try:
        for name, case in (('the gate', gate_cases), ('the maps', map_cases), ('the regions', region_cases),
                           ('the whole /customer', whole_cases), ('the release rule', release_cases),
                           ('the bench card', card_cases), ('the rescue', rescue_cases), ('leg b', armed_cases),
                           ('the watchdog', watchdog_cases),
                           ('the record', record_cases)):
            if name not in os.environ.get('MODEL_ONLY', name) and case is not gate_cases:
                continue
            show(f'{name}')
            r = case(dumps if case is gate_cases else base)
            if case is gate_cases:
                base = r
    finally:
        for m in ('mnt/card', 'mnt/customer', 'cardmnt', 'custmnt'):
            sh('umount', f'{WORK}/{m}', ok=False)
        sh('losetup', '-d', CARD, ok=False)
        unload()
    print(f'{len(fails)} FAIL' + (': ' + '; '.join(fails) if fails else ''))
    return len(fails)


if __name__ == '__main__':
    sys.exit(main())
