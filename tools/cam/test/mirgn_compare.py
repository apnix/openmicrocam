#!/usr/bin/env python3
"""Compare microcam_rgn.ko against the vendor mi_rgn.ko under unicorn (koload.py), where ours follows the vendor's
answer on purpose: each case runs one scenario on both modules, each loaded fresh, and compares what the scenario shows
— return codes, the canvas bytes, the palette written, a stop at BUG_ON, the GOP, cover engine, command queue and OSD
bind a frame's windows go to. The vendor's API commands are called at their handlers (MI_RGN_IMPL_*), ours through its
ioctl; both get the frame calls mi_scl and mi_ldc make. Where ours differs by design (canvases, GWIN per window) nothing
is compared.

usage: mirgn_compare.py [--vendor KO] [--ours KO] [-v]
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools).
  Prints one line per differing case and the summary; exits 1 if any differ.
"""
import argparse, functools, os, struct, sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
from koload import Ko, STACK, STACK_SZ  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

VENDOR = os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'miservice/modules/4.9.227/mi_rgn.ko')
OURS = os.path.join(REPO, 'kmods/microcam-rgn/microcam_rgn.ko')
NARGS = {'GopSetPalette': 6, 'CoverSetWindow': 6, 'GopGwinSetWindow': 7}
PAYLOAD = (8, 0, 0x14, 4, 0x14, 0x14, 0x3c, 0x14, 0x3c, 0x3c, 0x28, 4, 0x20)
NR = {'Init': 0, 'Create': 2, 'SetBitMap': 5, 'AttachToChn': 6, 'GetCanvasInfo': 10, 'UpdateCanvas': 11}
SCL, LDC = 0x22, 0x17


class Crash(Exception):
    pass


class Env:
    """One module in an emulated kernel, mhal and mi_sys: the mhal calls recorded, physical memory the heap itself."""

    def __init__(self, path, ours):
        self.ours, self.calls, self.bind = ours, [], 0xF5F
        h = {}
        for n in ('printk', 'MI_COMMON_Print', 'CamOsPrintf', 'MI_SYS_LOG_IMPL_PrintLog', 'mutex_lock', 'mutex_unlock',
                  'CamOsTsemInit', 'CamOsTsemDeinit', 'CamOsTsemDown', 'CamOsTsemUp', 'kfree', 'CamOsMemRelease',
                  '__init_waitqueue_head', '__wake_up', 'init_wait_entry', 'prepare_to_wait_event', 'finish_wait',
                  'schedule_timeout', 'queue_delayed_work_on', 'cancel_delayed_work_sync', 'mi_sys_UnVmap',
                  'mi_sys_VFlushInvCache', 'mi_sys_MMA_Free', 'mi_sys_BufBlitPa', 'mi_sys_BufFillPa',
                  'mi_sys_RegistCommand', 'CamOsThreadCreate', 'CamOsThreadStop', 'CamOsThreadShouldStop',
                  'mi_sys_PrivateDevChnHeapFree', 'mi_sys_GetCurPts', '__stack_chk_fail', 'CamOsSnprintf', 'snprintf',
                  'sprintf', 'proc_create_data', 'proc_mkdir', 'MI_COMMON_RealGetSelfDir', 'MI_DEVICE_GetProcModuleDir'):
            h[n] = lambda m, a: 0
        h.update({
            'kmem_cache_alloc': lambda m, a: self.zalloc(8192), '__kmalloc': lambda m, a: self.zalloc(a[0]),
            'CamOsMemAlloc': lambda m, a: self.zalloc(a[0]),
            'memset': lambda m, a: m.write(a[0], bytes([a[1] & 0xFF]) * a[2]) or a[0],
            'memcpy': lambda m, a: m.write(a[0], m.read(a[1], a[2])) or a[0],
            'arm_copy_from_user': self.copy, 'arm_copy_to_user': self.copy, 'CamOsCopyFromUpperLayer': self.copy,
            '__aeabi_uidiv': lambda m, a: a[0] // a[1],
            '__aeabi_idivmod': lambda m, a: (int(s32(a[0]) / s32(a[1])), s32(a[0]) - int(s32(a[0]) / s32(a[1])) * s32(a[1])),
            'CamOsAtomicRead': lambda m, a: m.u32(a[0]), 'CamOsAtomicSet': lambda m, a: m.write(a[0], struct.pack('<I', a[1])),
            'CamOsAtomicIncReturn': lambda m, a: self.atomic(a[0], 1), 'CamOsAtomicDecReturn': lambda m, a: self.atomic(a[0], -1),
            'mi_sys_RegisterDev': lambda m, a: 1,
            'mi_sys_PrivateDevChnHeapAlloc': lambda m, a: -1,
            'mi_sys_MMA_Alloc': self.mma_alloc,
            'mi_sys_Vmap': lambda m, a: a[0],
            'mi_sys_MemsetPa': lambda m, a: m.write(a[0], (struct.pack('<I', a[2]) * (a[3] // 4 + 1))[:a[3]]) or 0,
            'mi_sys_MemcpyPa': lambda m, a: m.write(a[0], m.read(a[2], m.stack_arg(0))) or 0,
            'MHAL_RGN_GetChipCapability': lambda m, a: self.cap(a[0], a[1]),
            'MHAL_RGN_GetGopBindOsd': lambda m, a: m.write(a[0], struct.pack('<I', self.bind)) or 0,
            'misc_register': lambda m, a: 0, 'sort': self.sort,
        })
        mhal = ('SetupCmdQ', 'GopInitByType', 'CoverInit', 'CoverSetColor', 'CoverSetWindow', 'CoverEnable',
                'CoverDisable', 'SetGopBindOsd', 'GopSetPalette', 'GopSetBaseWindow', 'GopGwinSetPixelFormat',
                'GopGwinSetWindow', 'GopGwinSetBufferXoffset', 'GopGwinSetBuffer', 'GopGwinEnable', 'GopGwinDisable',
                'GopSetColorkey', 'GopSetAlphaType', 'GopSetArgb1555AlphaVal', 'GopSetAlphaZeroOpaque')
        for n in mhal:
            h['MHAL_RGN_' + n] = functools.partial(self.mhal, n)
        self.m = Ko(path, h, data={'jiffies': 4, 'kmalloc_caches': 64, 'system_wq': 4})
        top = STACK + STACK_SZ
        for blk in range(top - 0x10000, top, 0x2000):	# thread_info: addr_limit for access_ok
            self.m.write(blk + 8, struct.pack('<I', 0xBF000000))

    def zalloc(self, n):
        return self.m.alloc(bytes(max(n, 4)))

    def copy(self, m, a):
        m.write(a[0], m.read(a[1], a[2]))
        return 0

    def sort(self, m, a):
        base, n, size, cmp = a
        for i in range(1, n):
            for j in range(i, 0, -1):
                x, y = base + (j - 1) * size, base + j * size
                if s32(m.call(cmp, [x, y])) <= 0:
                    break
                ex, ey = m.read(x, size), m.read(y, size)
                m.write(x, ey)
                m.write(y, ex)
        return 0

    def atomic(self, a, d):
        v = (self.m.u32(a) + d) & 0xFFFFFFFF
        self.m.write(a, struct.pack('<I', v))
        return v

    def mma_alloc(self, m, a):
        m.write(a[3], struct.pack('<Q', self.zalloc(a[2] + 64)))
        return 0

    @staticmethod
    def cap(c, fmt):
        return {0: int(fmt < 5), 1: 1, 2: 1, 3: 1 if fmt < 5 else -1, 4: 1 if fmt < 5 else -1, 5: 16, 6: 8}.get(c, -1)

    def mhal(self, n, m, a):
        k = NARGS.get(n, 4)
        args = list(a) + [self.m.stack_arg(i) for i in range(k - 4)]
        if n == 'SetGopBindOsd':
            self.bind = args[0]
        self.calls.append((n, args[:k]))
        return 0

    def run(self, fn, args):
        try:
            return s32(self.m.call(fn, args))
        except RuntimeError as e:
            if 'UC_ERR_INSN_INVALID' in str(e) or 'UC_ERR_EXCEPTION' in str(e):
                raise Crash(str(e))
            raise

    def api(self, cmd, handle, *structs):
        """One API command: the vendor's handler, or our ioctl with the vendor's payload; returns (code, payload)."""
        body = b''.join(structs)
        if self.ours:
            nr = NR[cmd]
            k = struct.pack('<I', handle) + body if cmd != 'GetCanvasInfo' else struct.pack('<II', handle, 0) + body
            k = k.ljust(PAYLOAD[nr], b'\0')
            buf = self.m.alloc(k)
            wrap = self.m.alloc(struct.pack('<IIQ', len(k), 0, buf))
            ioc = (3 << 30) | (len(k) << 16) | (ord('i') << 8) | nr
            r = self.run('rgn_ioctl', [self.m.alloc(bytes(256)), ioc, wrap])
            out = self.m.read(buf, len(k))
            return r, out[8:] if cmd == 'GetCanvasInfo' else out[4:]
        ptrs, out = [], []
        for s in structs:
            p = self.m.alloc(s.ljust(64, b'\0'))
            ptrs.append(p)
        if cmd == 'GetCanvasInfo':
            p = self.m.alloc(bytes(64))
            ptrs.append(p)
        if cmd == 'Init':
            r = self.run('MI_RGN_IMPL_Init', [handle])
            return r, b''
        r = self.run('MI_RGN_IMPL_' + cmd, [handle] + ptrs)
        return r, self.m.read(ptrs[-1], 32) if ptrs else b''

    def frame(self, mod, path, idx, w=1920, h=1080, enable=1):
        cmd = struct.pack('<IIIIBBBBIIIIIII', mod, 0, 0, 0, enable, 1, 0, 0, w, h, 0, 0, 0, path, idx)
        return self.run('mi_rgn_Process', [self.m.alloc(cmd), 0xC0DE00])

    def done(self, mod):
        return self.run('mi_rgn_NotifyFrameDone', [self.m.alloc(struct.pack('<IIII', mod, 0, 0, 0))])


def s32(v):
    return v - (1 << 32) if v >> 31 else v


def palette(first=b'\x11\x22\x33\x44'):
    return first + bytes((i * 7 + j) & 0xFF for i in range(1, 256) for j in range(4))


def init(e, pal=None):
    r, _ = e.api('Init', e.m.alloc(pal or bytes(1024)))
    assert r == 0, f'Init {r:#x}'


def attr(t, fmt=0, w=0, h=0):
    return struct.pack('<IIII', t, fmt, w, h)


def chnport(mod):
    return struct.pack('<Iiii', mod, 0, 0, 0)


def osd_param(x, y):
    """shown, at x, y, layer 0, PIXEL alpha 0 / 255, colour invert off"""
    return struct.pack('<B3xII', 1, x, y) + struct.pack('<IIBB2xB3xIHHHH', 0, 0, 0, 255, 0, 0, 0, 0, 0, 0)


def cover_param(x, y, w, h, colour):
    return struct.pack('<B3xII', 1, x, y) + struct.pack('<IIII', 0, w, h, colour) + bytes(12)


# ---- the cases: each returns what it shows, on one module ----

def wide_bitmap(e):
    """SetBitMap of a bitmap wider and taller than its region (6×3 into 4×2, ARGB1555): the rows the canvas gets"""
    init(e)
    assert e.api('Create', 0, attr(0, 0, 4, 2))[0] == 0
    data = bytes(range(1, 37))
    r, _ = e.api('SetBitMap', 0, struct.pack('<IIII', 0, 6, 3, e.m.alloc(data)))
    c, info = e.api('GetCanvasInfo', 0)
    phy, = struct.unpack_from('<Q', info, 0)
    stride = struct.unpack_from('<I', info, 20)[0]
    return r, c, [e.m.read(phy + y * stride, 8).hex() for y in range(2)]


def new_canvas(e):
    """a new canvas in each OSD format (ARGB1555, ARGB4444, I2, I4, I8): its first bytes"""
    init(e)
    out = []
    for fmt in range(5):
        assert e.api('Create', fmt, attr(0, fmt, 16, 2))[0] == 0
        phy, = struct.unpack_from('<Q', e.api('GetCanvasInfo', fmt)[1], 0)
        out.append(e.m.read(phy, 4).hex())
    return out


def cover_canvas(e):
    """GetCanvasInfo and UpdateCanvas on a cover region: their codes"""
    init(e)
    assert e.api('Create', 1, attr(1))[0] == 0
    return hex(e.api('GetCanvasInfo', 1)[0] & 0xFFFFFFFF), hex(e.api('UpdateCanvas', 1)[0] & 0xFFFFFFFF)


def bitmap_no_data(e):
    """SetBitMap with no data, on an unknown handle and on one out of range: their codes"""
    init(e)
    return [hex(e.api('SetBitMap', h, struct.pack('<IIII', 0, 4, 2, 0))[0] & 0xFFFFFFFF) for h in (77, 5000)]


def palette_entry0(e):
    """Init with a palette whose entry 0 is not the background: the palette writes"""
    init(e, palette())
    w = [a for n, a in e.calls if n == 'GopSetPalette']
    return len(w), sorted({tuple(a[1:5]) for a in w if a[5] == 0}), w[1]


def null_frame(e):
    """Process and NotifyFrameDone given NULL: each stops at BUG_ON"""
    out = []
    for fn in ('mi_rgn_Process', 'mi_rgn_NotifyFrameDone'):
        try:
            e.run(fn, [0, 0])
            out.append('returned')
        except Crash:
            out.append('BUG_ON')
    return out


def target(e, mod, path, idx, cover=False):
    """an OSD window (and a cover) on a port; two frames: the command queues, the OSD bind written, the GOPs whose
    GWINs are switched on, the cover engines switched on"""
    init(e)
    assert e.api('Create', 0, attr(0, 0, 16, 8))[0] == 0
    assert e.api('AttachToChn', 0, chnport(mod), osd_param(8, 4))[0] == 0
    if cover:
        assert e.api('Create', 1, attr(1))[0] == 0
        assert e.api('AttachToChn', 1, chnport(mod), cover_param(0, 0, 1024, 1024, 0xFF))[0] == 0
    e.calls.clear()
    codes = [e.frame(mod, path, idx), e.done(mod), e.frame(mod, path, idx)]
    queues = sorted({a[1] for n, a in e.calls if n == 'SetupCmdQ' and a[0]})
    binds = [hex(a[0]) for n, a in e.calls if n == 'SetGopBindOsd']
    gops = sorted({a[0] for n, a in e.calls if n == 'GopGwinEnable'})
    engines = sorted({a[0] for n, a in e.calls if n == 'CoverEnable'})
    return codes, queues, binds, gops, engines


CASES = [
    ('bitmap wider than its region: rows at the bitmap pitch', wide_bitmap),
    ('a new canvas: grey 0x23 in the 16-bit formats, index 0 in the palette ones', new_canvas),
    ('canvas commands on a cover: unknown handle', cover_canvas),
    ('SetBitMap without data: the data checked first', bitmap_no_data),
    ('palette entry 0 is the background', palette_entry0),
    ('NULL frame: BUG_ON', null_frame),
    ('LDC output: GOP 5, LDC queue, LDC bind', lambda e: target(e, LDC, 1, 0)),
    ('SCL port 5: GOP 7, PORT5 bind', lambda e: target(e, SCL, 0, 5, cover=True)),
    ('SCL output outside the table: GOP 0, cover engine 0', lambda e: target(e, SCL, 0, 7, cover=True)),
]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--vendor', default=VENDOR)
    ap.add_argument('--ours', default=OURS)
    ap.add_argument('-v', action='store_true')
    o = ap.parse_args()
    bad = 0
    for name, fn in CASES:
        got = [fn(Env(p, ours)) for p, ours in ((o.vendor, False), (o.ours, True))]
        if got[0] != got[1]:
            bad += 1
            print(f'DIFF {name}\n  vendor {got[0]}\n  ours   {got[1]}')
        elif o.v:
            print(f'same {name}: {got[0]}')
    print(f'mi_rgn: {len(CASES) - bad}/{bad}')
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
