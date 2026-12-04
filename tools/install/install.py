#!/usr/bin/env python3
"""Install OpenMicroCam on a YIZHAN 4K camera, or take it back to the stock firmware (docs/INSTALL.md).

usage: install.py dump [OUTDIR] [--card | --serial [--reader DEV] | --complete]
       install.py rescue [--check] --card DIR [--set ID] [--mac MAC]
       install.py restore [--set ID] [--card-dev DEV] [--gate-only] [--test OPTION...]
       install.py compare [--set ID] [--save ID [--write [REGION...]]]
       install.py confirm --set ID
       install.py install [--release R] [--set ID] [--card-dev DEV] [--test OPTION...]
       install.py uninstall [--dump DIR] [-n | --card]
       install.py access
  dump       read this camera's flash into its record, MICROCAM_RECORDS/<MAC>/ (tools/install/record.py): prefix.bin,
             the flash up to the tail (0xF30000), never replaced; then, when OUTDIR (default: MICROCAM_SYSROOT,
             work/dump) holds no dump yet, unpack it there (unpack-dump.py) and compare it with the tested camera's
             (checkparts.py). By default over the USB network through the camera's kernel, device by device, each
             checked against the camera's own second read. --complete (on 1.0, whose kernel shows the tail): the tail
             read twice, nor.bin = prefix.bin + the tail, the state full. --card: the whole flash by U-Boot into a
             file on a microSD card: the first run writes the card's files into work/card/dump, the camera fills
             FLASH.BIN there at power-on, the second run takes that FLASH.BIN back. --serial: the whole flash through
             U-Boot onto the SD card's raw sectors (dump.sh): first without --reader, then with the card in the
             laptop's reader (--reader /dev/sdX)
  rescue     the files for a FAT microSD card's root that put a set back on a camera that does not start: RESCUE.IMG,
             SET/, the trigger files U-Boot runs at power-on. --set: a set the record keeps (sets/<ID>), `capture`
             (the camera before its first install) or a dump file (the stock dump); default the last proven set.
             --check: the card the files were copied onto (DIR its folder), read back from the card against the set
  restore    the job of omc-flash with the capture's set (or --set's): the set staged in the camera's RAM, the
             hand-over (the running system leaves, omc-flash becomes PID 1 with no flash mounted), the regions that
             differ written and read back, the restart. --gate-only: the job ends at its read-only gate, nothing
             written; --test: the hand-over's and the arming's test options (OMC_FAULT=…, OMC_TRACE=… the writer's
             fault hooks); --card-dev: the bench card, given the set through the camera's mount of it (/mnt)
  compare    the camera's four regions read now against a set (default the capture): the blocks that differ in
             each, the regions a job with that set would write; --save keeps the read as a whole set of that id,
             --write the regions its job may change (with none: nothing; the bench's arming test)
  confirm    after the cold-boot check of an install: the camera's `proven` moved to the running release of --set,
             and the set kept as the last proven one
  install    OpenMicroCam 1.0 by the job of omc-flash (as restore): the owner's config.toml, settings.json and shadow
             read from the camera into the record (owner/), the release set R (default 1.0beta) built with them into the
             record's sets/R (tools/install/release.py), then the job writes the regions that differ and restarts;
             --set: a release set the record keeps, as it is. After the cold boot's check: `confirm --set`
  uninstall  the stock firmware's files and bootargs back from the dump (-n: only say what would change); after the
             next boot the camera is stock and the login is the vendor's again. --card: into work/card/stock
  access     the fallback for a camera whose shell takes neither the stock login nor the one of the settings: over the
             serial console (tools/cam/uart.py bridge running) boot once into a shell, set root's password to
             MICROCAM_PASSWORD (the stock one unless set) and put the boot hook in; then `install`
Every step but access, --card and `dump --serial` goes over the camera's USB network with the camera's stock login, or
the one MICROCAM_USER / MICROCAM_PASSWORD set (docs/TOOLS.md); when the camera does not answer there, the step says what
this computer sees of it on USB; when it refuses the login, what the card or the serial console can do instead.
--card writes files for the root of a microSD card (FAT32) into a folder of work/card, emptied first; the user copies
them onto the card. At every power-on the camera's U-Boot runs the card's H161X.bin as a script; ours first overwrites it
in place with DONE.BIN (U-Boot writes only over files of the same size: a file it makes anew is broken), so a card left
in does nothing at the next boot. The dump's script reads the flash into FLASH.BIN; the uninstall's boots
Linux once into OPENMICROCAM/run.sh (camera/card-run.sh), which runs camera/install.sh on the bundle beside it, logs to
OPENMICROCAM/install.log and reboots.
--dump: the unpacked dump of this camera (unpack-dump.py), default $MICROCAM_SYSROOT; settings: docs/TOOLS.md.
"""
import argparse, base64, glob, hashlib, os, re, shutil, socket, subprocess, sys, tempfile, threading, time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(REPO, 'tools', 'cam'))
sys.path.insert(0, os.path.join(REPO, 'tools'))
import hostconf  # noqa: E402
import camlib  # noqa: E402
sys.path.insert(0, HERE)
from checkparts import MTD  # noqa: E402
import record  # noqa: E402
import release  # noqa: E402

RECORDS = hostconf.get('MICROCAM_RECORDS')

PORT = 8004
CAMERA_ROOT = {'rootfs': '', 'miservice': '/config', 'customer': '/customer'}
# the owner's menu settings stay on uninstall: the vendor's application rewrites them at every change
KEEP_ON_UNINSTALL = {'ws.bin'}


def say(msg):
    print(f'[{time.strftime("%H:%M:%S")}] {msg}', flush=True)


def sha(path):
    return hashlib.sha256(open(path, 'rb').read()).hexdigest()


def stock_parts():
    rows = []
    for line in open(os.path.join(HERE, 'stock-parts.tsv')):
        if line.startswith('#') or not line.strip():
            continue
        kind, part, size, digest, need, on = line.rstrip('\n').split('\t')[:6]
        rows.append((kind, part, digest, need.split(','), on))
    return rows


def camera_path(part):
    top, rest = part.split('/', 1)
    return f'{CAMERA_ROOT[top]}/{rest}'


def checkparts(dump, purposes):
    for p in purposes:
        r = subprocess.run([sys.executable, os.path.join(HERE, 'checkparts.py'), dump, '--for', p, '--quiet'],
                           capture_output=True, text=True)
        stops = [l for l in r.stdout.splitlines() if '[STOP' in l]
        if r.returncode != 0:
            print(r.stdout.strip())
            sys.exit(f'install: the dump differs from the tested camera where {p} depends on it (above)')
        for l in r.stdout.splitlines():
            if l.startswith(('DIFFERS', 'missing')) and l not in stops:
                print(l)



def dump_env(dump):
    """U-Boot's environment as the dump has it: env.txt from unpack-dump.py, else straight from nor.bin."""
    p = os.path.join(dump, 'env.txt')
    if os.path.exists(p):
        lines = open(p).read().splitlines()
    else:
        blob = open(os.path.join(dump, 'nor.bin'), 'rb').read()[0x6F000 + 4:0x70000]
        lines = [s.decode('latin-1') for s in blob.split(b'\0\0')[0].split(b'\0') if s]
    return dict(l.partition('=')[::2] for l in lines)


CARD = os.path.join(REPO, 'work', 'card')
CARD_TRIGGER = 'H161X.bin'  # the file U-Boot's sdstar runs: env SdUpgradeImage, the stock value (boot-hook.sh keeps it)
CARD_DONE = 'DONE.BIN'
CARD_DIR = 'OPENMICROCAM'
CARD_END = '% <- this is end of script symbol'
CARD_SCRIPT = 0x4000  # sdstar reads this much of the file as the script
CARD_SIZE = CARD_SCRIPT + 8 + 16  # and the SDK packer's tail: `12345678`, the file's first 16 bytes
CARD_LINE = 511  # U-Boot cuts a command line after this many bytes, silently
CARD_ADDR = '0x21000000'
CARD_INERT = [f'fatload mmc 0 {CARD_ADDR} {CARD_DONE}', f'fatwrite mmc 0 {CARD_ADDR} {CARD_TRIGGER} {CARD_SIZE:#x}']
FLASH_SIZE = 16 << 20
FLASH_PLACEHOLDER = b'OpenMicroCam FLASH.BIN: not written by the camera yet\n'


def rel(path):
    return os.path.relpath(path)


def card_script(lines):
    """The bytes of a file sdstar runs: the U-Boot commands and the end line, padded with 0xFF, then the packer's tail."""
    for l in lines:
        if len(l.encode()) > CARD_LINE or '$' in l or ';' in l:
            sys.exit(f'install: a card script line would not reach U-Boot whole ({len(l.encode())} bytes of at most '
                     f'{CARD_LINE}, no $ or ;): {l}')
    text = ('\n'.join(lines + [CARD_END]) + '\n').encode()
    if len(text) > CARD_SCRIPT:
        sys.exit(f'install: the card script has {len(text)} bytes, U-Boot reads {CARD_SCRIPT}')
    body = text + b'\xff' * (CARD_SCRIPT - len(text))
    return body + b'12345678' + body[:16]


def card_boot(dump, job):
    """The U-Boot line that has the next autoboot start Linux once with OPENMICROCAM/run.sh JOB of the card as PID 1. The
    memory layout comes from the dump's own bootargs: without mmap_reserved U-Boot's bootlogo crashes, and the crash's
    reset saves these temporary bootargs to the flash."""
    have = dict(a.partition('=')[::2] for a in dump_env(dump)['bootargs'].split())
    keep = ['LX_MEM', 'cma', 'mmap_reserved']
    if not all(have.get(k) for k in keep):
        sys.exit(f'install: the dump\'s bootargs lack {", ".join(k for k in keep if not have.get(k))}')
    init = ' && '.join(['mount -t squashfs /dev/mtdblock3 /config', 'cd /config/modules/4.9.227']
                       + [f'insmod {m}.ko' for m in ('mmc_core', 'mmc_block', 'kdrv_sdmmc', 'fat', 'vfat')]
                       + ['sleep 2', 'mount -t vfat /dev/mmcblk0p1 /mnt', f'exec sh /mnt/{CARD_DIR}/run.sh {job}'])
    return (f'setenv bootargs console=ttyS0,115200 root=/dev/mtdblock2 rootfstype=squashfs ro '
            f'{" ".join(f"{k}={have[k]}" for k in keep)} init=/bin/sh -- -c "{init} || reboot -f"')


def card_folder(name, lines):
    """work/card/NAME emptied, with the trigger script of `lines` and DONE.BIN, the inert one of the same size."""
    trigger, done = card_script(lines), card_script([])
    assert len(trigger) == len(done) == CARD_SIZE
    d = os.path.join(CARD, name)
    shutil.rmtree(d, ignore_errors=True)
    os.makedirs(d)
    open(os.path.join(d, CARD_TRIGGER), 'wb').write(trigger)
    open(os.path.join(d, CARD_DONE), 'wb').write(done)
    return d


def card_job(name, job, b, dump):
    """The bundle `b` (moved) and the card's boot into run.sh JOB, into work/card/NAME."""
    d = card_folder(name, CARD_INERT + [card_boot(dump, job)])
    shutil.move(b, os.path.join(d, CARD_DIR))
    shutil.copy(os.path.join(REPO, 'camera', 'card-run.sh'), os.path.join(d, CARD_DIR, 'run.sh'))
    say(f'in {rel(d)}: {CARD_TRIGGER}, {CARD_DONE}, {CARD_DIR}/. With them in the card\'s root the camera runs the {job} '
        f'once at power-on, writes {CARD_DIR}/install.log on the card and reboots')
    print(f'copy {rel(d)} onto the card')
    return 0


def dump_card():
    """The first run: the card's files into work/card/dump, None. The second: the FLASH.BIN the camera filled there."""
    d = os.path.join(CARD, 'dump')
    flash = os.path.join(d, 'FLASH.BIN')
    if os.path.exists(flash):
        if open(flash, 'rb').read(len(FLASH_PLACEHOLDER)) == FLASH_PLACEHOLDER:
            sys.exit(f'dump: {rel(flash)} is the one this tool wrote: the camera did not write it. Copy the files of '
                     f'{rel(d)} into the card\'s root, power the camera on with the card in, let it boot, then '
                     f'copy the card\'s FLASH.BIN back into {rel(d)}')
        return flash
    d = card_folder('dump', ['sf probe 0', f'sf read {CARD_ADDR} 0x0 {FLASH_SIZE:#x}',
                             f'fatwrite mmc 0 {CARD_ADDR} FLASH.BIN {FLASH_SIZE:#x}'] + CARD_INERT)
    with open(flash, 'wb') as f:  # U-Boot writes the flash over it: a file of that size must be there
        f.write(FLASH_PLACEHOLDER + b'\xff' * (FLASH_SIZE - len(FLASH_PLACEHOLDER)))
    say(f'in {rel(d)}: {CARD_TRIGGER}, {CARD_DONE}, FLASH.BIN. With them in the card\'s root the camera writes its whole '
        f'flash into FLASH.BIN at power-on and boots as usual; copy that FLASH.BIN back into {rel(d)} and run this again')
    print(f'copy {rel(d)} onto the card')
    return None


def login_ok():
    try:
        return camlib.sh('true', 15, log=False)[0] == 0
    except Exception:
        return False


SERIAL_DOC = 'docs/SHELL-ACCESS.md'


USB_CAMERA = ('0ac8', '3420')  # the camera on USB, under the stock firmware and under OpenMicroCam
USB_CARD = ('0525', 'a4a5')  # the stock firmware with a microSD card in: a storage gadget, no camera and no network


def usb_ids():
    """The (vendor, product) ids of the USB devices this computer sees."""
    ids = set()
    for vendor in glob.glob('/sys/bus/usb/devices/*/idVendor'):
        try:
            with open(vendor) as v, open(os.path.join(os.path.dirname(vendor), 'idProduct')) as p:
                ids.add((v.read().strip(), p.read().strip()))
        except OSError:
            pass
    return ids


def need_shell(refused):
    """The camera's shell over its USB network with the login in force; else what this computer sees of the camera
    (`refused`: what to do when the camera answers but takes no login)."""
    net = ''
    if not camlib.ping(2):  # this computer's address on the camera's USB network: the interface is new at every camera boot
        net = subprocess.run(['sh', os.path.join(REPO, 'tools', 'cam', 'cam-net.sh')], stdout=subprocess.PIPE, text=True).stdout.strip()
    if login_ok():
        return
    if camlib.ping(2):
        login = (hostconf.get('MICROCAM_USER'), hostconf.get('MICROCAM_PASSWORD'))
        if login == (hostconf.STOCK_USER, hostconf.STOCK_PASSWORD):
            sys.exit(f'install: the camera answers at {camlib.CAM}, but the stock login and password did not work. If you '
                     f'know your camera\'s login and password, set them in MICROCAM_USER and MICROCAM_PASSWORD '
                     f'(docs/TOOLS.md). {refused}')
        sys.exit(f'install: the camera answers at {camlib.CAM}, but the login and password set in MICROCAM_USER / '
                 f'MICROCAM_PASSWORD did not work (docs/TOOLS.md). {refused}')
    usb = usb_ids()
    if USB_CAMERA in usb:
        sys.exit(f'install: the camera is on USB, but {camlib.CAM} does not answer on its network' + (f' ({net}).' if net else '.'))
    if USB_CARD in usb:
        sys.exit(f'install: the camera is on USB as a drive ({":".join(USB_CARD)}): a microSD card is in it. Take the card '
                 f'out and power-cycle the camera.')
    sys.exit(f'install: no camera on USB (no device {":".join(USB_CAMERA)}): check the cable and that the camera is powered on.')


def vendor_udc():
    """Whether the camera runs the vendor's USB controller driver (full-speed receive hangs it: MTU 400 then)."""
    return camlib.sh('[ -d /sys/module/udc_msb250x/parameters ]', 10, log=False)[0] == 0


def set_mtu(mtu):
    camlib.sh(f'ifconfig usb0 mtu {mtu}', 10, log=False)
    iface = camlib.link()
    if iface:
        subprocess.run(['sudo', 'ip', 'link', 'set', iface, 'mtu', str(mtu)], check=False)


def upload(b, where):
    """Every file of the bundle into `where` on the camera (RAM), checked by md5."""
    names = sorted(os.path.relpath(os.path.join(d, f), b) for d, _, fs in os.walk(b) for f in fs)
    want = {n: hashlib.md5(open(os.path.join(b, n), 'rb').read()).hexdigest() for n in names}
    server = subprocess.Popen([sys.executable, '-m', 'http.server', str(PORT), '--bind', camlib.HOST, '-d', b],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        time.sleep(0.5)
        script = (f'rm -rf {where}; mkdir -p {where} && cd {where} || exit 3\n'
                  f'for f in {" ".join(names)}; do mkdir -p $(dirname $f); '
                  f'wget -q -O $f http://{camlib.HOST}:{PORT}/$f || exit 3; done\nmd5sum {" ".join(names)}')
        rc, out = camlib.sh(None, 300, script=script)
    finally:
        server.terminate()
    got = {l.split()[1]: l.split()[0] for l in out.splitlines() if re.match(r'^[0-9a-f]{32}  ', l)}
    if rc != 0 or got != want:
        sys.exit(f'install: the upload failed (exit {rc}): {out.strip()[-300:]}')
    say(f'{len(names)} files on the camera in {where}, md5 checked')


def run_on_camera(cmd, timeout=180):
    rc, out = camlib.sh(cmd, timeout)
    for l in out.splitlines():
        if l.startswith(('ok ', 'FAIL ', 'would: ')) or l.startswith(' ') or rc != 0:
            print('  ' + l)
    return rc


def reboot_and_wait(released, want_microcamd=True):
    say('rebooting')
    camlib.sh('sync; (sleep 1; reboot) >/dev/null 2>&1 & true', 10, log=False)
    t = time.time()
    while time.time() - t < 30 and camlib.ping(1):
        time.sleep(0.5)
    cam = os.path.join(REPO, 'tools', 'cam', 'cam')
    ok = True
    for what, secs in (('up', 120), ('microcamd', 60)) if want_microcamd else (('up', 120),):
        r = subprocess.run([cam, 'wait', what, str(secs)])
        if r.returncode != 0:
            ok = False
            break
    camlib.stream_restore(released)
    return ok


NO_LOGIN = f'Over the serial console `install.py access` gives it the login of the settings, then run this again (how to connect to the console: {SERIAL_DOC}).'


def read_mtd(index, size):
    """/dev/mtd<index> through the camera's kernel, streamed by nc to the laptop and checked against the camera's own
    sha256 of a second read."""
    dev = f'/dev/mtd{index}'
    srv = socket.create_server((camlib.HOST, PORT))
    srv.settimeout(30)
    got, err = bytearray(), []

    def receive():
        try:
            conn, _ = srv.accept()
            with conn:
                conn.settimeout(60)
                while chunk := conn.recv(1 << 16):
                    got.extend(chunk)
        except OSError as e:
            err.append(e)

    t = threading.Thread(target=receive)
    t.start()
    try:
        rc, _ = camlib.sh(f'cat {dev} | nc {camlib.HOST} {PORT}', 600, log=False)
        t.join()
    finally:
        srv.close()
    if err or rc != 0 or len(got) != size:
        sys.exit(f'dump: the transfer of {dev} broke off ({len(got)} of {size} bytes, exit {rc}'
                 f'{", " + str(err[0]) if err else ""}): run it again')
    rc, out = camlib.sh(f'sha256sum {dev}', 600, log=False)
    mine = hashlib.sha256(got).hexdigest()
    if rc != 0 or out.split()[:1] != [mine]:
        sys.exit(f'dump: {dev}: the laptop got sha256 {mine}, the camera reads {out.strip()[:64]}: run it again')
    say(f'{dev}: {size} bytes, the same as the camera\'s own second read')
    return bytes(got)


def dump_network(complete):
    """The camera's MTD devices in either map into its record (record.py): the capture, or with `complete` the tail."""
    rc, proc = camlib.sh('cat /proc/mtd', 10, log=False)
    sizes = [int(m[1], 16) for m in re.finditer(r'^mtd\d+: ([0-9a-f]+) ', proc, re.M)]
    record.check_map(proc)
    if vendor_udc():
        say('the vendor USB driver runs: MTU 400 on both ends for the transfer')
        set_mtu(400)
    released = camlib.stream_release()
    try:
        return (record.record_complete if complete else record.record_capture)(
            RECORDS, proc, lambda i: read_mtd(i, sizes[i]))
    finally:
        camlib.stream_restore(released)


def cmd_dump(a):
    if a.complete:
        need_shell(NO_LOGIN)
        dump_network(True)
        return 0
    if a.card:
        nor = dump_card()
        if not nor:
            return 0  # the card's files are written; the camera fills FLASH.BIN
        rec = record.record_full(RECORDS, open(nor, 'rb').read())
    elif a.serial:
        os.makedirs(a.outdir, exist_ok=True)
        r = subprocess.run([os.path.join(HERE, 'dump.sh'), a.outdir] + ([a.reader] if a.reader else []))
        if r.returncode != 0:
            sys.exit(r.returncode)
        if not a.reader:
            return 0  # the flash is on the card; dump.sh said what comes next
        rec = record.record_full(RECORDS, open(os.path.join(a.outdir, 'nor.bin'), 'rb').read())
    else:
        need_shell('Without a login, take the dump through a microSD card: `install.py dump --card`.')
        rec = dump_network(False)
    if os.path.exists(os.path.join(a.outdir, 'nor.bin')):
        say(f'{rel(a.outdir)} holds an unpacked dump already: it stays')
        return 0
    if subprocess.run([sys.executable, os.path.join(HERE, 'unpack-dump.py'), os.path.join(rec, 'prefix.bin'),
                       a.outdir]).returncode != 0:
        sys.exit(f'install: the capture is in {rel(rec)}, but unpacking it failed (the reason is above); when that is '
                 f'fixed: tools/install/unpack-dump.py {rel(rec)}/prefix.bin {rel(a.outdir)}')
    return subprocess.run([sys.executable, os.path.join(HERE, 'checkparts.py'), a.outdir, '--quiet']).returncode


# ------------------------------------------------------------------------- the 1.0 install's job (omc-flash)
FLASHER = release.FLASHER
TESTS = ['no-sighup', 'sighup-late', 'fail-after-sighup', 'ack-silent', 'fail-after-ack', 'pid1-no-watchdog',
         'umount-fails']
# a test word may also set omc-flash's fault hooks for the job PID 1 runs (crates/omc-flash/src/step.rs)
TEST_ENV = ('OMC_FAULT=', 'OMC_TRACE=')
BENCH = '/mnt'  # where 0.9.x's microcamd mounts the bench card, read-write


def record_dir(mac):
    recs = sorted(os.listdir(RECORDS)) if os.path.isdir(RECORDS) else []
    if mac:
        mac = mac.replace(':', '').lower()
        if mac not in recs:
            sys.exit(f'install: no record of {mac} in {rel(RECORDS)}')
        return os.path.join(RECORDS, mac)
    if len(recs) != 1:
        sys.exit(f'install: {len(recs)} camera records in {rel(RECORDS)}: name one with --mac'
                 if recs else 'install: no camera record: `install.py dump` first')
    return os.path.join(RECORDS, recs[0])


def set_for(rec, which, build):
    """A set the laptop keeps in the record's sets/: by id, `capture` (the camera's capture), or a dump file (the stock
    dump); with none named, the last proven one."""
    sets = os.path.join(rec, 'sets')
    if which is None:
        proven = os.path.join(rec, 'proven')
        if not os.path.exists(proven):
            sys.exit('install: no proven set yet: name one with --set (`capture`: the camera before its first install)')
        which = open(proven).read().strip()
    if which == 'capture' or os.path.isfile(which):
        data = open(os.path.join(rec, 'prefix.bin') if which == 'capture' else which, 'rb').read()[:record.PREFIX]
        sid = 'capture' if which == 'capture' else 'dump-' + hashlib.sha256(data).hexdigest()[:8]
        out = os.path.join(sets, sid)
        rescue = os.path.join(build, 'kernel-out', 'rescue.img')
        if not os.path.exists(rescue):
            sys.exit(f'install: no rescue image {rescue}: kernel/build.sh DIR rescue, then --build DIR')
        rescue = open(rescue, 'rb').read()
        kept = os.path.join(out, 'RESCUE.IMG')
        # a set made from the flash carries the build's rescue: made again when that changed
        if not os.path.exists(kept) or open(kept, 'rb').read() != rescue:
            release.capture_set(out, release.regions_of(data), rescue, sid)
            say(f'the set {sid} made in {rel(out)} with the rescue of {rel(build)}')
        return out
    out = os.path.join(sets, which)
    if not os.path.exists(os.path.join(out, 'manifest')):
        sys.exit(f'install: no set {which} in {rel(sets)}')
    return out


def files_of(top):
    """Every file under `top`, its path relative to it, sorted (a set's release/ is nested)."""
    return sorted(os.path.relpath(os.path.join(d, f), top) for d, _, fs in os.walk(top) for f in fs)


def card_read(path):
    """A file of a card mounted on this computer, read from the card: synced, its cached pages dropped first."""
    with open(path, 'rb') as f:
        os.fsync(f.fileno())
        os.posix_fadvise(f.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)
        return f.read()


def cmd_rescue(a):
    set_dir = set_for(record_dir(a.mac), a.set, a.build)
    if a.check:
        # the card the user copied the files onto, read back: the contract U-Boot and the rescue hold it to, the set
        image = card_read(os.path.join(a.card, 'RESCUE.IMG'))
        if image != open(os.path.join(set_dir, 'RESCUE.IMG'), 'rb').read():
            sys.exit(f'install: {a.card}/RESCUE.IMG is not the set\'s rescue image')
        for t in release.TRIGGERS:
            if card_read(os.path.join(a.card, t)) != open(os.path.join(set_dir, 'trigger.bin'), 'rb').read():
                sys.exit(f'install: {a.card}/{t} is not the set\'s trigger script')
            release.check_rescue(image, card_read(os.path.join(a.card, t)))
        names = [n for n in files_of(set_dir) if n != 'RESCUE.IMG']
        if files_of(os.path.join(a.card, 'SET')) != names or any(
                card_read(os.path.join(a.card, 'SET', n)) != open(os.path.join(set_dir, n), 'rb').read() for n in names):
            sys.exit(f'install: {a.card}/SET is not the set {os.path.basename(set_dir)}')
        say(f'the card in {a.card} carries the set {os.path.basename(set_dir)} and its rescue, read back from the card')
        return 0
    release.card_files(a.card, set_dir, open(os.path.join(set_dir, 'RESCUE.IMG'), 'rb').read(),
                       open(os.path.join(set_dir, 'trigger.bin'), 'rb').read())
    os.unlink(os.path.join(a.card, 'SET', 'RESCUE.IMG'))
    # what was written, read back: the card's contract and the set
    image = open(os.path.join(a.card, 'RESCUE.IMG'), 'rb').read()
    for t in release.TRIGGERS:
        release.check_rescue(image, open(os.path.join(a.card, t), 'rb').read())
    if any(open(os.path.join(a.card, 'SET', n), 'rb').read() != open(os.path.join(set_dir, n), 'rb').read()
           for n in files_of(os.path.join(a.card, 'SET'))):
        sys.exit(f'install: {rel(a.card)}/SET reads back different from the set')
    say(f'in {rel(a.card)}: RESCUE.IMG, SET/, {", ".join(release.TRIGGERS)}: copy them onto the card\'s root (FAT), '
        f'then check the card: install.py rescue --check --card <the card\'s folder>' + (f' --set {a.set}' if a.set else ''))
    return 0


def camera_log(pattern):
    """The lines of every boot the camera's log keeps before this one."""
    r = subprocess.run([os.path.join(REPO, 'tools', 'cam', 'cam'), 'log', '--prev', 'all', '--grep', pattern],
                       capture_output=True, text=True)
    return r.stdout


def card_put(set_dir, dev, url):
    """The bench card carrying the job's set, under the job's lock (after `prepare`): the card proved inert by the
    writer (its root directory read from the card, any case), then RESCUE.IMG and SET/ written through the running
    system's mount of it, each file's sha256 read back from the card, synced."""
    release.check_rescue(open(os.path.join(set_dir, 'RESCUE.IMG'), 'rb').read(),
                         open(os.path.join(set_dir, 'trigger.bin'), 'rb').read())
    rc, out = camlib.sh(f'grep -q "^{dev} {BENCH} " /proc/mounts', 10, log=False)
    if rc != 0:
        sys.exit(f'install: the bench card {dev} is not mounted at {BENCH} on the camera')
    rc, out = camlib.sh(f'/tmp/omc.lock/omc-flash inert {dev}', 30, log=False)
    if rc != 0:
        sys.exit(f'install: the bench card is not inert: {out.strip()}')
    files = {'RESCUE.IMG': os.path.join(set_dir, 'RESCUE.IMG')}
    for n in files_of(set_dir):
        if n != 'RESCUE.IMG':
            files[f'SET/{n}'] = os.path.join(set_dir, n)
    t = time.time()
    # the job's server serves the set's files by their paths in the set
    script = f'rm -rf {BENCH}/SET && mkdir {BENCH}/SET || exit 3\n' + ''.join(
        f'mkdir -p $(dirname {BENCH}/{n}) && wget -q -O {BENCH}/{n} {url}/{n.removeprefix("SET/")} || exit 3\n'
        for n in files) + 'sync\n' + \
        f'cd {BENCH} && sha256sum ' + ' '.join(files) + '\n'
    rc, out = camlib.sh(None, 300, script=script, log=False)
    got = dict(reversed(l.split()) for l in out.splitlines() if len(l.split()) == 2)
    bad = [n for n, src in files.items() if got.get(n) != sha(src)]
    if rc != 0 or bad:
        sys.exit(f'install: the bench card did not take the set (exit {rc}; differ: {", ".join(bad)})')
    say(f'the bench card carries the set: {len(files)} files read back in {time.time() - t:.1f} s')


def undo():
    """The job's lock and tmpfs given back on the camera (omc-flash undo), or what to do when it does not answer."""
    try:
        print(camlib.sh('/tmp/omc.lock/omc-flash undo', 30, log=False)[1].strip())
    except Exception as e:
        print(f'install: the undo did not run ({e}): the camera keeps /tmp/omc.lock until '
              f'/tmp/omc.lock/omc-flash undo runs there or it reboots')


def run_job(set_dir, mode, card, tests):
    """The job on the camera: omc-flash prepared (the lock, its tmpfs), the set staged in /tmp/omc/job, then the
    hand-over; PID 1 runs `mode` (gate: the read-only gate alone; write) and restarts. The laptop follows the job's
    log until the camera leaves USB, then, when the camera is back, reads the job's lines in its log, through every boot
    since the job's start; when no log kept them, the flash (flash_end)."""
    for t in tests:
        if t not in TESTS and not t.startswith(TEST_ENV):
            sys.exit(f'install: no test option {t} (of {", ".join(TESTS)}, {", ".join(t + "…" for t in TEST_ENV)})')
    release.check_flasher()
    need_shell(NO_LOGIN)
    serve = tempfile.mkdtemp(prefix='omc-job-')
    names = files_of(set_dir)
    for n in names:
        os.makedirs(os.path.dirname(os.path.join(serve, n)), exist_ok=True)
        os.symlink(os.path.join(set_dir, n), os.path.join(serve, n))
    os.symlink(FLASHER, os.path.join(serve, 'omc-flash'))
    if tests:
        open(os.path.join(serve, 'test'), 'w').write(' '.join(tests) + '\n')
        names.append('test')
    released = camlib.stream_release()
    server = subprocess.Popen([sys.executable, '-m', 'http.server', str(PORT), '--bind', camlib.HOST, '-d', serve],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    url = f'http://{camlib.HOST}:{PORT}'
    try:
        time.sleep(0.5)
        if vendor_udc():
            set_mtu(400)
        me = f'/tmp/omc-flash.{os.getpid()}.{int(time.time())}'
        try:
            rc, out = camlib.sh(f'wget -q -O {me} {url}/omc-flash && chmod +x {me} && {me} prepare', 60, log=False)
        except Exception as e:
            rc, out = None, f'the reply to prepare was lost: {e}'
        print(out.strip())
        if rc != 0:
            # the lock is this job's when its owner names this program: then it is given back
            try:
                ours = camlib.sh(f'rm -f {me}; cat /tmp/omc.lock/owner 2>/dev/null', 20, log=False)[1].strip() == \
                    os.path.basename(me)
            except Exception as e:
                sys.exit(f'install: the job was not prepared, and the camera does not answer ({e}): if '
                         f'/tmp/omc.lock/owner on it names {os.path.basename(me)}, run /tmp/omc.lock/omc-flash undo there')
            if ours:
                undo()
            sys.exit(f'install: the job was not prepared (exit {rc})')
        # from `prepare` to the hand-over the job holds the lock: any failure here gives it back
        try:
            if card:
                card_put(set_dir, card, url)
            script = ('cd /tmp/omc/job || exit 3\n' + ''.join(
                f'mkdir -p $(dirname {n}) && wget -q -O {n} {url}/{n} || exit 3\n' for n in names))
            t = time.time()
            rc, out = camlib.sh(None, 300, script=script, log=False)
            if rc != 0:
                sys.exit(f'install: the set did not come to the camera (exit {rc}): {out.strip()[-300:]}')
        except BaseException:
            undo()
            raise
        say(f'{len(names)} files of the set in /tmp/omc/job in {time.time() - t:.1f} s')
    finally:
        server.terminate()
        shutil.rmtree(serve)
    args = f'{mode}' + (f' --card {card}' if card else '')
    try:
        camlib.sh(f'/tmp/omc.lock/omc-flash handover {args} > /tmp/omc.lock/log 2>&1 < /dev/null &', 10, log=False)
    except Exception as e:
        # the hand-over started when its log is there, or when the camera has left USB (its SIGQUIT drops the
        # session); else the job is given back
        try:
            started = camlib.sh('test -e /tmp/omc.lock/log', 20, log=False)[0] == 0
        except Exception:
            started = True
        if not started:
            undo()
            camlib.stream_restore(released)
            sys.exit(f'install: the hand-over was not sent ({e}): the job given back')
    say(f'the hand-over started ({args}{", test " + " ".join(tests) if tests else ""})')
    shown, t = 0, time.time()
    while time.time() - t < 300:
        # the undo removes the lock with the log: the job's lines are in the kernel log too
        try:
            rc, out = camlib.sh('cat /tmp/omc.lock/log 2>/dev/null || { echo __GONE__; dmesg | grep omc-flash; }', 5,
                                log=False)
        except camlib.Gone:
            break
        if rc != 0:
            break
        lines = out.splitlines()
        if '__GONE__' in lines:
            lines = [l.split('] ', 1)[-1].lstrip('> ') for l in lines[lines.index('__GONE__') + 1:]]
            lines = lines[next((i for i in range(len(lines) - 1, -1, -1) if 'the set ' in lines[i] and 'staged' in lines[i]), 0):]
            shown = min(shown, len(lines))
        for l in lines[shown:]:
            print('  ' + l)
        shown = len(lines)
        if '__GONE__' in out:
            camlib.stream_restore(released)
            say('the job stopped before SIGQUIT' + ('; the system is as it was' if 'the lock removed' in out else
                                                    ': its undo did not finish (the lines above)'))
            return 10
        time.sleep(1)
    say('the camera left USB: waiting for it to come back')
    up = subprocess.run([os.path.join(REPO, 'tools', 'cam', 'cam'), 'wait', 'up', '240']).returncode == 0
    camlib.stream_restore(released)
    if not up:
        sys.exit('install: the camera did not come back within 4 min')
    # the job's lines from its start on, through every boot after it (the armed card's rescue, its retries)
    lines = camera_log('omc-flash|reboot').splitlines()
    start = [i for i, l in enumerate(lines) if f'job {os.path.basename(me)}: ' in l]
    if not start:
        # the job ran on a system without our log (the stock firmware) or booted into one: the flash is its end
        return flash_end(set_dir)
    print('\n'.join(lines[start[-1]:]))
    # the job's end is its restart line: `restart (0)` a job done, any other code its refusal or failure
    end = [m.group(1) for l in lines[start[-1]:] for m in [re.search(r'restart \((-?\d+)\)', l)] if m]
    if not end:
        sys.exit('install: the camera is back, but its log holds no end of the job (no restart line)')
    if end[-1] != '0':
        sys.exit(f'install: the job ended with {end[-1]} (the lines above)')
    say('the job ended: done (restart 0)')
    return 0


def read_regions(regions):
    """The camera's regions read now."""
    rc, proc = camlib.sh('cat /proc/mtd', 10, log=False)
    index = {m[3]: (int(m[1]), int(m[2], 16)) for m in re.finditer(r'^mtd(\d+): ([0-9a-f]+) [0-9a-f]+ "([^"]*)"', proc, re.M)}
    record.check_map(proc)
    if vendor_udc():
        set_mtu(400)
    released = camlib.stream_release()
    try:
        return {r: read_mtd(*index[r]) for r in regions}
    finally:
        camlib.stream_restore(released)


def differing(set_dir, now):
    """The regions read against the set: the blocks that differ in each, said; the regions that differ."""
    files = {l.split()[1]: l.split()[2] for l in open(os.path.join(set_dir, 'manifest')) if l.startswith('image ')}
    differ = []
    for r, data in now.items():
        want = open(os.path.join(set_dir, files[r]), 'rb').read() if r in files else b''
        blocks = [i for i in range(0, len(data), release.BLOCK) if data[i:i + release.BLOCK] != want[i:i + release.BLOCK]]
        say(f'{r}: {len(blocks)} of {len(data) // release.BLOCK} blocks differ from {os.path.basename(set_dir)}')
        if blocks:
            differ.append(r)
    return differ


def flash_end(set_dir):
    """The end of a job whose lines no log kept: the image regions read against the set. The writer writes /customer
    first, so equal image regions are a job that went past it; /customer itself is the booted system's (the stock
    one writes it at every boot)."""
    say('the camera\'s log holds no line of this job: its end is read from the flash')
    differ = differing(set_dir, read_regions([r for r in release.REGIONS if r != 'customer']))
    if differ:
        sys.exit(f'install: the job did not end: {", ".join(differ)} differ from the set')
    say('the job ended: the image regions equal the set (/customer is the booted system\'s, not compared)')
    return 0


def cmd_compare(a):
    """The four regions read from the camera now, against a set: the blocks that differ in each. --save keeps the read
    as a whole set (the arming test's capture taken just before)."""
    rec = record_dir(a.mac)
    set_dir = set_for(rec, a.set or 'capture', a.build)
    need_shell(NO_LOGIN)
    now = read_regions(release.REGIONS)
    differ = differing(set_dir, now)
    say(f'regions that differ: {", ".join(differ) or "none"}')
    if a.save:
        out = os.path.join(rec, 'sets', a.save)
        if os.path.exists(out):
            sys.exit(f'install: the set {a.save} exists already')
        release.capture_set(out, now, open(os.path.join(set_dir, 'RESCUE.IMG'), 'rb').read(), a.save, a.write)
        say(f'the read kept as the set {a.save} in {rel(out)}')
    return 0


def cmd_restore(a):
    """The camera's capture (or the set named) written by the job: the way back from 1.0."""
    set_dir = set_for(record_dir(a.mac), a.set or 'capture', a.build)
    return run_job(set_dir, 'gate' if a.gate_only else 'write', a.card_dev, a.test or [])


def cmd_confirm(a):
    """After the cold-boot check: `proven` on the camera moved to the running release, when it is exactly the set's
    release (the set's manifest given to omc-flash), then the set marked proven on the laptop."""
    rec = record_dir(a.mac)
    set_dir = set_for(rec, a.set, a.build)
    if not any(l.startswith('release ') for l in open(os.path.join(set_dir, 'manifest'))):
        sys.exit(f'install: {a.set} is a whole set: there is no release to confirm')
    release.check_flasher()
    need_shell(NO_LOGIN)
    me = f'/tmp/omc-flash.{os.getpid()}'
    upload_one(FLASHER, me)
    upload_one(os.path.join(set_dir, 'manifest'), f'{me}.set/manifest')
    rc, out = camlib.sh(f'{me} confirm {me}.set; e=$?; rm -rf {me} {me}.set; exit $e', 60, log=False)
    print(out.strip())
    if rc != 0:
        sys.exit(f'install: the camera did not confirm the set {a.set} (exit {rc})')
    record.write_new(os.path.join(rec, 'proven'), f'{a.set}\n'.encode(), 0o644)
    say(f'the set {a.set} is the proven one')
    return 0


def upload_one(local, remote):
    serve = tempfile.mkdtemp(prefix='omc-one-')
    os.symlink(local, os.path.join(serve, 'f'))
    server = subprocess.Popen([sys.executable, '-m', 'http.server', str(PORT), '--bind', camlib.HOST, '-d', serve],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        time.sleep(0.5)
        rc, out = camlib.sh(f'mkdir -p $(dirname {remote}) && wget -q -O {remote} http://{camlib.HOST}:{PORT}/f && '
                            f'chmod +x {remote}', 60, log=False)
    finally:
        server.terminate()
        shutil.rmtree(serve)
    if rc != 0:
        sys.exit(f'install: {remote} did not come to the camera: {out.strip()}')


# where the owner's files are: on 0.9.x (4.9, its config.toml's [paths] settings by default; the login the owner set,
# else the stock root's) and on 1.0
OWNER_AT = {'4.9': {'config.toml': '/customer/microcam/config.toml', 'settings.json': '/customer/microcam/settings.json',
                    'shadow': '/customer/shadow.custom /etc/shadow'},
            '1.0': {n: f'/customer/{n}' for n in release.OWNER_FILES}}


def owner_save(rec):
    """The owner's files the camera holds, read into a new owner/<time> of the record; its path."""
    rc, kv = camlib.sh('uname -r', 10, log=False)
    at = OWNER_AT['4.9' if kv.strip().startswith('4.9.') else '1.0']
    rc, out = camlib.sh(''.join(f'echo "@{n}"; for p in {p}; do [ -f $p ] && base64 $p && break; done\n'
                                for n, p in at.items()), 30, log=False)
    if rc not in (0, 1):
        sys.exit(f'install: the owner\'s files did not read (exit {rc})')
    files, name = {}, None
    for l in out.splitlines():
        if l.startswith('@'):
            name = l[1:]
            files[name] = ''
        elif name:
            files[name] += l.strip()
    d = os.path.join(rec, 'owner', time.strftime('%Y%m%d-%H%M%S'))
    os.makedirs(d)
    for n, b64 in files.items():
        if b64:
            open(os.path.join(d, n), 'wb').write(base64.b64decode(b64))
    say(f'the owner\'s files into {rel(d)}: {", ".join(sorted(os.listdir(d))) or "none"}')
    return d


def cmd_install(a):
    """1.0 by the job: the owner's files saved, the release set built with them (or the one named), written."""
    rec = record_dir(a.mac)
    if a.set:
        set_dir = set_for(rec, a.set, a.build)
    else:
        need_shell(NO_LOGIN)
        owner = owner_save(rec)
        set_dir = os.path.join(rec, 'sets', a.release)
        if os.path.exists(set_dir):
            sys.exit(f'install: the set {a.release} exists already in {rel(set_dir)}: name it with --set, or another --release')
        r = subprocess.run([sys.executable, os.path.join(HERE, 'release.py'), 'set', set_dir, '--release', a.release,
                            '--owner', owner, '--build', a.build])
        if r.returncode:
            sys.exit(f'install: the release set did not build (exit {r.returncode})')
    if not any(l.startswith('release ') for l in open(os.path.join(set_dir, 'manifest'))):
        sys.exit(f'install: {os.path.basename(set_dir)} is a whole set: `restore --set` writes it')
    return run_job(set_dir, 'write', a.card_dev, a.test or [])


def cmd_uninstall(a):
    dump = a.dump
    if not a.card:
        need_shell(NO_LOGIN)
        if camlib.sh('[ -b /dev/mmcblk0 ]', 10, log=False)[0] == 0:
            sys.exit('uninstall: a microSD card is in the camera. The stock firmware shows a camera with a card in only as '
                     'a USB drive, without the network this installer works over. Take the card out, then run uninstall '
                     'again.')
    b = tempfile.mkdtemp(prefix='microcam-stock-')
    shutil.copy(os.path.join(REPO, 'camera', 'install.sh'), b)
    with open(os.path.join(b, 'stock.sha256'), 'w') as f:
        for kind, part, digest, need, on in stock_parts():
            if kind == 'file' and part == 'customer/demo.sh':
                f.write(f'{digest}  /customer/demo.sh\n')
    open(os.path.join(b, 'bootargs.stock'), 'w').write(dump_env(dump)['bootargs'])
    croot = os.path.join(dump, 'customer')
    files = sorted(os.path.relpath(os.path.join(d, f), croot) for d, _, fs in os.walk(croot) for f in fs)
    open(os.path.join(b, 'stock.list'), 'w').write(''.join(f + '\n' for f in files))
    if a.card:  # the camera is not asked: every file goes, and install.sh skips those already the same
        restore = [f for f in files if f not in KEEP_ON_UNINSTALL]
    else:  # which of the dump's /customer files the camera lacks or holds changed (a link install.sh made is not the file)
        rc, out = camlib.sh(None, 60, script=''.join(f'echo "@{f} $([ -L \'/customer/{f}\' ] || sha256sum \'/customer/{f}\' 2>/dev/null | cut -c1-64)"\n' for f in files))
        there = dict(re.match(r'^@(\S+) ?([0-9a-f]{64})?$', l.strip()).groups() for l in out.splitlines() if l.startswith('@'))
        restore = [f for f in files if f not in KEEP_ON_UNINSTALL and there.get(f) != sha(os.path.join(croot, f))]
    for f in restore + ['demo.sh']:
        os.makedirs(os.path.dirname(os.path.join(b, 'stock', f)), exist_ok=True)
        shutil.copy(os.path.join(croot, f), os.path.join(b, 'stock', f))
    if a.card:
        return card_job('stock', 'uninstall', b, dump)
    say(f'stock files to put back: {", ".join(restore) or "none"}')
    # the flash regions our install never writes: a difference there needs restore-region.sh over the serial console
    r = subprocess.run([sys.executable, os.path.join(HERE, 'checkparts.py'), '--camera', '--quiet'], capture_output=True, text=True)
    regions = [l for l in r.stdout.splitlines() if l.startswith(('DIFFERS', 'missing')) and '@0x' in l]
    say('flash regions: ' + ('; '.join(regions) + ' — restore them with restore-region.sh' if regions else 'all as in the dump'))
    released = camlib.stream_release()
    try:
        upload(b, '/tmp/microcam-stock')
        rc = run_on_camera('sh /tmp/microcam-stock/install.sh uninstall /tmp/microcam-stock' + (' -n' if a.n else ''), 300)
    finally:
        shutil.rmtree(b)
    if rc != 0:
        camlib.stream_restore(released)
        sys.exit('uninstall: stopped at the step above')
    if a.n:
        camlib.stream_restore(released)
        return 0
    say('rebooting into the stock firmware; the login is the vendor\'s from now on')
    camlib.sh('sync; (sleep 1; reboot) >/dev/null 2>&1 & true', 10, log=False)
    camlib.stream_restore(released)
    return 0


def uart(text, wait=2.0, until=None, every=None):
    cmd = [sys.executable, os.path.join(REPO, 'tools', 'cam', 'uart.py'), 'send', text, '-w', str(wait)]
    if until:
        cmd += ['--until', until]
    if every:
        cmd += ['--every', str(every)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    return r.returncode, r.stdout


def uart_file(local, remote):
    """A file to the camera's shell over the serial console: base64 lines appended, then decoded."""
    data = base64.b64encode(open(local, 'rb').read()).decode()
    uart(f'rm -f {remote}.b64')
    for i in range(0, len(data), 64):
        rc, _ = uart(f'echo {data[i:i + 64]} >> {remote}.b64', 3, r'^/ # |# $')
        if rc != 0:
            sys.exit(f'access: the serial console stopped answering at {remote}')
    want = hashlib.md5(open(local, 'rb').read()).hexdigest()
    rc, out = uart(f'base64 -d {remote}.b64 > {remote} && rm {remote}.b64 && md5sum {remote}', 5, want)
    if rc != 0:
        sys.exit(f'access: {remote} did not arrive whole')


def cmd_access(a):
    pw = hostconf.get('MICROCAM_PASSWORD')
    if not pw:
        sys.exit('access: MICROCAM_PASSWORD is set empty: unset it for the stock password, or set your own')
    line = subprocess.run(['openssl', 'passwd', '-6', '-stdin'], input=pw, capture_output=True, text=True, check=True).stdout.strip()
    b = tempfile.mkdtemp(prefix='microcam-access-')
    open(os.path.join(b, 'shadow.line'), 'w').write(f'root:{line}:19000:0:99999:7:::\n')
    with open(os.path.join(b, 'stock.sha256'), 'w') as f:
        for kind, part, digest, need, on in stock_parts():
            if part == 'customer/demo.sh':
                f.write(f'{digest}  /customer/demo.sh\n')
    if subprocess.run([sys.executable, os.path.join(REPO, 'tools', 'cam', 'uart.py'), 'uboot']).returncode != 0:
        sys.exit('access: no U-Boot prompt (is `uart.py bridge` running, the adapter on the console pads?)')
    # one boot into a shell, from RAM: U-Boot's environment is not saved
    uart('setenv bootargs ${bootargs} init=/bin/sh', 2)
    if uart('run bootcmd', 60, r'(^/ # |# $)')[0] != 0:
        sys.exit('access: no shell after the boot')
    time.sleep(3)
    say('in the shell; mounting the flash partitions')
    uart('mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t squashfs /dev/mtdblock3 /config; '
         'mount -t jffs2 mtd:customer /customer; mkdir -p /tmp/a /customer/microcam', 5)
    for name in ('install.sh', 'boot-hook.sh'):
        uart_file(os.path.join(REPO, 'camera', name), f'/tmp/a/{name}' if name == 'install.sh' else f'/customer/microcam/{name}')
    for name in ('shadow.line', 'stock.sha256'):
        uart_file(os.path.join(b, name), f'/tmp/a/{name}')
    shutil.rmtree(b)
    rc, out = uart('sh /tmp/a/install.sh access /tmp/a && sh /tmp/a/install.sh demo /tmp/a && sync && echo ACCESS_DONE', 30,
                   '^ACCESS_DONE|^FAIL')
    print('\n'.join(l for l in out.splitlines() if l.startswith(('ok ', 'FAIL '))))
    if rc != 0 or 'ACCESS_DONE' not in out:
        sys.exit('access: the camera-side step failed (above); the camera boots as before')
    uart('reboot -f', 2)
    say('done; the camera boots its own firmware with the login of the settings. Next: install.py install')
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    sub = ap.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('dump')
    p.add_argument('outdir', nargs='?', default=hostconf.get('MICROCAM_SYSROOT'))
    p.add_argument('--card', action='store_true', help='through U-Boot into FLASH.BIN on a microSD card (work/card/dump)')
    p.add_argument('--serial', action='store_true', help='through U-Boot onto the SD card, over the serial console')
    p.add_argument('--reader', help='with --serial: the card\'s block device in the laptop\'s reader, for the second part')
    p.add_argument('--complete', action='store_true', help='on 1.0: the tail into the record (nor.bin, the state full)')
    sub.add_parser('access')
    build = os.path.dirname(hostconf.get('KTREE'))
    p = sub.add_parser('rescue')
    p.add_argument('--card', required=True, help='the folder for the card\'s root, emptied first; with --check the card\'s')
    p.add_argument('--check', action='store_true', help='the card the files were copied onto, read back against the set')
    p.add_argument('--set', help='a kept set\'s id, `capture`, or a dump file; default: the last proven set')
    p.add_argument('--mac')
    p.add_argument('--build', default=build)
    p = sub.add_parser('restore')
    p.add_argument('--set', help='default: the camera\'s capture (`capture`); a dump file: the stock dump')
    p.add_argument('--mac')
    p.add_argument('--build', default=build)
    p.add_argument('--card-dev', help='the bench card in the camera\'s slot (/dev/mmcblk0p1), carrying the set')
    p.add_argument('--gate-only', action='store_true', help='the job ends at its read-only gate: nothing written')
    p.add_argument('--test', nargs='+', help=f'test options of the hand-over: {" ".join(TESTS)}')
    p = sub.add_parser('compare')
    p.add_argument('--set', help='default: the camera\'s capture (`capture`)')
    p.add_argument('--save', help='keep the read as a whole set of this id')
    p.add_argument('--write', nargs='*', help='with --save: the regions its job may change (none: nothing may change)')
    p.add_argument('--mac')
    p.add_argument('--build', default=build)
    p = sub.add_parser('confirm')
    p.add_argument('--set', required=True, help='the set installed and checked')
    p.add_argument('--mac')
    p.add_argument('--build', default=build)
    p = sub.add_parser('install')
    p.add_argument('--release', default='1.0beta', help='the release id of the set built (default 1.0beta)')
    p.add_argument('--set', help='a release set the record keeps, written as it is')
    p.add_argument('--mac')
    p.add_argument('--build', default=build)
    p.add_argument('--card-dev', help='the bench card in the camera\'s slot (/dev/mmcblk0p1), carrying the set')
    p.add_argument('--test', nargs='+', help=f'test options of the hand-over: {" ".join(TESTS)}')
    p = sub.add_parser('uninstall')
    p.add_argument('--dump', default=hostconf.get('MICROCAM_SYSROOT'))
    p.add_argument('--card', action='store_true', help='the files for a microSD card into work/card/stock')
    p.add_argument('-n', action='store_true', help='only say what would change')
    a = ap.parse_args()
    if a.cmd == 'dump' and a.reader and not a.serial:
        sys.exit('install: --reader belongs to the serial dump (--serial)')
    if a.cmd == 'dump' and a.card and a.serial:
        sys.exit('install: --card and --serial are two ways of the dump: one of them')
    if a.cmd == 'uninstall' and a.card and a.n:
        sys.exit('install: the card always runs the whole step and reboots: no -n with --card')
    if a.cmd == 'uninstall' and (not a.dump or not os.path.isdir(a.dump)):
        sys.exit(f'install: no unpacked dump in {a.dump}: `install.py dump` first, or name one (--dump or MICROCAM_SYSROOT)')
    return {'dump': cmd_dump, 'install': cmd_install, 'uninstall': cmd_uninstall, 'access': cmd_access,
            'rescue': cmd_rescue, 'restore': cmd_restore, 'compare': cmd_compare, 'confirm': cmd_confirm}[a.cmd](a)


if __name__ == '__main__':
    sys.exit(main())
