#!/usr/bin/env python3
"""Compare our GC8613 sensor driver (kmods/gc8613) against the camera's stock gc8613_MIPI.ko under unicorn (koload.py),
where ours follows the stock's behaviour on purpose: each case loads both modules fresh beside the same stand-in mhal
(the registration exports, the pad functions, the I2C bus) and compares what the sensor and mhal see — the calls on the
pads, the register writes, the pauses between them, the log lines, the return codes.

A register write belongs to a block: the readout direction, the gain, the exposure, the frame length. The order of the
blocks, their registers and values and the pauses are compared; the order inside a block is each driver's own. Where ours
differs by design (the version mismatch's error code, the module's allocator) the case
leaves it out and says so.

usage: gc8613_compare.py [--vendor KO] [--ours KO] [-v]
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools).
  Prints one line per differing case and the summary; exits 1 if any differ.
"""
import argparse, os, struct, sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
from koload import Ko  # noqa: E402
from mhal_emu import fmt_c  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

VENDOR = os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'miservice/modules/4.9.227/gc8613_MIPI.ko')
OURS = os.path.join(REPO, 'kmods/gc8613/drv_ms_cus_gc8613_MIPI.ko')

HANDLE = 0xa1c
I2C_FNS = {0x14: 'i2c_write', 0x1c: 'i2c_write_array', 0x28: 'i2c_read_array'}
PAD_FNS = {0x08: 'power_down', 0x0c: 'reset', 0x10: 'mclk', 0x1c: 'set_pads', 0x20: 'csi_clock', 0x24: 'csi_lanes',
           0x28: 'csi_packets'}
SLOT = {'power_on': 0x98c, 'power_off': 0x990, 'init': 0x994, 'set_orient': 0x9c0, 'frame_notify': 0x9c8,
        'set_shutter': 0x9d0, 'set_gain': 0x9d8, 'set_fps': 0x9e8}
BLOCK = {}
for r in (0x022c, 0x0063, 0x0a67, 0x0a98, 0x05be, 0x05a9, 0x0a70, 0x0a73, 0x0a5a, 0x0080):
    BLOCK[r] = 'direction'
for r in (0x031d, 0x0614, 0x0615, 0x0225, 0x1467, 0x1468, 0x00b8, 0x00b9, 0x1447, 0x0064, 0x0065):
    BLOCK[r] = 'gain'
BLOCK.update({0x0202: 'exposure', 0x0203: 'exposure', 0x0340: 'frame', 0x0341: 'frame'})


def s32(v):
    return v - (1 << 32) if v >> 31 else v


class Env:
    """One driver module beside a stand-in mhal: what the driver does to the pads, the bus and the log, in order."""

    def __init__(self, path, ours, *, chmap=1, slave_ids=0, version_fails=(), refuse=None, no_memory_at=None):
        self.ours, self.events, self.handles = ours, [], {}
        self.refuse = dict(refuse or {})	# write number → how many times the sensor refuses it
        self.writes = 0
        self.allocs, self.no_memory_at = 0, no_memory_at
        h = {n: (lambda m, a: 0) for n in ('kfree', 'CamOsMemRelease', '__aeabi_unwind_cpp_pr0')}
        h.update({
            'kmem_cache_alloc': lambda m, a: self.alloc(256), 'CamOsMemAlloc': lambda m, a: self.alloc(a[0]),
            'memset': lambda m, a: m.write(a[0], bytes([a[1] & 0xFF]) * a[2]) or a[0],
            'strcpy': lambda m, a: m.write(a[0], m.cstr(a[1]) + b'\0') or a[0],
            'strscpy': lambda m, a: m.write(a[0], m.cstr(a[1])[:a[2] - 1] + b'\0') or len(m.cstr(a[1])),
            '__aeabi_uidiv': lambda m, a: a[0] // a[1],
            'printk': self.log, 'CamOsPrintf': self.log,
            'msleep': lambda m, a: self.events.append(('pause us', a[0] * 1000)),
            'CamOsUsSleep': lambda m, a: self.events.append(('pause us', a[0])),
            'usleep_range': lambda m, a: self.events.append(('pause us', a[0])),
            'DrvSensorHandleVer': lambda m, a: self.version('handle', a, version_fails),
            'DrvSensorIFVer': lambda m, a: self.version('if', a, version_fails),
            'DrvSensorI2CVer': lambda m, a: self.version('i2c', a, version_fails),
            'DrvRegisterSensorDriverEx': self.register,
            'DrvRegisterSensorI2CSlaveID': lambda m, a: self.events.append(('slave id', a[0], a[1] & 0xFF)),
            'DrvSensorRelease': lambda m, a: self.events.append(('release', a[0])),
            'i2c_write': self.i2c_write, 'i2c_write_array': self.i2c_write_array,
            'i2c_read_array': lambda m, a: 0,
        })
        for off, name in PAD_FNS.items():
            h[name] = (lambda n: lambda m, a: self.events.append((n, a[0], *[s32(x) for x in a[1:{'mclk': 3,
                       'set_pads': 3, 'csi_lanes': 3, 'csi_packets': 4}.get(n, 2)]])))(name)
        self.m = Ko(path, h, data={'kmalloc_caches': 64, '__this_module': 512, 'param_ops_int': 16,
                                   'param_ops_uint': 16, 'param_ops_charp': 16})
        self.i2c = self.m.alloc(bytes(48))
        for off, name in I2C_FNS.items():
            self.m.write(self.i2c + off, struct.pack('<I', self.m.add_stub(name)))
        self.pads = self.m.alloc(bytes(68))
        for off, name in PAD_FNS.items():
            self.m.write(self.pads + off, struct.pack('<I', self.m.add_stub(name)))
        self.m.write(self.m.syms['chmap'], struct.pack('<i', chmap))
        self.m.write(self.m.syms['i2c_slave_id'], struct.pack('<i', slave_ids))

    def alloc(self, n):
        self.allocs += 1
        return 0 if self.allocs == self.no_memory_at else self.m.alloc(bytes(n))

    def log(self, m, a):
        self.events.append(('log', fmt_c(m, a[0], a[1:]).lstrip('\x01').lstrip('0123456789')))
        return 0

    def version(self, which, a, fails):
        self.events.append((which + ' version', a[0], a[1]))
        return -1 if which in fails else 0

    def register(self, m, a):
        """mhal's registration: a zeroed handle with the pad, the private pointer and the two tables, then init_fn"""
        pad, fn, priv = a[0], a[1], a[2]
        hd = m.alloc(bytes(HANDLE))
        m.write(hd + 0x28, struct.pack('<I', priv))
        m.write(hd + 0x40, struct.pack('<II', self.i2c, self.pads))
        m.write(hd + 0x88, struct.pack('<I', pad))
        self.handles[pad] = hd
        self.events.append(('register', pad, s32(m.call(fn, [hd]))))
        return 0

    def i2c_write(self, m, a):
        self.writes += 1
        if self.refuse.get(self.writes - 1):
            self.refuse[self.writes - 1] -= 1
            self.writes -= 1
            self.events.append(('refused', a[2]))
            return -1
        self.events.append(('write', a[2], a[3] & 0xFF))
        return 0

    def i2c_write_array(self, m, a):
        for i in range(a[3]):
            reg, val = struct.unpack('<HH', m.read(a[2] + 4 * i, 4))
            self.events.append(('write', reg, val & 0xFF))
        return 0

    def run(self, fn, args=()):
        return s32(self.m.call(fn, list(args)))

    def slot(self, name, *args, pad=0):
        hd = self.handles[pad]
        return s32(self.m.call(self.m.u32(hd + SLOT[name]), [hd, *args]))


def blocks(events):
    """the register writes as blocks (consecutive writes of one block, their (register, value) pairs sorted), the pauses
    and other events between them as they are"""
    out = []
    for e in events:
        if e[0] == 'write':
            b = BLOCK.get(e[1], hex(e[1]))
            if out and out[-1][0] == b:
                out[-1][1].append(e[1:])
                continue
            out.append((b, [e[1:]]))
        else:
            out.append(e)
    return [(b[0], sorted(b[1])) if isinstance(b[1], list) else b for b in out]


def loaded(**kw):
    def make(path, ours):
        e = Env(path, ours, **kw)
        e.code = e.run('init_module')
        return e
    return make


# ---- the cases: each returns what it shows, on one module ----

def load(e):
    """module load on the pads chmap names: the version checks, the registrations, the log"""
    return e.code, e.events


def version_mismatch(e):
    """an interface version mhal refuses: the load fails, nothing registered (the error code is ours, -EINVAL)"""
    return e.code < 0, e.events


def unload(e):
    """module unload after a load on pads 0 and 2: each pad released"""
    e.events.clear()
    e.run('cleanup_module')
    return e.events


def power_on(e):
    """power-on: the CSI receiver, the two lines one at a time with their pauses, the clock and its pause"""
    e.events.clear()
    return e.slot('power_on', 0), e.events


def power_off(e):
    """power-off: both lines, a pause, then the receiver's clock and the sensor's"""
    e.events.clear()
    return e.slot('power_off', 0), e.events


def init_table(e):
    """init: the mode's register table as the bus sees it, with its pauses"""
    e.events.clear()
    return e.slot('init'), e.events


def init_refused(e):
    """init with the sensor refusing write 5 three times: tried again after 10 ms each time, then the table goes on"""
    e.events.clear()
    e.refuse = {5: 3}
    return e.slot('init'), e.events[:14]


def init_given_up(e):
    """init with write 5 refused for good: ten tries, 10 ms apart, then the table given up"""
    e.events.clear()
    e.refuse = {5: 99}
    return e.slot('init'), [x for x in e.events if x[0] != 'log']


def notify_order(e):
    """a frame start after a new orientation, gain, exposure and a longer frame: the blocks in the stock's order —
    direction (a pause inside it), gain, exposure, frame length"""
    e.slot('set_orient', 3)
    e.slot('set_gain', 2048)
    e.slot('set_shutter', 14815)		# 1000 lines in either driver's line time
    e.slot('set_fps', 7000)			# 9642 lines in either
    e.events.clear()
    e.slot('frame_notify', 0)
    quiet = list(e.events)
    e.slot('frame_notify', 1)
    return quiet, blocks(e.events)


CASES = [
    ('load: versions, registration, slave ids, the Connect lines', loaded(chmap=0b101, slave_ids=0x210000), load),
    ('version refused: no registration', loaded(version_fails=('if',)), version_mismatch),
    ('unload: each loaded pad released', loaded(chmap=0b101), unload),
    ('power-on sequence', loaded(), power_on),
    ('power-off sequence', loaded(), power_off),
    ('init: the table', loaded(), init_table),
    ('init: a refused write tried again after 10 ms', loaded(), init_refused),
    ('init: given up after ten tries', loaded(), init_given_up),
    ('frame start: direction, gain, exposure, frame length', loaded(), notify_order),
]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--vendor', default=VENDOR)
    ap.add_argument('--ours', default=OURS)
    ap.add_argument('-v', action='store_true')
    o = ap.parse_args()
    bad = 0
    for name, make, fn in CASES:
        got = [fn(make(p, ours)) for p, ours in ((o.vendor, False), (o.ours, True))]
        if got[0] != got[1]:
            bad += 1
            print(f'DIFF {name}\n  vendor {got[0]}\n  ours   {got[1]}')
        elif o.v:
            print(f'same {name}: {str(got[0])[:300]}')
    # ours only: a pad's memory refused at load — the pads registered before it released, the load failed
    e = Env(o.ours, True, chmap=0b11, no_memory_at=2)
    code = e.run('init_module')
    rollback = code == -12 and ('release', 0) in e.events
    if not rollback:
        bad += 1
        print(f'DIFF ours: no memory for pad 1: {code} {e.events}')
    print(f'gc8613: {len(CASES) + 1 - bad}/{bad}')
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
