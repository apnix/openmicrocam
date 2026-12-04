#!/usr/bin/env python3
"""microcam_ldc's CPU parts against the vendor's, on this computer, random cases through both, compared byte for byte.
The vendor's code runs inside its own mi_ldc.ko under unicorn (koload.py); ours is built for this computer with ldcgen.c.
  --part gen (default): view configurations → the table generator's tables and node maps;
  --part blend: a stitch overlap → the overlap weights (the stock MVE alpha map) and the frame mixed with them;
  --part text: text options (well formed and broken) → the result and every field they set;
  --part front: whole configurations (JSON of one view, text, the path of a text file) → the form, the views a mode
  makes and their presets, each view's table;
  --part strips: an RSC configuration cut into the attribute's S strips, as DIS makes its views → each strip's table.
usage: ldcgencompare.py [N] [--part P] [--seed S] [--only MODES] [--keep DIR]
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools); gcc;
  the vendor's mi_ldc.ko (the dump, tools/hostconf.py MICROCAM_SYSROOT: file miservice/modules/4.9.227/mi_ldc.ko).
  Prints one line per differing case and the count; exit 1 when any differ."""
import argparse, json, os, random, struct, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
from koload import Ko  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

SYSROOT = hostconf.get('MICROCAM_SYSROOT')
KO = os.path.join(SYSROOT, 'miservice/modules/4.9.227/mi_ldc.ko')
GEN = os.path.join(REPO, 'kmods/microcam-ldc/gen')
# bytes the vendor's writer leaves as the buffer held: the file header past the mode, the view header's tail,
# each block's three after bOutCropEn (lib §2)
UNWRITTEN = lambda i: 2 <= i < 0x20 or 0x4c <= i < 0x60 or (i >= 0x60 and (i - 0x60) % 0x16c0 in (0x1d, 0x1e, 0x1f))


# the fields of the vendor's view parameters the text options set (lib §10.2), in ldcgen.c's order
TEXT_FIELDS = [0x1428, 0x142c, 0x1430, 0x1434, 0x1438, 0x1444, 0x1448, 0x144c, 0x1450, 0x1454] + \
    list(range(0x1458, 0x1480, 4)) + [0x1480, 0x1484, 0x1488, 0x148c, 0x1490, 0x1494, 0x1498, 0x149c, 0x15f0,
                                      0x15f4, 0x15f8] + list(range(0x1604, 0x1614, 4)) + \
    list(range(0x1614, 0x1630, 4)) + [0x1634, 0x163c, 0x1640, 0x1644, 0x1648, 0x164c, 0x1654]


def rsc_outside(cfg):
    """whether an RSC view (ordinary split) samples its displacement map outside it: the node positions of lib §4.7
    against the map's nodes, ⌈map / grid⌉ + 1 a side — where the stock sampler reads past its map,
    ours takes the edge value"""
    p, r, m = cfg['ptconfig_para'], cfg['rsc_region'], cfg['m33']
    if p.get('ldc_eis_split', 0) != 0:
        return False
    gw, gh = p['grid_size'], p['grid_size_h']
    mw, mh = p['map_width'], p['map_height']
    ox = abs(mw // 2 - (p['out_width'] // 2 - p.get('output_offset_x', 0)))
    oy = abs(mh // 2 - (p['out_height'] // 2 - p.get('output_offset_y', 0)))
    nx = ((r['w'] + gw - 1) // gw * gw + gw) // gw
    ny = ((r['h'] + gh - 1) // gh * gh + gh) // gh
    c0, r0 = -(-r['x'] // gw), -(-r['y'] // gh)
    mnx, mny = -(-mw // gw) + 1, -(-mh // gh) + 1
    for j in range(ny):
        y = (r0 + j) * gh
        for i in range(nx):
            x = (c0 + i) * gw
            px = (ox + m[2] + m[1] * y + m[0] * x) / gw
            py = (oy + m[5] + m[4] * y + m[3] * x) / gh
            if px < 0 or py < 0 or px > mnx - 1 or py > mny - 1:
                return True
    return False


def s32(v):
    return v - (1 << 32) if v & 0x80000000 else v


def build(tmp):
    exe = os.path.join(tmp, 'ldcgen')
    src = [os.path.join(HERE, 'ldcgen.c'), os.path.join(GEN, '..', 'blend.c')] + \
        [os.path.join(GEN, f) for f in sorted(os.listdir(GEN)) if f.endswith('.c')]
    subprocess.run(['gcc', '-O2', '-ffp-contract=off', '-o', exe] + src + ['-lm'], check=True)
    return exe


# ---- the vendor's generator under emulation ----
class Vendor:
    def __init__(self):
        h = {'CamOsMemAlloc': lambda m, a: m.alloc(bytes(a[0])), 'CamOsMemCalloc': lambda m, a: m.alloc(bytes(a[0] * a[1])),
             'CamOsMemRelease': lambda m, a: 0, 'memset': self.memset, 'memcpy': self.memcpy, 'memcmp': self.memcmp,
             'strlen': lambda m, a: len(m.cstr(a[0])), 'strcmp': self.strcmp, 'strncmp': self.strncmp,
             '__aeabi_idiv': self.idiv, '__aeabi_uidiv': self.uidiv, '__aeabi_uidivmod': self.uidiv,
             '__aeabi_ldivmod': self.ldivmod, 'CamOsPrintf': lambda m, a: 0, 'printk': lambda m, a: 0,
             'sprintf': self.sprintf, 'CamOsChipId': lambda m, a: 0xF4, 'kernel_neon_begin': lambda m, a: 0,
             'kernel_neon_end': lambda m, a: 0, 'CamOsGetMonotonicTime': lambda m, a: 0,
             'CamFsOpen': self.fs_open, 'CamFsSeek': self.fs_seek, 'CamFsRead': self.fs_read,
             'CamFsClose': lambda m, a: 0, 'mi_sys_PrivateDevChnHeapAlloc': self.heap_alloc,
             'mi_sys_PrivateDevChnHeapFree': lambda m, a: 0, 'mi_sys_Vmap': lambda m, a: a[0],
             'mi_sys_UnVmap': lambda m, a: 0, 'mi_sys_VFlushInvCache': lambda m, a: 0,
             'CamOsMemIsUserSpace': lambda m, a: 1, 'CamOsCopyFromUpperLayer': self.memcpy,
             'MI_SYS_LOG_IMPL_PrintLog': lambda m, a: 0, 'MI_COMMON_Print': lambda m, a: 0}
        self.files, self.open_files = {}, {}
        self.m = Ko(KO, h)
        self.top = self.m.hp

    def fs_open(self, m, a):
        """only the files a case put in self.files exist"""
        data = self.files.get(m.cstr(a[1]).decode('latin1'))
        if data is None:
            return -1
        fd = 0x100 + len(self.open_files)
        self.open_files[fd] = [data, 0]
        m.write(a[0], struct.pack('<I', fd))
        return 0

    def fs_seek(self, m, a):
        f = self.open_files[a[0]]
        f[1] = len(f[0]) if a[2] == 2 else a[1]
        return f[1]

    def fs_read(self, m, a):
        f = self.open_files[a[0]]
        b = f[0][f[1]:f[1] + a[2]]
        m.write(a[1], b)
        f[1] += len(b)
        return len(b)

    @staticmethod
    def heap_alloc(m, a):
        """mi_sys_PrivateDevChnHeapAlloc(dev, chn, heap, owner, size, &pa, top): pa = the address in the emulator"""
        m.write(m.stack_arg(1), struct.pack('<Q', m.alloc(bytes(m.stack_arg(0)), 32)))
        return 0

    @staticmethod
    def memset(m, a):
        m.write(a[0], bytes([a[1] & 0xff]) * a[2])
        return a[0]

    @staticmethod
    def memcpy(m, a):
        m.write(a[0], m.read(a[1], a[2]))
        return a[0]

    @staticmethod
    def memcmp(m, a):
        x, y = m.read(a[0], a[2]), m.read(a[1], a[2])
        return 0 if x == y else (1 if x > y else -1)

    @staticmethod
    def strcmp(m, a):
        x, y = m.cstr(a[0]), m.cstr(a[1])
        return 0 if x == y else (1 if x > y else -1)

    @staticmethod
    def strncmp(m, a):
        x, y = m.cstr(a[0])[:a[2]], m.cstr(a[1])[:a[2]]
        return 0 if x == y else (1 if x > y else -1)

    @staticmethod
    def idiv(m, a):
        x, y = s32(a[0]), s32(a[1])
        if y == 0:			# the kernel's __aeabi_idiv0: a warning, then 0
            return (0, 0)
        q = abs(x) // abs(y)
        q = q if (x < 0) == (y < 0) else -q
        return (q & 0xffffffff, (x - q * y) & 0xffffffff)

    @staticmethod
    def uidiv(m, a):
        return (a[0] // a[1], a[0] % a[1]) if a[1] else (0, 0)

    @staticmethod
    def ldivmod(m, a):
        x, y = a[0] | a[1] << 32, a[2] | a[3] << 32
        x = x - (1 << 64) if x >> 63 else x
        y = y - (1 << 64) if y >> 63 else y
        q = abs(x) // abs(y)
        q = q if (x < 0) == (y < 0) else -q
        r = x - q * y
        q &= (1 << 64) - 1
        r &= (1 << 64) - 1
        return (q & 0xffffffff, q >> 32, r & 0xffffffff, r >> 32)

    @staticmethod
    def sprintf(m, a):
        m.write(a[0], b'\0')
        return 0

    def blend(self, w, h, stride, frame_h, frm, to, frame):
        """the stock module's alpha map of an overlap w × h, then the overlap at column frm mixed into column to"""
        m = self.m
        m.hp = self.top
        mve = m.call('MI_MVE_Init', [m.alloc(struct.pack('<HH', w, h))])
        alpha = m.alloc(bytes(0x28))
        if m.call('MI_MVE_AllocateImage', [mve, alpha, 2, w, w, h, m.alloc(b'MVE_Input1\0'), 0]):
            return None, None
        m.call('Init_Alpha_Map', [mve, alpha])
        weights = m.read(m.u32(alpha + 0x10), w * h) + m.read(m.u32(alpha + 0x14), w * ((h + 1) // 2))
        buf = m.alloc(frame)
        uv = buf + stride * frame_h
        imgs = []
        for x in (frm, to):
            im = m.alloc(bytes(0x28))
            m.write(im, struct.pack('<I', 2))
            m.write(im + 0x10, struct.pack('<II', buf + x, uv + x))
            m.write(im + 0x1c, struct.pack('<HHHHH', stride, stride, 0, w, h))
            imgs.append(im)
        r = m.call('MI_MVE_AlphaBlending', [mve, imgs[0], imgs[1], alpha, imgs[1], 1])
        return weights, (m.read(buf, len(frame)) if r == 0 else None)

    def text(self, t):
        """mi_eptz_config_set over the text: the result, every field and the nine path slots, as ldcgen text prints"""
        m = self.m
        m.hp = self.top
        para = m.alloc(bytes(0x16f8))
        buf = m.alloc(t + bytes(16))
        r = m.call('mi_eptz_config_set', [m.alloc(struct.pack('<4I', buf, len(t), 0, 0)), para])
        out = ['%#x' % r] + [str(s32(m.u32(para + o))) for o in TEXT_FIELDS]
        for k in range(9):
            out.append('%d:%s' % (m.u32(para + 0x1400 + 4 * k), m.cstr(para + 0x200 * k, 0x200).decode('latin1')))
        return ' '.join(out)

    def front(self, config, calib=None, files=None, strips=0):
        """the stock front end over a configuration buffer: MI_LDC_EPTZ_Init (its forms, stack §4.3), then
        MI_LDC_EPTZ_GenBins (the views and their tables, §5.3) with the attribute's strip count; 'fail' or the
        tables"""
        m = self.m
        m.hp = self.top
        self.files, self.open_files = files or {}, {}
        # the channel record: MemAlloc finds the mi_sys device through a pointer 0xff470 bytes past it
        chn = m.alloc(bytes(0x100000))
        m.write(chn + 0xff470, struct.pack('<I', m.alloc(struct.pack('<4I', 0, 0, 0, 1))))
        cbuf = m.alloc(config + b'\0' + bytes(16))
        attr = bytearray(0x60)
        struct.pack_into('<III', attr, 0x40, len(config) + 1, cbuf, 1)	# size, address, a sensor calibration
        if calib is not None:
            struct.pack_into('<II', attr, 0x58, len(calib), m.alloc(calib))
        attr = m.alloc(attr)
        hd = m.alloc(bytes(4))
        bins, n = m.alloc(bytes(4)), m.alloc(bytes(4))
        try:
            if m.call('MI_LDC_EPTZ_Init', [chn, hd, attr, m.alloc(bytes(0x48))]):
                return None
            dis = m.alloc(struct.pack('<H', strips) + bytes(0xe1e))
            if m.call('MI_LDC_EPTZ_GenBins', [chn, m.u32(hd), dis, bins, n]):
                return None
        except RuntimeError as e:
            if str(e).endswith(': None'):	# the emulator's instruction budget ran out: not compared
                return 'long'
            return 'fault ' + str(e).split(':')[0]	# a fault the kernel would oops on
        out = []
        for k in range(m.u32(n)):
            e = m.u32(bins) + 16 * k
            out.append(m.read(m.u32(e + 12), m.u32(e + 8)))
        return out

    def run(self, cfg, calib=None):
        """the front end's steps for one view: JSON parse, buffer size, runtime init, table size, table"""
        m = self.m
        m.hp = self.top
        js = json.dumps([cfg]).encode() + b'\0'
        para = m.alloc(bytes(0x16f8))
        r = s32(m.call('MI_LDC_ParseJsonChnParam', [m.alloc(js), m.alloc(struct.pack('<I', para))]))
        if r:
            return 'parse -1', None, None
        if calib is not None:
            ca = m.alloc(calib)
            m.write(para + 0x1650, struct.pack('<I', m.alloc(struct.pack('<4I', 0, 0, ca, len(calib)))))
        size = m.call('mi_eptz_get_buffer_info', [para])
        buf = m.alloc(bytes(size))
        rt = m.call('mi_eptz_runtime_init', [buf, size, para])
        if not rt:
            return 'open %#x' % m.u32(buf + 0x1984), None, None
        sz = m.alloc(bytes(4))
        r = m.call('mi_eptz_runtime_bin_size', [rt, para, sz])
        if r != 0x200:
            return 'table %#x 0' % r, None, None
        n = m.u32(sz)
        nodes = m.u32(rt + 0x1790) * m.u32(rt + 0x1794)
        maps = m.read(m.u32(rt + 0x198c), nodes * 4) + m.read(m.u32(rt + 0x1990), nodes * 4)
        tb = m.alloc(bytes(n))
        r = m.call('mi_eptz_runtime_bin_gen', [rt, m.alloc(struct.pack('<I', tb)), sz])
        if r != 0x200:
            return 'table %#x 0' % r, None, None
        return 'table 0x200 %d' % n, m.read(tb, n), maps


def ours(exe, tmp, cfg, calib=None):
    j, t, mp, c = (os.path.join(tmp, n) for n in ('v.json', 'o.bin', 'o.maps', 'c.bin'))
    open(j, 'w').write(json.dumps([cfg]))
    for f in (t, mp):
        if os.path.exists(f):
            os.unlink(f)
    args = [exe, j, t]
    if calib is not None:
        open(c, 'wb').write(calib)
        args.append(c)
    out = subprocess.run(args, env=dict(os.environ, LDC_MAPS=mp), capture_output=True, text=True).stdout.strip()
    if not out.startswith('table 0x200'):
        return out, None, None
    return out, open(t, 'rb').read(), open(mp, 'rb').read()


# ---- configurations ----
def calib_poly(rnd, w, h):
    """a CalibPoly_new.bin: 7 header words, two curves of 1..4 segments with rising / falling bounds"""
    def curve(rising):
        n = rnd.randint(1, 4)
        knots = [rnd.randint(50, 900) for _ in range(n)]
        b = sorted(rnd.uniform(0, 1) for _ in range(n - 1))
        bounds = [0.0] + b + [1.0]
        if not rising:
            bounds = bounds[::-1]
        out = struct.pack('<i', n) + struct.pack('<%di' % n, *knots) + struct.pack('<%df' % (n + 1), *bounds)
        for k in knots:
            cnt = k + 1
            lut = sorted(rnd.randint(0, 32767) for _ in range(cnt))
            out += struct.pack('<i', cnt) + struct.pack('<%dH' % cnt, *lut)
        return out
    head = struct.pack('<ii5f', w, h, rnd.uniform(0.5, 3), rnd.choice([0.0, rnd.uniform(0.5, 4)]),
                       rnd.uniform(0.5, 4), rnd.choice([0.0, -rnd.uniform(1, 3), rnd.uniform(1, 3)]),
                       rnd.choice([0.0, 180.0, rnd.uniform(60, 220)]))
    return head + curve(True) + curve(False)


def calib_zoom(rnd, w, h):
    """A zoom-lens record with 2..4 positions whose derived focal factors are ascending."""
    z = rnd.randint(2, 4)
    out = struct.pack('<i', z)
    for i in range(z):
        rec = bytearray(calib_poly(rnd, w, h))
        struct.pack_into('<f', rec, 16, 1.0 + i * 0.8)  # c4; with c6 = 90 this is k
        struct.pack_into('<f', rec, 24, 90.0)
        out += rec
    return out


def view(rnd, mode):
    w = rnd.choice([640, 1280, 1920, 2560, 3840])
    h = rnd.choice([360, 720, 1080, 1440, 2160])
    ow = rnd.choice([w, w // 2, 1920, 1280]) // 16 * 16
    oh = rnd.choice([h, h // 2, 1080, 720]) // 2 * 2
    g = rnd.choice([8, 16, 16, 32])
    p = {'ldc_mode': mode, 'in_width': w, 'in_height': h, 'out_width': ow, 'out_height': oh,
         'in_xc': w // 2 + rnd.randint(-40, 40), 'in_yc': h // 2 + rnd.randint(-40, 40),
         'in_fisheye_radius': rnd.randint(h // 3, h), 'grid_size': g, 'grid_size_h': rnd.choice([g, 16]),
         'table_width': rnd.choice([256, 128, 64]), 'hw_mode': rnd.choice([1, 2, 3, 3, 4]),
         'calib_type': 2, 'crop_en': 0, 'x_resize_ratio': rnd.choice([100, 100, 90, 110]),
         'y_resize_ratio': rnd.choice([100, 100, 95]), 'xBaseBits': rnd.choice([3, 4]), 'yBaseBits': rnd.choice([3, 4]),
         'pan_min': -180, 'pan_max': 180, 'tilt_min': -90, 'tilt_max': 90, 'zoom_min': 50, 'zoom_max': 400,
         'rotate_min': 0, 'rotate_max': 360, 'radius_min': 0, 'radius_max': h // 2,
         'output_offset_x': rnd.choice([0, 0, 13, -20]), 'output_offset_y': rnd.choice([0, 0, -7, 9]),
         'screen_width': 0, 'screen_height': 0}
    v = {'ptconfig_para': p, 'view_index': rnd.randint(0, 3), 'pan': rnd.randint(-60, 60), 'tilt': rnd.randint(-60, 60),
         'rotate': rnd.choice([0, 0, rnd.randint(0, 359)]), 'zoom': rnd.choice([100, rnd.uniform(60, 300)]),
         'zoom_h': rnd.uniform(60, 200), 'zoom_v': rnd.uniform(60, 200), 'fc': rnd.choice([0, 1, rnd.uniform(0.5, 3)]),
         'out_rot': rnd.choice([0, 0, rnd.randint(0, 359)]), 'r_inside': 0, 'r_outside': 0,
         'theta_start': 0, 'theta_end': 360, 'distort_intensity': rnd.choice([0, 0, rnd.randint(-100, 100)]),
         'rsc_region': {'x': 0, 'y': 0, 'w': ow, 'h': oh}, 'm33': [1, 0, 0, 0, 1, 0, 0, 0, 1]}
    if mode in (3, 4, 8, 10):
        p['radius_min'], p['radius_max'] = rnd.randint(0, h // 4), rnd.randint(h // 4, h // 2)
        v['r_inside'], v['r_outside'] = rnd.randint(0, h // 2), rnd.randint(0, h // 2)
        v['theta_start'] = rnd.choice([0, -30, 90, 180, 200, rnd.randint(-20, 380)])
        v['theta_end'] = v['theta_start'] + rnd.choice([360, 180, -180, 400, rnd.randint(-200, 200)])
    # RSC has its own output rectangle and map grid; test both the displacement-map and direct-homography splits.
    if mode == 9:
        p['map_width'], p['map_height'] = ow, oh
        p['ldc_eis_split'] = rnd.choice([0, 1])
        v['rsc_region'] = {'x': 0, 'y': 0, 'w': ow, 'h': oh}
        v['m33'] = [rnd.uniform(0.8, 1.2), rnd.uniform(-0.03, 0.03), rnd.uniform(-8, 8),
                    rnd.uniform(-0.03, 0.03), rnd.uniform(0.8, 1.2), rnd.uniform(-8, 8), 0, 0, 1]
    # Exercise the stock crop search and Q15 resampler, including its aspect-preserving form.
    if mode != 9 and rnd.random() < 0.25:
        p['crop_en'] = rnd.choice([1, 2])
    calib = None
    if mode == 2 and rnd.random() < 0.35:
        p['calib_type'] = 3
        v['zoom_lens_param'] = {'fov_h': rnd.uniform(45, 110), 'fov_v': rnd.uniform(35, 90)}
        calib = calib_zoom(rnd, w, h)
    elif rnd.random() < 0.3:
        p['calib_type'] = 1
        calib = calib_poly(rnd, rnd.choice([w, 1920, 2592]), rnd.choice([h, 1080, 1944]))
        if rnd.random() < 0.5:
            p['in_xc'] = p['in_yc'] = -1
            p['in_xc_offset'], p['in_yc_offset'] = rnd.randint(-30, 30), rnd.randint(-30, 30)
        if rnd.random() < 0.3:
            p['pixel_size'] = rnd.randint(90, 600)
    return v, calib


def blend_cases(a, exe, tmp, vend):
    rnd = random.Random(a.seed)
    bad = 0
    for i in range(a.n):
        w = rnd.choice([40, 41, 64, rnd.randint(40, 400) // 2 * 2])
        h = rnd.choice([2, 16, rnd.randint(1, 80) * 2])
        frame_h = h + rnd.choice([0, 2, 10])
        frm = rnd.randint(0, 300)
        to = rnd.randint(0, 300)
        stride = max(frm, to) + w + rnd.choice([0, 6, 32])
        frame = bytes(rnd.randrange(256) for _ in range(stride * frame_h * 3 // 2))
        vw, vf = vend.blend(w, h, stride, frame_h, frm, to, frame)
        f = os.path.join(tmp, 'frame.bin')
        open(f, 'wb').write(frame)
        out = subprocess.run([exe, 'blend', str(w), str(h), str(stride), str(frm), str(to), f], capture_output=True,
                             text=True).stdout.strip()
        got = open(f, 'rb').read() if out == 'blend ok' else b''
        ow, of = got[:-len(frame)] if got else None, got[-len(frame):] if got else None
        why = None
        if ow != vw:
            why = 'weights differ' if ow and vw else f'weights: ours {out}'
        elif of != vf:
            d = [k for k in range(len(frame)) if of[k] != vf[k]]
            why = f'{len(d)} frame bytes differ, first {d[0]:#x}'
        if why:
            bad += 1
            print(f'case {i}: overlap {w}x{h} stride {stride} {frm} -> {to}: {why}')
    print(f'{bad} of {a.n} cases differ')
    return 1 if bad else 0


def text_case(rnd):
    """options in a random order with random values, now and then broken: a missing or extra value, a lone '-',
    a tab, two spaces, a letter no option has, a negative number, a path"""
    opts = [('-m', 1), ('-s', 4), ('-si', 4), ('-sl', 1), ('-sm', 2), ('-st', 6), ('-c', 3), ('-co', 3), ('-cp', 1),
            ('-d', 2), ('-d', 1), ('-e', 1), ('-f', 1), ('-fv', 1), ('-h', 1), ('-ir', 2), ('-j', 2), ('-k', 1),
            ('-of', 2), ('-p', 2), ('-t', 2), ('-r', 2), ('-a', 2), ('-z', 2), ('-y', 1)]
    paths = ['-i', '-o', '-b', '-g', '-bx', '-by', '-bp', '-bq']
    words = []
    for _ in range(rnd.randint(0, 14)):
        r = rnd.random()
        if r < 0.75:
            o, n = rnd.choice(opts)
            n += rnd.choice([0] * 8 + [-1, 1])
            vals = [str(rnd.choice([rnd.randint(0, 64), rnd.choice([1920, 1080, 3840, 2160, 1280, 720, 16, 32]),
                                    -rnd.randint(1, 400), rnd.randint(0, 99999)])) for _ in range(max(n, 0))]
            if vals and rnd.random() < 0.05:
                vals[0] = '- ' + vals[0].lstrip('-')
            words.append(' '.join([o] + vals))
        elif r < 0.9:
            words.append(rnd.choice(paths) + ' ' + rnd.choice(['/tmp/x', '/customer/ldc', 'a/b', 'cal', '']) +
                         rnd.choice(['', 'q' * rnd.randint(1, 40)]))
        else:
            words.append(rnd.choice(['-', '--', '-q 5', '-x', 'junk', '-n 3', '-m', '-s 1 2']))
    sep = [rnd.choice([' ', ' ', ' ', '  ', '\t', '\n']) for _ in words]
    t = ''.join(w + s for w, s in zip(words, sep))
    if rnd.random() < 0.5:
        t = t.rstrip()
    return t.encode()


def text_cases(a, exe, tmp, vend):
    rnd = random.Random(a.seed)
    bad = 0
    for i in range(a.n):
        t = text_case(rnd)
        if i % 3 == 0:
            t = b'-m %d -s %d %d %d %d -d 16 ' % (rnd.randint(0, 11), rnd.choice([1920, 3840, 1280]),
                                                  rnd.choice([1080, 2160, 720]), 1920, 1080) + t
        f = os.path.join(tmp, 'text.txt')
        open(f, 'wb').write(t)
        o = subprocess.run([exe, 'text', f], capture_output=True, text=True, errors='replace').stdout.strip()
        v = vend.text(t)
        if o != v:
            bad += 1
            ov, vv = o.split(' '), v.split(' ')
            d = next((k for k in range(min(len(ov), len(vv))) if ov[k] != vv[k]), None)
            print(f'case {i}: {t!r}: field {d}: ours {ov[d] if d is not None else o} / vendor {vv[d] if d is not None else v}')
    print(f'{bad} of {a.n} cases differ')
    return 1 if bad else 0


def text_config(rnd, mode):
    """a text configuration that makes tables: sizes, grid, lens centre, ranges, now and then more options"""
    w, h = rnd.choice([(1920, 1080), (1280, 720), (3840, 2160), (640, 360)])
    ow, oh = rnd.choice([(w, h), (w // 2, h // 2), (1920, 1080)])
    g = rnd.choice([8, 16, 16, 32])
    parts = ['-m %d' % mode, '-s %d %d %d %d' % (w, h, ow, oh), '-d %d' % g, '-c %d %d %d' % (w // 2, h // 2, h // 2),
             '-y %d' % rnd.choice([256, 128]), '-h %d' % rnd.choice([3, 2, 4]), '-k 2',
             '-p -180 180', '-t -90 90', '-z %d %d' % (rnd.choice([50, 100, 160]), 400), '-r 0 360',
             '-a 0 %d' % (h // 2)]
    for extra in ('-ir 100 100', '-j 4 4', '-j 3 3', '-of 4 -6', '-sm %d %d' % (ow, oh), '-cp 1', '-fv 180'):
        if rnd.random() < 0.15:
            parts.append(extra)
    if rnd.random() < 0.2:
        parts = [x for x in parts if not x.startswith(('-z', '-t', '-r', '-a', '-p'))]
    rnd.shuffle(parts)
    parts.insert(0, parts.pop(next(i for i, x in enumerate(parts) if x.startswith('-m'))))
    return ' '.join(parts)


def front_cases(a, exe, tmp, vend):
    rnd = random.Random(a.seed)
    modes = [int(x) for x in a.only.split(',')] if a.only != '0,1,2,6,7' else list(range(16))
    bad = tables = faults = decided = long_ = 0
    for i in range(a.n):
        mode = rnd.choice(modes)
        form = rnd.choice(['json', 'text', 'text', 'file', 'multi'])
        calib, files = None, {}
        if form == 'multi':
            # views side by side on one screen, in the modes a screen can share (lib §8.2)
            vs, x = [], 0
            for k in range(rnd.randint(1, 3)):
                v, _ = view(rnd, rnd.choice([2, 4, 5, 6, 7, 10, 11]))
                p = v['ptconfig_para']
                p['calib_type'], p['crop_en'] = 2, 0
                p['out_x'], p['out_y'] = x, rnd.choice([0, 0, 8])
                x += p['out_width']
                v['update_view'] = 1
                vs.append(v)
            mode = vs[0]['ptconfig_para']['ldc_mode']
            sw = max(x, 16) + rnd.choice([0, 64])
            sh = max(v['ptconfig_para']['out_height'] + v['ptconfig_para']['out_y'] for v in vs) + rnd.choice([0, 32])
            config = json.dumps({'update_screen': 1, 'screen_width': sw, 'screen_height': sh,
                                 'views_config': vs}).encode()
        elif form == 'json':
            cfg, calib = view(rnd, mode)
            cfg['ptconfig_para']['ldc_mode'] = mode
            cfg['view_index'] = rnd.choice([0, 0, 2, 5])
            config = json.dumps([cfg]).encode()
        else:
            config = text_config(rnd, mode).encode()
            if form == 'file':
                path = os.path.join(tmp, 'ldc.cfg')
                open(path, 'wb').write(config)
                files[path] = config
                config = path.encode()
        cf = os.path.join(tmp, 'front.cfg')
        open(cf, 'wb').write(config)
        args = [exe, 'front', cf, os.path.join(tmp, 'view')]
        if calib is not None:
            open(os.path.join(tmp, 'c.bin'), 'wb').write(calib)
            args.append(os.path.join(tmp, 'c.bin'))
        for k in range(8):
            if os.path.exists(os.path.join(tmp, f'view{k}.bin')):
                os.unlink(os.path.join(tmp, f'view{k}.bin'))
        out = subprocess.run(args, capture_output=True, text=True).stdout.strip()
        fields = out.split(' | ')
        kind, n = int(fields[0].split()[1]), int(fields[0].split()[3])
        ok = kind != 0 and all(f.isdigit() for f in fields[1:]) and (n > 0 or mode in (13, 15))
        ours = [open(os.path.join(tmp, f'view{k}.bin'), 'rb').read() for k in range(n)] if ok else None
        theirs = vend.front(config, calib, files)
        why = None
        # RSC with no displacement-map size: the stock samples a map of one node from a division by zero and reads
        # past it; ours refuses: no read outside the map
        no_map = mode == 9 and form != 'json' and b'-sm' not in (files.get(config.decode(), config))
        if theirs == 'long':
            long_ += 1
            continue
        if isinstance(theirs, str):
            faults += 1
            if ours is not None:
                why = f'ours {out} / vendor {theirs}'
        elif no_map and ours is None:
            decided += 1
        elif (ours is None) != (theirs is None):
            why = f'ours {out} / vendor {"fail" if theirs is None else "%d tables" % len(theirs)}'
        elif ours is not None and len(ours) != len(theirs):
            why = f'{len(ours)} tables / vendor {len(theirs)}'
        elif ours is not None:
            for k, (o, t) in enumerate(zip(ours, theirs)):
                tables += 1
                d = [x for x in range(min(len(o), len(t))) if o[x] != t[x] and not UNWRITTEN(x)]
                if len(o) != len(t) or d:
                    why = f'view {k}: {len(o)} / {len(t)} bytes, {len(d)} differ' + (f', first {d[0]:#x}' if d else '')
                    break
        if why and mode == 9 and form == 'json' and rsc_outside(cfg):
            decided += 1
            continue
        if why:
            bad += 1
            print(f'case {i}: {form} mode {mode}: {why}')
            if a.keep:
                open(os.path.join(tmp, f'case{i}.cfg'), 'wb').write(config)
    print(f'{bad} of {a.n} cases differ ({tables} tables compared; {faults} the vendor\'s code faults on, '
          f'ours refuses; {decided} decided RSC differences: no map size, or nodes outside the map; {long_} too long to '
          'emulate, not compared)')
    return 1 if bad else 0


def strips_cases(a, exe, tmp, vend):
    """RSC cut into S strips: the stock lays strip i at i·h, h = ⌊out_h / S⌋ + 1 made even, every strip h rows; ours the
    same but the last, which ends on the output's last row (where the stock's runs past it or leaves rows below it
    unwritten), and refuses a last strip that starts below the output"""
    rnd = random.Random(a.seed)
    bad = tables = same_last = decided = faults = long_ = refused = 0
    for i in range(a.n):
        # a configuration whose whole output samples inside its map: a difference is then the strips' (the samples
        # outside it are the refused read's)
        while True:
            cfg, calib = view(rnd, 9)
            p = cfg['ptconfig_para']
            p['out_height'] = rnd.choice([p['out_height'], p['out_height'] + 2, p['out_height'] - 6,
                                          rnd.randint(8, 400) * 2])
            p['map_height'] = p['out_height']
            cfg['rsc_region'] = {'x': 0, 'y': 0, 'w': p['out_width'], 'h': p['out_height']}
            cfg['view_index'] = 0
            if not rsc_outside(cfg):
                break
        n_strips = rnd.choice([2, 3, 4, 5, 6, 7, 8, 9, 12, 16])
        config = json.dumps([cfg]).encode()
        cf = os.path.join(tmp, 'front.cfg')
        open(cf, 'wb').write(config)
        args = [exe, 'front', cf, os.path.join(tmp, 'view')]
        if calib is not None:
            open(os.path.join(tmp, 'c.bin'), 'wb').write(calib)
            args.append(os.path.join(tmp, 'c.bin'))
        for k in range(n_strips):
            if os.path.exists(os.path.join(tmp, f'view{k}.bin')):
                os.unlink(os.path.join(tmp, f'view{k}.bin'))
        out = subprocess.run(args, capture_output=True, text=True, env=dict(os.environ, LDC_STRIPS=str(n_strips))).stdout
        fields = out.strip().split(' | ')
        n = int(fields[0].split()[3])
        ours = {k: open(os.path.join(tmp, f'view{k}.bin'), 'rb').read() for k in range(n)
                if fields[k + 1].isdigit()}
        theirs = vend.front(config, calib, None, n_strips)
        oh = p['out_height']
        h = (oh // n_strips + 1) & ~1
        exact = h * n_strips == oh
        if theirs == 'long':
            long_ += 1
            continue
        if isinstance(theirs, str):
            faults += 1
            continue
        if n == 0:
            refused += 1	# the last strip would start below the output: ours refuses, the stock lays it there
            if (n_strips - 1) * h < oh:
                bad += 1
                print(f'case {i}: H {oh} S {n_strips}: ours refused a strip set inside the output')
            continue
        why = None
        if theirs is None and h * n_strips > oh:
            decided += 1	# the stock refuses a strip that runs past the output; ours ends it on the last row
            continue
        if theirs is None or len(theirs) != n_strips:
            why = f'vendor {"fail" if theirs is None else "%d tables" % len(theirs)}, ours {n}'
        for k in range(n_strips):
            if why:
                break
            if k not in ours:
                t = theirs[k]
                if fields[k + 1] == 'table 0x239' and all(t[0x60 + b * 0x16c0 + 4:0x60 + b * 0x16c0 + 8] == bytes(4)
                                                         for b in range(struct.unpack_from('<I', t, 0x24)[0])):
                    decided += 1	# no block fits: the stock's table of empty boxes, ours 0x239 (microcam_ldc 12)
                    continue
                why = f'strip {k}: ours {fields[k + 1]}'
                continue
            tables += 1
            o, t = ours[k], theirs[k]
            d = [x for x in range(min(len(o), len(t))) if o[x] != t[x] and not UNWRITTEN(x)]
            if len(o) == len(t) and not d:
                same_last += k == n_strips - 1
                continue
            strip = dict(cfg, rsc_region={'x': 0, 'y': k * h, 'w': p['out_width'], 'h': h})
            if k == n_strips - 1 and not exact:
                decided += 1	# the last strip ends on the output's last row
            elif rsc_outside(strip):
                decided += 1	# nodes outside the map
            else:
                why = f'strip {k}: {len(o)} / {len(t)} bytes, {len(d)} differ' + (f', first {d[0]:#x}' if d else '')
        if why:
            bad += 1
            print(f'case {i}: H {oh} S {n_strips} h {h}: {why}')
            if a.keep:
                open(os.path.join(tmp, f'case{i}.cfg'), 'wb').write(config)
    print(f'{bad} of {a.n} cases differ ({tables} strip tables compared, {same_last} last strips alike; {decided} '
          f'decided differences: the last strip on the last row, no block fits, or nodes outside the map; {refused} '
          f'refused by ours '
          f'for a strip below the output; {faults} the vendor\'s code faults on; {long_} too long to emulate)')
    return 1 if bad else 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('n', nargs='?', type=int, default=60)
    ap.add_argument('--part', choices=('gen', 'blend', 'text', 'front', 'strips'), default='gen')
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--only', default='0,1,2,6,7')
    ap.add_argument('--keep')
    a = ap.parse_args()
    rnd = random.Random(a.seed)
    modes = [int(x) for x in a.only.split(',')]
    tmp = a.keep or tempfile.mkdtemp()
    os.makedirs(tmp, exist_ok=True)
    exe = build(tmp)
    vend = Vendor()
    if a.part == 'blend':
        return blend_cases(a, exe, tmp, vend)
    if a.part == 'text':
        return text_cases(a, exe, tmp, vend)
    if a.part == 'front':
        return front_cases(a, exe, tmp, vend)
    if a.part == 'strips':
        return strips_cases(a, exe, tmp, vend)
    bad = tables = decided = 0
    for i in range(a.n):
        cfg, calib = view(rnd, rnd.choice(modes))
        vr, vt, vm = vend.run(cfg, calib)
        orr, ot, om = ours(exe, tmp, cfg, calib)
        why = None
        # an RSC even split no block of which fits: the stock module still makes a table, of empty input boxes; ours
        # refuses (ours already differs)
        if cfg['ptconfig_para']['ldc_mode'] == 9 and vr.startswith('table 0x200') and orr == 'table 0x239 0' and \
                vt is not None and all(vt[0x60 + b * 0x16c0 + 4:0x60 + b * 0x16c0 + 8] == bytes(4)
                                       for b in range(struct.unpack_from('<I', vt, 0x24)[0])):
            decided += 1
            continue
        # RSC splits the stock splitter refuses but the hardware limits allow: ours keeps them
        if cfg['ptconfig_para']['ldc_mode'] == 9 and vr in ('table 0x21e 0', 'table 0x21f 0') and \
                orr.startswith('table 0x200'):
            decided += 1
            continue
        if vr != orr:
            why = f'result {orr} / vendor {vr}'
        elif vt is not None:
            tables += 1
            d = [k for k in range(len(vt)) if vt[k] != ot[k] and not UNWRITTEN(k)]
            if vm != om:
                why = f'maps differ, table {len(d)} bytes'
            elif d:
                why = f'{len(d)} table bytes differ, first {d[0]:#x}'
        # the stock RSC sampler reading past its map changes the nodes, and so the split's answer too
        if why and why.startswith(('maps differ', 'result')) and cfg['ptconfig_para']['ldc_mode'] == 9 and \
                rsc_outside(cfg):
            decided += 1
            continue
        if why:
            bad += 1
            p = cfg['ptconfig_para']
            print(f'case {i}: mode {p["ldc_mode"]} calib {p["calib_type"]} {p["in_width"]}x{p["in_height"]} -> '
                  f'{p["out_width"]}x{p["out_height"]}: {why}')
            if a.keep:
                json.dump(cfg, open(os.path.join(tmp, f'case{i}.json'), 'w'))
                if calib:
                    open(os.path.join(tmp, f'case{i}.calib'), 'wb').write(calib)
    print(f'{bad} of {a.n} cases differ ({tables} tables compared; {decided} decided RSC differences: splits the '
          'stock refuses, nodes outside the map)')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
