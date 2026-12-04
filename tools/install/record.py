#!/usr/bin/env python3
"""The laptop's record of a camera's flash: the capture before the first install, completed with the tail on 1.0.

usage: record.py capture TOP --local      (the model test: the MTD devices of this computer)
       record.py complete TOP --local
A record is TOP/<MAC>/, the MAC from U-Boot's environment (`ethaddr`), which names the record; it does not prove the
unit. capture: the MTD devices in either map (the stock one, or 7.3's with `tail`) read; prefix.bin = the flash from 0
to 0xF30000 (BOOT … MISC), its sha256 in prefix.sha256, read only, never replaced; the state `prefix`. complete (on
1.0, 7.3's map): the live BOOT and MISC equal prefix.bin's, `tail` read twice and equal, nor.bin = prefix.bin + the
tail written to a new file, fsynced, its first 0xF30000 bytes checked against prefix.sha256, renamed into place, the
directory fsynced, and only then the state `full` (a new file, fsynced, renamed). A retry that finds nor.bin with the
state still `prefix` checks it against prefix.sha256 and a new read of the tail, then writes the state.
install.py dump reads the camera's devices over its USB network and records them the same way (record_capture); a
whole flash read by U-Boot (`dump --card`, `--serial`) is recorded at once with the state `full` (record_full).
"""
import hashlib, os, re, sys

PREFIX = 0xF30000
STOCK = [('BOOT', 0x70000), ('KERNEL', 0x210000), ('rootfs', 0x200000), ('miservice', 0x400000),
         ('customer', 0x610000), ('MISC', 0xA0000)]
TAIL = ('tail', 0xD0000)


def check_map(proc_mtd):
    """The partitions of /proc/mtd as [(name, size)], one of the two maps, or an exit."""
    got = [(m[2], int(m[1], 16)) for m in re.finditer(r'^mtd\d+: ([0-9a-f]+) [0-9a-f]+ "([^"]*)"', proc_mtd, re.M)]
    if got not in (STOCK, STOCK + [TAIL]):
        sys.exit(f'record: the flash\'s map is neither of the two known: {got}')
    return got


def mac_of(prefix):
    env = prefix[0x6F004:0x70000].split(b'\0\0')[0].split(b'\0')
    for kv in env:
        if kv.startswith(b'ethaddr='):
            return kv[8:].decode().replace(':', '').lower()
    sys.exit('record: no ethaddr in U-Boot\'s environment')


def write_new(path, data, mode=0o444):
    """A new file beside `path`, fsynced, renamed into place, the directory fsynced."""
    tmp = path + '.new'
    with open(tmp, 'wb') as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
    os.chmod(tmp, mode)
    os.rename(tmp, path)
    d = os.open(os.path.dirname(path), os.O_RDONLY)
    os.fsync(d)
    os.close(d)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def record_capture(top, proc_mtd, read):
    """read(index) → the bytes of /dev/mtd<index>."""
    parts = check_map(proc_mtd)
    boot = read(0)
    rec = os.path.join(top, mac_of(boot + bytes(PREFIX)))
    if os.path.exists(os.path.join(rec, 'prefix.bin')):
        sys.exit(f'record: {rec} already holds a capture: it is never replaced')
    prefix = boot + b''.join(read(i) for i in range(1, len(STOCK)))
    if len(prefix) != PREFIX:
        sys.exit(f'record: read {len(prefix)} bytes of {PREFIX}')
    os.makedirs(rec, exist_ok=True)
    write_new(os.path.join(rec, 'prefix.bin'), prefix)
    write_new(os.path.join(rec, 'prefix.sha256'), f'{sha(prefix)}  prefix.bin\n'.encode())
    write_new(os.path.join(rec, 'state'), b'prefix\n', 0o644)
    print(f'{rec}: prefix.bin {PREFIX} B, sha256 {sha(prefix)}, read in the {len(parts) == 7 and "7.3" or "stock"} map')
    return rec


def record_complete(top, proc_mtd, read):
    parts = check_map(proc_mtd)
    if len(parts) != 7:
        sys.exit('record: the tail is read on 1.0 (7.3\'s map with `tail`)')
    boot, misc = read(0), read(5)
    rec = os.path.join(top, mac_of(boot + bytes(PREFIX)))
    prefix = open(os.path.join(rec, 'prefix.bin'), 'rb').read()
    want = open(os.path.join(rec, 'prefix.sha256')).read().split()[0]
    if sha(prefix) != want:
        sys.exit(f'record: {rec}/prefix.bin does not match its sha256')
    if boot != prefix[:0x70000] or misc != prefix[0xE90000:PREFIX]:
        sys.exit('record: the live BOOT or MISC differs from the capture\'s: not the same unit, or changed since')
    tail, again = read(6), read(6)
    if tail != again or len(tail) != TAIL[1]:
        sys.exit('record: two reads of the tail differ')
    state = open(os.path.join(rec, 'state')).read().strip()
    nor = os.path.join(rec, 'nor.bin')
    if state == 'full':
        print(f'{rec}: complete already')
        return rec
    if os.path.exists(nor):
        have = open(nor, 'rb').read()
        if sha(have[:PREFIX]) != want or have[PREFIX:] != tail:
            sys.exit(f'record: {nor} is neither the capture nor this tail')
    else:
        write_new(nor, prefix + tail)
        if sha(open(nor, 'rb').read()[:PREFIX]) != want:
            sys.exit(f'record: {nor} reads back different')
        if os.environ.get('RECORD_CUT') == 'state':  # the model test: a cut between the rename and the state
            os._exit(137)
    write_new(os.path.join(rec, 'state'), b'full\n', 0o644)
    print(f'{rec}: nor.bin {PREFIX + len(tail)} B, the state full')
    return rec


def record_full(top, nor):
    """The whole 16 MiB flash read by U-Boot: prefix.bin, its sha256 and nor.bin, the state `full`."""
    if len(nor) != PREFIX + TAIL[1]:
        sys.exit(f'record: {len(nor)} bytes, not the whole flash')
    prefix = nor[:PREFIX]
    rec = os.path.join(top, mac_of(prefix))
    if os.path.exists(os.path.join(rec, 'prefix.bin')):
        sys.exit(f'record: {rec} already holds a capture: it is never replaced')
    os.makedirs(rec, exist_ok=True)
    write_new(os.path.join(rec, 'prefix.bin'), prefix)
    write_new(os.path.join(rec, 'prefix.sha256'), f'{sha(prefix)}  prefix.bin\n'.encode())
    write_new(os.path.join(rec, 'nor.bin'), nor)
    write_new(os.path.join(rec, 'state'), b'full\n', 0o644)
    print(f'{rec}: prefix.bin and nor.bin, sha256 {sha(prefix)}, the state full')
    return rec


def local_read(i):
    return open(f'/dev/mtd{i}', 'rb').read()


if __name__ == '__main__':
    a = sys.argv[1:]
    if len(a) == 3 and a[0] in ('capture', 'complete') and a[2] == '--local':
        f = record_capture if a[0] == 'capture' else record_complete
        f(a[1], open('/proc/mtd').read(), local_read)
        sys.exit(0)
    sys.exit(__doc__)
