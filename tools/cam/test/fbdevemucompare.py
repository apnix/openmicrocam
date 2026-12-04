#!/usr/bin/env python3
"""Compare microcam_fbdev.ko against the vendor fbdev.ko under unicorn (koload.py).

Loads both compiled ARM Thumb-2 kernel modules into identical emulated Linux +
SigmaStar MHAL/mi_sys environments, each with the structure layouts of the kernel tree it was built
against (klayout.py: the vendor's 4.9.227; ours 4.9.227 or 7.3), and drives every external entry point through the
registered Linux callbacks (init_module, fb_ops.*, class suspend/resume, vsync ISR,
timing-sync workqueue, mi_sys proc dump and debug commands, cleanup_module): scripted cases,
a session with a running display (its timing reads and frame waits), and random inputs of
every entry point from a fixed seed. Compared: return values, every outer call with its
arguments, except the GOP settings: those as the device holds them, the ones set between two
other calls folded into what they change (seen); var / fix, the user-visible records, the files
written, the dump's text.
Not compared: the DISP reads (what a driver does with the instance and the timing shows as its
frame waits, its stretch windows and its answers), the label of mi_sys_RecodeTimeStamp, the padding after
bPreMul, CURSOR_DUMP's stray return before the cursor was placed, the vendor's ini format codes
from 12 on (read past its table).
Where ours answers otherwise on purpose a check marked «decided» holds ours to an
answer built from the vendor's run, and a decided case holds both sides: the vendor's answer and ours.

usage: fbdevemucompare.py [--vendor KO] [--ours KO] [--seed N] [-v]
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools).
  Prints one line per differing case and the summary; exits 1 if any differ.
"""
import argparse, os, re, struct, sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
from koload import Ko, STACK, STACK_SZ  # noqa: E402
import klayout  # noqa: E402
from types import SimpleNamespace  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

SYSROOT = hostconf.get('MICROCAM_SYSROOT')
DEF_VENDOR = os.path.join(SYSROOT, 'miservice/modules/4.9.227/fbdev.ko')
DEF_OURS = os.path.join(REPO, 'kmods/microcam-fbdev/microcam_fbdev.ko')
DEF_INI = os.path.join(SYSROOT, 'miservice/fbdev.ini')

# ioctl numbers
FBIO_WAITFORVSYNC = 0x40044620
FBIOGET_SCREEN_LOCATION = 0x80084660
FBIOSET_SCREEN_LOCATION = 0x40084661
FBIOGET_SHOW = 0x80014662
FBIOSET_SHOW = 0x40014663
FBIOGET_GLOBAL_ALPHA = 0x80074664
FBIOSET_GLOBAL_ALPHA = 0x40074665
FBIOGET_COLORKEY = 0x80044666
FBIOSET_COLORKEY = 0x40044667
FBIOGET_DISPLAYLAYER_ATTR = 0x80344668
FBIOSET_DISPLAYLAYER_ATTR = 0x40344669
FBIOGET_CURSOR_ATTR = 0x80344670
FBIOSET_CURSOR_ATTR = 0x40344671

FMT_RE = re.compile(r'%([-0#]?)(\d*)(?:l|hh?)?([duxXsp])')


def s32(v):
    v &= 0xFFFFFFFF
    return v - 0x100000000 if v & 0x80000000 else v


def fmt_c(m, fmt_bytes, args):
    fmt = fmt_bytes.decode('latin1')
    out, pos, ai = [], 0, 0

    def nxt():
        nonlocal ai
        if ai < len(args):
            v = args[ai]
        else:
            v = m.stack_arg(ai - len(args))
        ai += 1
        return v

    for match in FMT_RE.finditer(fmt):
        out.append(fmt[pos:match.start()])
        flag, width, spec = match.groups()
        v = nxt()
        if spec == 's':
            t = m.cstr(v).decode('latin1') if v else '(null)'
        elif spec == 'd':
            t = str(s32(v))
        elif spec in ('x', 'p'):
            t = f'{v & 0xFFFFFFFF:x}'
        elif spec == 'X':
            t = f'{v & 0xFFFFFFFF:X}'
        else:
            t = str(v & 0xFFFFFFFF)
        w = int(width) if width else 0
        out.append(t.rjust(w, '0') if flag == '0' else t.ljust(w) if flag == '-' else t.rjust(w))
        pos = match.end()
    out.append(fmt[pos:])
    return ''.join(out)


class GopWrite(tuple):
    """A GOP setting as an event; sets: what it sets (gop_state), olds: the values it replaced (FbEnv.gop_write)."""


MISSING = object()


def gop_state(call, now):
    """The device settings a GOP call sets: (key, value) each; a window holds the pixel format it was given under."""
    name, *a = call
    name = name[len('MHAL_RGN_'):]
    if name == 'GopSetOutputFormat':
        return [(('outfmt', a[0]), a[1])]
    if name == 'GopSetColorkey':
        return [(('key', a[0]), tuple(a[1:]))]
    if name == 'GopSetBaseWindow':
        return [(('stretch', a[0]), tuple(a[1:]))]
    if name in ('GopGwinEnable', 'GopGwinDisable'):
        return [(('on', a[0], a[1]), name == 'GopGwinEnable')]
    if name == 'GopSetAlphaType':
        return [(('alpha mode', a[0], a[1]), a[2]), (('alpha', a[0], a[1], a[2]), a[3])]
    if name == 'GopSetArgb1555AlphaVal':
        return [(('1555 level', a[0], a[1], a[2]), a[3])]
    if name == 'GopSetAlphaZeroOpaque':
        return [(('zero opaque', a[0]), tuple(a[1:]))]
    if name == 'GopGwinSetPixelFormat':
        return [(('format', a[0], a[1]), a[2])]
    if name == 'GopGwinSetWindow':
        return [(('window', a[0], a[1]), (*a[2:], now.get(('format', a[0], a[1]))))]
    if name == 'GopGwinSetBuffer':
        return [(('address', a[0], a[1]), a[2])]
    if name == 'GopSetPalette':
        return [(('palette', a[0], a[5]), tuple(a[1:5]))]
    raise ValueError(name)


def seen(x):
    """What the device sees of an event list: the GOP settings between two other events folded into the ones they
    change, in key order (the GOP takes them at the next frame); a setting written back to its value is no change.
    The debug commands registered one after another in name order (MI SYS finds a command by its name).
    Applied to every event list a check compares."""
    if isinstance(x, tuple) and not isinstance(x, GopWrite):
        return tuple(seen(y) for y in x)
    if not isinstance(x, list) or not all(isinstance(e, tuple) and e and isinstance(e[0], str) for e in x):
        return x
    out, first, last = [], {}, {}

    def flush():
        changed = sorted((k, v) for k, v in last.items() if first[k] != v)
        if changed:
            out.append(('GOP', tuple(changed)))
        first.clear()
        last.clear()

    x = list(x)
    i = 0
    while i < len(x):
        j = i
        while j < len(x) and x[j][0] == 'mi_sys_RegistCommand':
            j += 1
        x[i:j] = sorted(x[i:j])
        i = j + 1
    for e in x:
        if not e[0].startswith('MHAL_RGN_Gop') or e[0] in ('MHAL_RGN_GopInitByType', 'MHAL_RGN_GopDeinitByType'):
            flush()
            out.append(e)
            continue
        olds = getattr(e, 'olds', {})
        for k, v in getattr(e, 'sets', None) or gop_state(e, last):
            first.setdefault(k, olds.get(k, MISSING))
            last[k] = v
    flush()
    return out


def build_ctype_table():
    tbl = bytearray(256)
    for i in range(256):
        c = chr(i)
        v = 0
        if c.isupper():
            v |= 0x01
        if c.islower():
            v |= 0x02
        if c.isdigit():
            v |= 0x04
        if i < 0x20 or i == 0x7f:
            v |= 0x08
        if c in '!"#$%&\'()*+,-./:;<=>?@[\\]^_`{|}~':
            v |= 0x10
        if c in ' \t\n\r\x0b\x0c':
            v |= 0x20
        if c in '0123456789abcdefABCDEF':
            v |= 0x40
        if i == 0x20:
            v |= 0x80
        tbl[i] = v
    return bytes(tbl)


PROC_FB = 0x5E000200     # the proc directory proc_mkdir gives


class FbEnv:
    """Emulated Linux + MHAL + mi_sys environment for fbdev.ko / microcam_fbdev.ko."""

    def __init__(self, ko_path, ini_bytes=None, mmap_table=None, disp_timing=(1920, 1080),
                 disp_active=True, mma_fail=False, remap_fail=False, cap_overrides=None, frames_at=None,
                 vmap_fail_size=None):
        self.ini_bytes = ini_bytes if ini_bytes is not None else open(DEF_INI, 'rb').read()
        self.mmap_table = dict(mmap_table or {})
        self.disp_timing = disp_timing
        self.disp_active = disp_active
        self.mma_fail = mma_fail
        self.remap_fail = remap_fail
        self.vmap_fail_size = vmap_fail_size     # a mapping of this size fails (returns NULL)
        self.register_fail_at = None             # the framebuffer registration of this node fails
        self.write_fail = None                   # 'open': a file opened to write fails; 'short': its write is short
        self.stalled = False                     # the display runs and sends no frames
        self.stalled_waits = 0
        self.sig_pending = False                 # a signal pending for the calling task
        self.cap_overrides = dict(cap_overrides or {})
        # where the driver's vsync interrupt counts frames, from the cookie it registers the interrupt with: a wait in
        # schedule() is ended by one frame (the interrupt itself cannot run inside the emulated call)
        self.frames_at = frames_at

        self.events = []
        self.gop = {}                            # the GOP settings as the device holds them (gop_state)
        self.files = {}
        self.written_files = {}
        self.next_fp = 1
        self.fb_infos = []
        self.registered_fbs = []
        self.cls_ptr = 0
        self.dev_ptr = 0
        self.chrdev_major = 240
        self.irq_handlers = {}
        self.queued_works = []
        self.sys_hdl = 0
        self.sys_dumps = None
        self.sys_cmds = {}
        self.vmap_mem = {}     # pa -> (va, size)
        self.va_to_pa = {}     # va -> pa
        self.next_mma_pa = 0x20000000
        self.dbg_lines = []

        # the kernel's structures as the tree the module was built against lays them out (klayout.py)
        self.L = SimpleNamespace(**klayout.load(ko_path, 'fbdev'))
        handlers = {
            'printk': self._printk,
            '_printk': self._printk,
            'snprintf': self._snprintf,
            'sprintf': self._sprintf,
            'strcmp': self._strcmp,
            'strlen': self._strlen,
            'strchr': self._strchr,
            'strncpy': self._strncpy,
            'strncmp': self._strncmp,
            'memchr': self._memchr,
            '__memzero': self._memzero,
            'memcpy': self._memcpy,
            'memset': self._memset,
            'memcmp': self._memcmp,
            '__aeabi_uidiv': self._uidiv,
            '__aeabi_idiv': self._idiv,
            '__aeabi_uidivmod': self._uidivmod,
            '__kmalloc': self._kmalloc,
            '__kmalloc_noprof': self._kmalloc,
            'kmem_cache_alloc': self._kmem_cache_alloc,
            'kfree': self._kfree,
            'kstrtou8': self._kstrtou8,
            'kstrtou16': self._kstrtou16,
            'kstrtouint': self._kstrtouint,
            '__mutex_init': self._nop,
            'mutex_init_generic': self._nop,
            'mutex_lock': self._nop,
            'mutex_unlock': self._nop,
            '__init_waitqueue_head': self._nop,
            'init_wait_entry': self._nop,
            'prepare_to_wait_event': self._prepare_wait,
            'finish_wait': self._nop,
            'schedule': self._schedule,
            'schedule_timeout': self._schedule_timeout,
            '__wake_up': self._wake_up,
            'queue_work_on': self._queue_work_on,
            '__register_chrdev': self._register_chrdev,
            '__unregister_chrdev': self._unregister_chrdev,
            'CamClassCreate': self._class_create,
            '__class_create': self._class_create,
            'class_create': lambda m, a: self._class_create(m, [0, a[0]]),
            'CamClassDestroy': self._class_destroy,
            'class_destroy': self._class_destroy,
            'CamDeviceCreate': self._device_create,
            'device_create': self._device_create,
            'CamDeviceDestroy': self._device_destroy,
            'device_destroy': self._device_destroy,
            'CamOsIrqRequest': self._camos_irq_req,
            'CamOsIrqFree': self._camos_irq_free,
            'request_threaded_irq': self._request_threaded_irq,
            'free_irq': self._free_irq,
            'filp_open': self._filp_open,
            'filp_close': self._filp_close,
            'vfs_read': self._vfs_read,
            'vfs_write': self._vfs_write,
            'kernel_read': self._kernel_read,
            'kernel_write': self._kernel_write,
            'llseek_stub': self._llseek,
            'framebuffer_alloc': self._framebuffer_alloc,
            'framebuffer_release': self._framebuffer_release,
            'fb_alloc_cmap': self._fb_alloc_cmap,
            'fb_dealloc_cmap': self._fb_dealloc_cmap,
            'register_framebuffer': self._register_framebuffer,
            'unregister_framebuffer': self._unregister_framebuffer,
            'lock_fb_info': self._lock_fb_info,
            'remap_pfn_range': self._remap_pfn_range,
            'arm_copy_from_user': self._copy_from_user,
            'arm_copy_to_user': self._copy_to_user,
            '__put_user_1': self._put_user_1,
            'proc_mkdir': self._proc_mkdir,
            'proc_remove': self._proc_remove,
            'MI_DEVICE_GetProcModuleDir': self._get_proc_dir,
            'MI_COMMON_RealGetSelfDir': self._real_get_self_dir,
            'MI_SYSCFG_GetMmapInfo': self._get_mmap_info,
            'mi_sys_RegisterDev': self._sys_register_dev,
            'mi_sys_UnRegisterDev': self._sys_unregister_dev,
            'mi_sys_RegistCommand': self._sys_regist_cmd,
            'mi_sys_MMA_Alloc': self._mma_alloc,
            'mi_sys_MMA_Free': self._mma_free,
            'mi_sys_Vmap': self._vmap,
            'mi_sys_UnVmap': self._unvmap,
            'mi_sys_Miu2Cpu_BusAddr': self._miu2cpu,
            'mi_sys_FreeMMAPReservedArea': self._free_mmap_reserved,
            'mi_sys_RecodeTimeStamp': self._recode_ts,
            'MHAL_DISP_DeviceGetHwCount': self._disp_hw_cnt,
            'MHAL_DISP_GetDevIrqById': self._disp_get_irq,
            'MHAL_DISP_DeviceGetInstance': self._disp_get_inst,
            'MHAL_DISP_DeviceGetDisplayInfo': self._disp_get_info,
            'MHAL_DISP_DeviceSetConfig': self._disp_set_cfg,
            'MHAL_RGN_GopInitByType': self._rgn_gop_init,
            'MHAL_RGN_GopDeinitByType': self._rgn_gop_deinit,
            'MHAL_RGN_GopSetOutputFormat': self._rgn_set_outfmt,
            'MHAL_RGN_GopSetColorkey': self._rgn_set_ckey,
            'MHAL_RGN_GopSetBaseWindow': self._rgn_set_basewin,
            'MHAL_RGN_GopGwinEnable': self._rgn_gwin_en,
            'MHAL_RGN_GopGwinDisable': self._rgn_gwin_dis,
            'MHAL_RGN_GopSetAlphaType': self._rgn_set_alpha_type,
            'MHAL_RGN_GopSetArgb1555AlphaVal': self._rgn_set_1555_alpha,
            'MHAL_RGN_GopSetAlphaZeroOpaque': self._rgn_set_alpha_zero,
            'MHAL_RGN_GopGwinSetPixelFormat': self._rgn_set_pixfmt,
            'MHAL_RGN_GopGwinSetWindow': self._rgn_set_gwin_win,
            'MHAL_RGN_GopGwinSetBuffer': self._rgn_set_gwin_buf,
            'MHAL_RGN_GopSetPalette': self._rgn_set_palette,
            'MHAL_RGN_GetChipCapability': self._rgn_get_cap,
            'dbg_print_stub': self._dbg_print,
        }

        data = {
            '_ctype': build_ctype_table(),
            'kmalloc_caches': bytes(64 * 4),
            'registered_fb': bytes(32 * 4),
            'system_wq': struct.pack('<I', 0x5E000100),
            'system_percpu_wq': struct.pack('<I', 0x5E000100),
            'param_ops_charp': bytes(32),
        }
        self.m = Ko(ko_path, handlers, data=data)
        self.llseek_addr = self.m.add_stub('llseek_stub')
        self.dbg_print_addr = self.m.add_stub('dbg_print_stub')
        # Set current_thread_info()->addr_limit at (sp & ~0x1fff) + 8 to 0xBF000000 (USER_DS)
        ti_base = (STACK + STACK_SZ - 0x1000) & ~0x1FFF
        self.m.write(ti_base + 8, struct.pack('<I', 0xBF000000))
        # Also prepare cache pointers in kmalloc_caches (16..256 byte slabs)
        kc = self.m.syms.get('kmalloc_caches')
        for i in range(16 if kc else 0):
            self.m.write(kc + i * 4, struct.pack('<I', 0x100 + i * 64))

    def clear_events(self):
        self.events.clear()

    def gop_write(self, *call):
        """A GOP setting: recorded with the values it replaces, so the compare sees what it changes (seen)."""
        ev = GopWrite(call)
        ev.olds, ev.sets = {}, gop_state(call, self.gop)
        for key, val in ev.sets:
            ev.olds.setdefault(key, self.gop.get(key, MISSING))
            self.gop[key] = val
        self.events.append(ev)

    def _nop(self, m, a):
        return 0

    def _printk(self, m, a):
        return 0

    def _snprintf(self, m, a):
        dst, size, fmt_p = a[0], a[1], a[2]
        s = fmt_c(m, m.cstr(fmt_p), [a[3]]).encode('latin1')
        if size > 0:
            n = min(len(s), size - 1)
            m.write(dst, s[:n] + b'\0')
        return len(s)

    def _sprintf(self, m, a):
        dst, fmt_p = a[0], a[1]
        s = fmt_c(m, m.cstr(fmt_p), [a[2], a[3]]).encode('latin1')
        m.write(dst, s + b'\0')
        return len(s)

    def _strcmp(self, m, a):
        s1, s2 = m.cstr(a[0]), m.cstr(a[1])
        return 0 if s1 == s2 else (-1 if s1 < s2 else 1)

    def _strlen(self, m, a):
        return len(m.cstr(a[0]))

    def _strchr(self, m, a):
        s = m.cstr(a[0])
        ch = a[1] & 0xFF
        if ch == 0:
            return a[0] + len(s)
        idx = s.find(bytes([ch]))
        return (a[0] + idx) if idx >= 0 else 0

    def _strncpy(self, m, a):
        dst, src, n = a[0], a[1], a[2]
        s = m.cstr(src, n)
        out = s[:n] + b'\0' * max(0, n - len(s))
        m.write(dst, out)
        return dst

    def _strncmp(self, m, a):
        s1, s2 = m.cstr(a[0], a[2]), m.cstr(a[1], a[2])
        return 0 if s1 == s2 else (-1 if s1 < s2 else 1)

    def _memchr(self, m, a):
        idx = m.read(a[0], a[2]).find(bytes([a[1] & 0xFF])) if a[2] else -1
        return a[0] + idx if idx >= 0 else 0

    def _memzero(self, m, a):
        if a[1]:
            m.write(a[0], bytes(a[1]))
        return a[0]

    def _memcpy(self, m, a):
        if a[2]:
            m.write(a[0], m.read(a[1], a[2]))
        return a[0]

    def _memset(self, m, a):
        if a[2]:
            m.write(a[0], bytes([a[1] & 0xFF]) * a[2])
        return a[0]

    def _memcmp(self, m, a):
        b1, b2 = m.read(a[0], a[2]), m.read(a[1], a[2])
        return 0 if b1 == b2 else (-1 if b1 < b2 else 1)

    def _uidiv(self, m, a):
        return (a[0] // a[1]) if a[1] else 0

    def _idiv(self, m, a):
        x, y = s32(a[0]), s32(a[1])
        if not y:
            return 0
        q = abs(x) // abs(y)
        return (-q if (x < 0) ^ (y < 0) else q) & 0xFFFFFFFF

    def _uidivmod(self, m, a):
        if not a[1]:
            return (0, 0)
        return (a[0] // a[1], a[0] % a[1])

    def _kmalloc(self, m, a):
        sz = max(a[0], 1)
        return m.alloc(bytes(sz), align=8)

    def _kmem_cache_alloc(self, m, a):
        # Allocate generous zeroed block (256 bytes covers both ini nodes and cursor_state)
        return m.alloc(bytes(256), align=8)

    def _kfree(self, m, a):
        return 0

    def _parse_int(self, m, s_ptr, base, bits):
        if not s_ptr:
            return None
        s = m.cstr(s_ptr).decode('latin1').strip()
        if not s:
            return None
        try:
            v = int(s, base)
        except ValueError:
            return None
        if v < 0 or v >= (1 << bits):
            return None
        return v

    def _kstrtou8(self, m, a):
        v = self._parse_int(m, a[0], a[1], 8)
        if v is None:
            return -22
        m.write(a[2], struct.pack('<B', v))
        return 0

    def _kstrtou16(self, m, a):
        v = self._parse_int(m, a[0], a[1], 16)
        if v is None:
            return -22
        m.write(a[2], struct.pack('<H', v))
        return 0

    def _kstrtouint(self, m, a):
        v = self._parse_int(m, a[0], a[1], 32)
        if v is None:
            return -22
        m.write(a[2], struct.pack('<I', v))
        return 0

    def _schedule(self, m, a):
        self.events.append(('schedule',))
        if self.frames_at is None:
            raise RuntimeError('a frame wait in a case without a running display')
        if self.stalled:            # a display that sends no frames: a wait without an end is cut here
            self.stalled_waits += 1
            if self.stalled_waits > 20:
                raise RuntimeError('a frame wait that never ends')
            return 0
        for _fn, cookie, _name in self.irq_handlers.values():
            at = cookie + self.frames_at
            m.write(at, struct.pack('<I', m.u32(at) + 1))
        return 0

    def _schedule_timeout(self, m, a):
        # a wait with a limit: a frame ends it with time left, a display that sends none at its limit
        self._schedule(m, a)
        return 0 if self.stalled else max(a[0] - 1, 1)

    def _prepare_wait(self, m, a):
        # a signal pending ends an interruptible wait (TASK_INTERRUPTIBLE, 1) before it sleeps
        return -512 if self.sig_pending and a[2] == 1 else 0

    def _wake_up(self, m, a):
        self.events.append(('wake_up',))
        return 0

    def _queue_work_on(self, m, a):
        work_ptr = a[2]
        self.queued_works.append(work_ptr)
        self.events.append(('queue_work',))
        return 1

    def _register_chrdev(self, m, a):
        name = m.cstr(a[3]).decode('latin1')
        self.events.append(('register_chrdev', a[0], a[1], a[2], name))
        return self.chrdev_major

    def _unregister_chrdev(self, m, a):
        name = m.cstr(a[3]).decode('latin1')
        self.events.append(('unregister_chrdev', a[0], a[1], a[2], name))
        return 0

    def _class_create(self, m, a):
        name = m.cstr(a[1]).decode('latin1')
        self.events.append(('class_create', name))
        self.cls_ptr = m.alloc(bytes(self.L.CLASS_SIZE))
        return self.cls_ptr

    def _class_destroy(self, m, a):
        self.events.append(('class_destroy', a[0] == self.cls_ptr))
        return 0

    def _device_create(self, m, a):
        # CamDeviceCreate(cls, parent, devt, drvdata, fmt) == device_create(cls, parent, devt, drvdata, fmt)
        fmt_p = m.stack_arg(0)
        name = m.cstr(fmt_p).decode('latin1') if fmt_p else ''
        self.events.append(('device_create', a[0] == self.cls_ptr, a[2], name))
        self.dev_ptr = m.alloc(bytes(0x100))
        return self.dev_ptr

    def _device_destroy(self, m, a):
        self.events.append(('device_destroy', a[0] == self.cls_ptr, a[1]))
        return 0

    def _camos_irq_req(self, m, a):
        irq, fn, name_p, cookie = a[0], a[1], a[2], a[3]
        name = m.cstr(name_p).decode('latin1')
        self.irq_handlers[irq] = (fn, cookie, name)
        self.events.append(('irq_request', irq, name))
        return 0

    def _camos_irq_free(self, m, a):
        irq, cookie = a[0], a[1]
        self.irq_handlers.pop(irq, None)
        self.events.append(('irq_free', irq))
        return 0

    def _request_threaded_irq(self, m, a):
        irq, fn, _tfn, flags = a[0], a[1], a[2], a[3]
        name_p = m.stack_arg(0)
        cookie = m.stack_arg(1)
        name = m.cstr(name_p).decode('latin1')
        self.irq_handlers[irq] = (fn, cookie, name)
        self.events.append(('irq_request', irq, name))
        return 0

    def _free_irq(self, m, a):
        irq, cookie = a[0], a[1]
        self.irq_handlers.pop(irq, None)
        self.events.append(('irq_free', irq))
        return 0

    def _filp_open(self, m, a):
        path = m.cstr(a[0]).decode('latin1')
        flags, mode = a[1], a[2]
        self.events.append(('filp_open', path, flags))
        if flags and self.write_fail == 'open':
            return -13 & 0xFFFFFFFF
        if flags == 0:  # O_RDONLY -> ini file
            if self.ini_bytes is None:
                return (-2) & 0xFFFFFFFF
            data = bytearray(self.ini_bytes)
        else:
            data = bytearray()
        fop = m.alloc(bytes(0x20))
        m.write(fop + self.L.FOP_LLSEEK_OFF, struct.pack('<I', self.llseek_addr))
        fp = m.alloc(bytes(0x80))
        m.write(fp + self.L.FILE_FOP_OFF, struct.pack('<I', fop))
        m.write(fp + self.L.FILE_POS_OFF, struct.pack('<q', 0))
        self.files[fp] = {'path': path, 'flags': flags, 'data': data, 'pos': 0}
        return fp

    def _llseek(self, m, a):
        # llseek(struct file *fp, loff_t off (r2,r3), int whence (stack[0]))
        fp = a[0]
        whence = m.stack_arg(0)
        f = self.files[fp]
        if whence == 2:  # SEEK_END
            f['pos'] = len(f['data'])
        elif whence == 0:  # SEEK_SET
            f['pos'] = 0
        m.write(fp + self.L.FILE_POS_OFF, struct.pack('<q', f['pos']))
        return (f['pos'] & 0xFFFFFFFF, (f['pos'] >> 32) & 0xFFFFFFFF)

    def _vfs_read(self, m, a):
        fp, buf, count, pos_p = a[0], a[1], a[2], a[3]
        f = self.files[fp]
        pos = struct.unpack('<q', m.read(pos_p, 8))[0]
        chunk = bytes(f['data'][pos:pos + count])
        m.write(buf, chunk)
        pos += len(chunk)
        m.write(pos_p, struct.pack('<q', pos))
        return len(chunk)

    def _kernel_read(self, m, a):
        """7.3: (file, buf, count, loff_t *pos); 4.9: (file, loff_t offset in r2:r3, buf, count), the position not
        given back."""
        if self.L.RELEASE != '4.9.227':
            return self._vfs_read(m, a)
        fp, pos, buf, count = a[0], a[2] | a[3] << 32, m.stack_arg(0), m.stack_arg(1)
        chunk = bytes(self.files[fp]['data'][pos:pos + count])
        m.write(buf, chunk)
        return len(chunk)

    def _kernel_write(self, m, a):
        """7.3: (file, buf, count, loff_t *pos); 4.9: (file, buf, count, loff_t pos on the stack)."""
        if self.L.RELEASE != '4.9.227':
            return self._vfs_write(m, a)
        return self._vfs_write(m, a[:3] + [None])

    def _vfs_write(self, m, a):
        fp, buf, count, pos_p = a[0], a[1], a[2], a[3]
        f = self.files[fp]
        chunk = m.read(buf, count // 2 if self.write_fail == 'short' else count)
        f['data'].extend(chunk)
        self.written_files[f['path']] = bytes(f['data'])
        self.events.append(('vfs_write', f['path'], len(chunk)))
        return len(chunk)

    def _filp_close(self, m, a):
        self.files.pop(a[0], None)
        return 0

    def _framebuffer_alloc(self, m, a):
        par_sz, dev = a[0], a[1]
        info = m.alloc(bytes(self.L.FB_INFO_SIZE))
        par = m.alloc(bytes(max(par_sz, 4)))
        m.write(info + self.L.FB_PAR_OFF, struct.pack('<I', par))
        self.fb_infos.append(info)
        return info

    def _framebuffer_release(self, m, a):
        self.events.append(('framebuffer_release',))
        return 0

    def _fb_alloc_cmap(self, m, a):
        self.events.append(('fb_alloc_cmap', a[1], a[2]))
        return 0

    def _fb_dealloc_cmap(self, m, a):
        self.events.append(('fb_dealloc_cmap',))
        return 0

    def _register_framebuffer(self, m, a):
        info = a[0]
        node = len(self.registered_fbs)
        if node == self.register_fail_at:
            self.events.append(('register_framebuffer', 'failed'))
            return -22 & 0xFFFFFFFF
        m.write(info + self.L.FB_NODE_OFF, struct.pack('<i', node))
        self.registered_fbs.append(info)
        rfb = self.m.syms.get('registered_fb')
        if rfb:
            m.write(rfb + node * 4, struct.pack('<I', info))
        self.events.append(('register_framebuffer', node))
        return 0

    def _unregister_framebuffer(self, m, a):
        info = a[0]
        node = struct.unpack('<i', m.read(info + self.L.FB_NODE_OFF, 4))[0]
        self.events.append(('unregister_framebuffer', node))
        return 0

    def _lock_fb_info(self, m, a):
        return 1

    def _remap_pfn_range(self, m, a):
        vma, addr, pfn, size = a[0], a[1], a[2], a[3]
        prot = self.prot_name(self.asked_prot, m.stack_arg(0))
        self.events.append(('remap_pfn_range', addr, pfn, size, prot))
        return -11 if self.remap_fail else 0

    def _copy_from_user(self, m, a):
        dst, src, n = a[0], a[1], a[2]
        if src == 0 or src >= 0xBF000000:
            return n
        m.write(dst, m.read(src, n))
        return 0

    def _copy_to_user(self, m, a):
        dst, src, n = a[0], a[1], a[2]
        if dst == 0 or dst >= 0xBF000000:
            return n
        m.write(dst, m.read(src, n))
        return 0

    def _put_user_1(self, m, a):
        # ARM __put_user_1(r0=addr, r1=limit, r2=val)
        addr, limit, val = a[0], a[1], a[2]
        if addr == 0 or addr > limit:
            return -14
        m.write(addr, struct.pack('<B', val & 0xFF))
        return 0

    def _proc_mkdir(self, m, a):
        name = m.cstr(a[0]).decode('latin1')
        self.events.append(('proc_mkdir', name))
        return PROC_FB

    def _proc_remove(self, m, a):
        if a[0]:
            self.events.append(('proc_remove', a[0]))
        return 0

    def _get_proc_dir(self, m, a):
        return 0x5E000210

    def _real_get_self_dir(self, m, a):
        return 0x5E000220

    def _get_mmap_info(self, m, a):
        name = m.cstr(a[0]).decode('latin1')
        out_p = a[1]
        self.events.append(('GetMmapInfo', name))
        if name in self.mmap_table:
            miu, addr, size = self.mmap_table[name]
            buf = m.alloc(struct.pack('<BBBBIIII', 0, 0, miu, 0, addr, size, 0, 0))
            m.write(out_p, struct.pack('<I', buf))
            return 1
        m.write(out_p, struct.pack('<I', 0))
        return 0

    def _sys_register_dev(self, m, a):
        info_p, _usr, dumps_p, _dir = a[0], a[1], a[2], a[3]
        mod_id = m.u32(info_p)
        self.sys_dumps = (m.u32(dumps_p), m.u32(dumps_p + 16))
        self.sys_hdl = 0x5E000300
        self.events.append(('mi_sys_RegisterDev', mod_id))
        return self.sys_hdl

    def _sys_unregister_dev(self, m, a):
        self.events.append(('mi_sys_UnRegisterDev', a[0] == self.sys_hdl))
        return 0

    def _sys_regist_cmd(self, m, a):
        name = m.cstr(a[0]).decode('latin1')
        argc, fn = a[1], a[2]
        self.sys_cmds[name] = (argc, fn)
        self.events.append(('mi_sys_RegistCommand', name, argc))
        return 0

    def _mma_alloc(self, m, a):
        owner = m.cstr(a[1]).decode('latin1') if a[1] else ''
        size, phy_p = a[2], a[3]
        self.events.append(('mi_sys_MMA_Alloc', owner, size))
        if self.mma_fail:
            return -12
        pa = self.next_mma_pa
        self.next_mma_pa += (size + 0xFFFF) & ~0xFFFF
        m.write(phy_p, struct.pack('<Q', pa))
        return 0

    def _mma_free(self, m, a):
        pa = a[0] | (a[1] << 32)
        self.events.append(('mi_sys_MMA_Free', pa))
        return 0

    def _vmap(self, m, a):
        pa = a[0] | (a[1] << 32)
        size, cached = a[2], a[3]
        self.events.append(('mi_sys_Vmap', pa, size, cached))
        if size == self.vmap_fail_size:
            return 0
        va = m.alloc(b'\xAA' * size, align=4096)
        self.vmap_mem[pa] = (va, size)
        self.va_to_pa[va] = pa
        return va

    def _unvmap(self, m, a):
        pa = self.va_to_pa.get(a[0], 0)
        self.events.append(('mi_sys_UnVmap', pa))
        return 0

    @staticmethod
    def bus(pa):
        return pa + 0x20000000

    def _miu2cpu(self, m, a):
        pa = a[0] | (a[1] << 32)
        cpu = self.bus(pa)
        self.events.append(('mi_sys_Miu2Cpu_BusAddr', pa))
        return (cpu & 0xFFFFFFFF, (cpu >> 32) & 0xFFFFFFFF)

    def _free_mmap_reserved(self, m, a):
        name = m.cstr(a[0]).decode('latin1')
        self.events.append(('mi_sys_FreeMMAPReservedArea', name))
        return 0

    def _recode_ts(self, m, a):
        # the record's line and name label the driver's own source: compared is that it is made, and when
        self.events.append(('mi_sys_RecodeTimeStamp',))
        return 0

    def _disp_hw_cnt(self, m, a):
        m.write(a[0], struct.pack('<I', 2))
        # a read: what a driver does with it shows as what it writes and returns
        return 1

    def _disp_get_irq(self, m, a):
        dev_id = a[0]
        irq = 50 + dev_id
        m.write(a[1], struct.pack('<I', irq))
        self.events.append(('MHAL_DISP_GetDevIrqById', dev_id, irq))
        return 1

    def _disp_get_inst(self, m, a):
        dev_id, out_p = a[0], a[1]
        inst = (0x5E001000 + dev_id * 0x10) if self.disp_active else 0
        m.write(out_p, struct.pack('<I', inst))
        # not an event: a driver asks for the instance wherever its structure needs it; what it does with one shows
        # as the display-info reads and the frame waits (schedule) of the live-display cases
        return 1 if inst else 0

    def _disp_get_info(self, m, a):
        w, h = self.disp_timing
        # disp_info: h_total, v_total, h_de_start, v_de_start, width, height, interlace, yuv; the CEA-861 timings
        # (720p60, 1080p60, 2160p30), another size with 1080p's blanking
        ht, vt, hs, vs = {(1280, 720): (1650, 750, 260, 25), (3840, 2160): (4400, 2250, 384, 82)}.get(
            (w, h), (w + 280, h + 45, 192, 41))
        m.write(a[1], struct.pack('<HHHHHHBB', ht, vt, hs, vs, w, h, 0, 0))
        # a read, not an event: what a driver does with the timing shows as the stretch window and its answers
        return 1

    def _disp_set_cfg(self, m, a):
        dev_id, cfg_p = a[0], a[1]
        etype = m.u32(cfg_p)
        color_id = m.read(cfg_p + 5, 1)[0]
        self.events.append(('MHAL_DISP_DeviceSetConfig', dev_id, etype, color_id))
        return 1

    def _rgn_gop_init(self, m, a):
        self.events.append(('MHAL_RGN_GopInitByType', a[0]))
        return 0

    def _rgn_gop_deinit(self, m, a):
        self.events.append(('MHAL_RGN_GopDeinitByType', a[0]))
        self.gop.clear()
        return 0

    def _rgn_set_outfmt(self, m, a):
        self.gop_write('MHAL_RGN_GopSetOutputFormat', a[0], a[1])
        return 0

    def _rgn_set_ckey(self, m, a):
        b = m.stack_arg(0)
        self.gop_write('MHAL_RGN_GopSetColorkey', a[0], a[1], a[2], a[3], b)
        return 0

    def _rgn_set_basewin(self, m, a):
        src = struct.unpack('<IIII', m.read(a[1], 16))
        dst = struct.unpack('<IIII', m.read(a[2], 16))
        self.gop_write('MHAL_RGN_GopSetBaseWindow', a[0], src, dst)
        return 0

    def _rgn_gwin_en(self, m, a):
        self.gop_write('MHAL_RGN_GopGwinEnable', a[0], a[1])
        return 0

    def _rgn_gwin_dis(self, m, a):
        self.gop_write('MHAL_RGN_GopGwinDisable', a[0], a[1])
        return 0

    def _rgn_set_alpha_type(self, m, a):
        self.gop_write('MHAL_RGN_GopSetAlphaType', a[0], a[1], a[2], a[3])
        return 0

    def _rgn_set_1555_alpha(self, m, a):
        self.gop_write('MHAL_RGN_GopSetArgb1555AlphaVal', a[0], a[1], a[2], a[3])
        return 0

    def _rgn_set_alpha_zero(self, m, a):
        self.gop_write('MHAL_RGN_GopSetAlphaZeroOpaque', a[0], a[1], a[2], a[3])
        return 0

    def _rgn_set_pixfmt(self, m, a):
        self.gop_write('MHAL_RGN_GopGwinSetPixelFormat', a[0], a[1], a[2])
        return 0

    def _rgn_set_gwin_win(self, m, a):
        pitch, x, y = m.stack_arg(0), m.stack_arg(1), m.stack_arg(2)
        self.gop_write('MHAL_RGN_GopGwinSetWindow', a[0], a[1], a[2], a[3], pitch, x, y)
        return 0

    def _rgn_set_gwin_buf(self, m, a):
        # (u32 gop, u32 gwin, u64 addr) -> r0=gop, r1=gwin, r2=lo, r3=hi
        pa = a[2] | (a[3] << 32)
        self.gop_write('MHAL_RGN_GopGwinSetBuffer', a[0], a[1], pa)
        return 0

    def _rgn_set_palette(self, m, a):
        # (gop, a, r, g, b, idx) -> r0..r3, stack[0]=b, stack[1]=idx
        b, idx = m.stack_arg(0) & 0xFF, m.stack_arg(1) & 0xFF
        self.gop_write('MHAL_RGN_GopSetPalette', a[0], a[1] & 0xFF, a[2] & 0xFF, a[3] & 0xFF, b, idx)
        return 0

    def _rgn_get_cap(self, m, a):
        cap, fmt = a[0], a[1]
        if (cap, fmt) in self.cap_overrides:
            return self.cap_overrides[(cap, fmt)]
        # Real Mercury6 MHAL_RGN_GetChipCapability (rgn-gop.md §4.6)
        if cap == 0:
            return 1 if fmt < 5 else 0
        if cap in (1, 2):
            return 1
        if cap in (3, 4):
            return 1 if fmt < 5 else 0xFFFFFFFF
        if cap == 5:
            return 16
        if cap == 6:
            return 8
        return 0xFFFFFFFF

    def _dbg_print(self, m, a):
        # h.print(struct sys_dbg h (r0=fn, r1=file), const char *fmt (r2), r3, stack...)
        fmt_b = m.cstr(a[2])
        self.dbg_lines.append(fmt_c(m, fmt_b, [a[3]]))
        return 0

    # --- High-level driver helpers ---
    def init(self):
        return s32(self.m.call('init_module', []))

    def cleanup(self):
        self.m.call('cleanup_module', [])

    def fb0(self):
        return self.registered_fbs[0]

    def fbop(self, info, off):
        ops = self.m.u32(info + self.L.FB_FBOPS_OFF)
        return self.m.u32(ops + off)

    def open_fb(self, info, user=1):
        return s32(self.m.call(self.fbop(info, self.L.FBOPS_OPEN), [info, user]))

    def release_fb(self, info, user=1):
        return s32(self.m.call(self.fbop(info, self.L.FBOPS_RELEASE), [info, user]))

    def destroy_fb(self, info):
        self.m.call(self.fbop(info, self.L.FBOPS_DESTROY), [info])

    def check_var(self, info, var_bytes):
        vp = self.m.alloc(var_bytes)
        r = s32(self.m.call(self.fbop(info, self.L.FBOPS_CHECK_VAR), [vp, info]))
        return r, self.m.read(vp, 0xa0)

    def set_par(self, info):
        return s32(self.m.call(self.fbop(info, self.L.FBOPS_SET_PAR), [info]))

    def setcolreg(self, info, regno, r, g, b, t):
        return s32(self.m.call(self.fbop(info, self.L.FBOPS_SETCOLREG), [regno, r, g, b, t, info]))

    def blank(self, info, mode):
        return s32(self.m.call(self.fbop(info, self.L.FBOPS_BLANK), [mode, info]))

    def pan_display(self, info, var_bytes):
        vp = self.m.alloc(var_bytes)
        r = s32(self.m.call(self.fbop(info, self.L.FBOPS_PAN_DISPLAY), [vp, info]))
        return r

    def put_var(self, info, var_bytes):
        """FBIOPUT_VSCREENINFO as the kernel runs it (fbmem.c fb_set_var, fb_pan_display): check_var, the var into
        info->var, set_par, then the pan with info->var itself. Not modelled: fb_set_cmap (the emulator's cmap is
        empty), the mode list and its notifiers. Returns the result and the var as the caller gets it back."""
        vp = self.m.alloc(var_bytes)
        if self.m.read(info + self.L.FB_VAR_OFF, 0xa0) == self.m.read(vp, 0xa0):
            return 0, self.m.read(vp, 0xa0)
        r = s32(self.m.call(self.fbop(info, self.L.FBOPS_CHECK_VAR), [vp, info]))
        var = self.m.read(vp, 0xa0)
        if r or struct.unpack_from('<I', var, 0x54)[0] & 0xf:      # FB_ACTIVATE_NOW only
            return r, var
        old = self.m.read(info + self.L.FB_VAR_OFF, 0xa0)
        self.m.write(info + self.L.FB_VAR_OFF, var)
        r = s32(self.m.call(self.fbop(info, self.L.FBOPS_SET_PAR), [info]))
        if r:
            self.m.write(info + self.L.FB_VAR_OFF, old)
            return r, var
        xres, yres, xv, yv, xo, yo = struct.unpack('<6I', self.m.read(info + self.L.FB_VAR_OFF, 24))
        xpan, ypan, ywrap = struct.unpack('<3H', self.m.read(info + self.L.FB_FIX_OFF + 0x24, 6))
        vmode = self.m.u32(info + self.L.FB_VAR_OFF + 0x84)
        lines = 0 if vmode & 0x100 else yres                   # FB_VMODE_YWRAP
        bad = (yo and (not (ywrap if vmode & 0x100 else ypan) or yo % (ywrap if vmode & 0x100 else ypan))) or \
              (xo and (not xpan or xo % xpan)) or yo > yv - lines or xo > xv - xres
        if not bad:
            self.m.call(self.fbop(info, self.L.FBOPS_PAN_DISPLAY), [info + self.L.FB_VAR_OFF, info])
        return 0, self.m.read(info + self.L.FB_VAR_OFF, 0xa0)

    def mmap_fb(self, info, start=0x10000000, size=0x100000, prot=0x1f, pgoff=0):
        vma = self.m.alloc(bytes(0x80))
        self.asked_prot = prot
        self.m.write(vma + self.L.VMA_START_OFF, struct.pack('<II', start, start + size))
        self.m.write(vma + self.L.VMA_PROT_OFF, struct.pack('<I', prot))
        self.m.write(vma + self.L.VMA_PGOFF_OFF, struct.pack('<I', pgoff))
        r = s32(self.m.call(self.fbop(info, self.L.FBOPS_MMAP), [info, vma]))
        out_prot = self.m.u32(vma + self.L.VMA_PROT_OFF)
        out_pgoff = self.m.u32(vma + self.L.VMA_PGOFF_OFF)
        return r, self.prot_name(prot, out_prot), out_pgoff

    def prot_name(self, asked, prot):
        """The mapping's protection as its kernel's own pgprot_noncached of the asked one, or the asked one left; else
        the number. The memory-type field is the one of the module's kernel's page tables (klayout)."""
        if prot == (asked & ~self.L.PTE_MT_MASK) | self.L.PTE_MT_UNCACHED:
            return 'uncached'
        return 'as asked' if prot == asked else prot

    def ioctl(self, info, cmd, buf_bytes=b'', arg_override=None):
        if arg_override is not None:
            p = arg_override
            n = 0
        else:
            n = max(len(buf_bytes), 64)
            p = self.m.alloc(buf_bytes + bytes(n - len(buf_bytes)))
        r = s32(self.m.call(self.fbop(info, self.L.FBOPS_IOCTL), [info, cmd, p]))
        out = self.m.read(p, len(buf_bytes)) if (arg_override is None and buf_bytes) else b''
        return r, out

    def suspend(self):
        """The class's dev_pm_ops when it has them, else (4.9) its own suspend with the message."""
        pm = self.m.u32(self.cls_ptr + self.L.CLASS_PM_OFF)
        if pm:
            return s32(self.m.call(self.m.u32(pm + self.L.PM_SUSPEND_OFF), [self.dev_ptr]))
        fn = self.m.u32(self.cls_ptr + self.L.CLASS_SUSPEND_OFF)
        return s32(self.m.call(fn, [self.dev_ptr, 0]))

    def resume(self):
        pm = self.m.u32(self.cls_ptr + self.L.CLASS_PM_OFF)
        if pm:
            return s32(self.m.call(self.m.u32(pm + self.L.PM_RESUME_OFF), [self.dev_ptr]))
        fn = self.m.u32(self.cls_ptr + self.L.CLASS_RESUME_OFF)
        return s32(self.m.call(fn, [self.dev_ptr]))

    def fire_vsync(self, irq=50):
        fn, cookie, _ = self.irq_handlers[irq]
        self.m.call(fn, [irq, cookie])

    def run_works(self):
        ran = 0
        while self.queued_works:
            w = self.queued_works.pop(0)
            fn = self.m.u32(w + self.L.WORK_FUNC_OFF)
            self.m.call(fn, [w])
            ran += 1
        return ran

    def proc_dump(self):
        self.dbg_lines.clear()
        fn = self.sys_dumps[0]
        r = s32(self.m.call(fn, [self.dbg_print_addr, 0, 0, 0]))
        return r, ''.join(self.dbg_lines)

    def proc_cmd(self, name, args):
        """The command's return; what it printed is left in dbg_lines."""
        self.dbg_lines.clear()
        argc, fn = self.sys_cmds[name]
        argv_ptrs = [self.m.alloc(s.encode('latin1') + b'\0') for s in [name] + list(args)]
        argv = self.m.alloc(struct.pack(f'<{len(argv_ptrs)}I', *argv_ptrs))
        # cmd_fn(struct sys_dbg h (r0, r1), u32 dev (r2), u32 argc (r3), char **argv (stack[0]), void *usr (stack[1]))
        return s32(self.m.call(fn, [self.dbg_print_addr, 0, 0, len(argv_ptrs), argv, 0]))

    def read_var(self, info):
        return self.m.read(info + self.L.FB_VAR_OFF, 0xa0)

    def read_fix(self, info):
        return self.m.read(info + self.L.FB_FIX_OFF, 0x44)


def make_var(xres=1600, yres=900, xv=1600, yv=900, xo=0, yo=0, bpp=32,
             r=(16, 8), g=(8, 8), b=(0, 8), a=(24, 8), gray=0, vmode=0):
    buf = bytearray(0xa0)
    struct.pack_into('<IIIIIIII', buf, 0x00, xres, yres, xv, yv, xo, yo, bpp, gray)
    struct.pack_into('<III', buf, 0x20, r[0], r[1], 0)
    struct.pack_into('<III', buf, 0x2c, g[0], g[1], 0)
    struct.pack_into('<III', buf, 0x38, b[0], b[1], 0)
    struct.pack_into('<III', buf, 0x44, a[0], a[1], 0)
    struct.pack_into('<I', buf, 0x84, vmode)
    return bytes(buf)


def no_pad(cmd, got):
    """FBIOGET_DISPLAYLAYER_ATTRIBUTES: the three bytes after bPreMul are padding (the vendor's hold stack bytes)."""
    rc, b = got
    return (rc, b[:0x21] + bytes(3) + b[0x24:]) if cmd == FBIOGET_DISPLAYLAYER_ATTR and len(b) == 52 else got


def off_screen_0(size):
    """A window size the vendor's narrows from a negative one (an icon off the screen) is 0 in ours; the
    vendor's gives it as 32 bits after a move, as 16 after an icon."""
    size &= 0xffffffff
    return 0 if size >= 0x80000000 or 0x8000 <= size <= 0xffff else size


class CursorWindow:
    """A move of the vendor's cursor adds the hotspot to the clipped window size, ours keeps the clipped
    size; a size below 0 is 0. Ours' want, built from the vendor's run: its windows with the hotspot it keeps
    (GET) taken off where a move placed them, and a window programmed only where it then differs from the one ours
    shows. Own-fbdev2: a new icon's window is programmed only once the icon is in, so ours' want drops the window the
    vendor's makes around the back buffer of an icon it fails to copy."""
    WIN, BUF, FMT = 'MHAL_RGN_GopGwinSetWindow', 'MHAL_RGN_GopGwinSetBuffer', 'MHAL_RGN_GopGwinSetPixelFormat'

    def __init__(self, gop):
        self.gop = gop
        self.v_shown = self.o_shown = None      # (pixfmt event, window event, buffer event) on the GOP
        self.placed_by_move = False

    def call(self, mask, rc, hot, events, ours):
        """The vendor's events of one FBIOSET_CURSOR_ATTRIBUTE -> ours'; ours: the env, for the window its GOP held."""
        events = list(events)
        if rc != 0 and mask & 1:
            events = [e for e in events if e[0] not in (self.WIN, self.BUF, self.FMT) or e[1] != self.gop]
        if rc != 0 or not mask & 3:
            return events
        wins = [i for i, e in enumerate(events) if e[0] == self.WIN and e[1] == self.gop]
        scanned = bool(wins) if not mask & 1 else True        # a new icon always moves the window to its buffer
        grow = (hot[0], hot[1]) if mask & 2 else (0, 0)
        self.placed_by_move = bool(mask & 2)
        at = wins[-1] if scanned and wins else None
        if at is not None:
            self.v_shown = (events[at - 1], events[at], events[at + 1])
        fmt, win, buf = self.v_shown
        held_fmt = win.sets[0][1][-1] if hasattr(win, 'sets') else fmt[3]
        win = GopWrite(win[:3] + (off_screen_0(win[3] - grow[0]), off_screen_0(win[4] - grow[1])) + win[5:])
        keys = [(k, win[1], win[2]) for k in ('format', 'window', 'address')]
        held = {k: next((e.olds[k] for e in ours.events if k in getattr(e, 'olds', {})), ours.gop.get(k, MISSING))
                for k in keys}

        def on_ours(e):         # a vendor GWIN write as replacing the GWIN ours' GOP held
            n = GopWrite(e)
            n.sets, n.olds = e.sets, {**e.olds, **{k: v for k, v in held.items() if k in e.olds}}
            return n
        win.sets, win.olds = [(keys[1], (*win[3:], held_fmt))], {keys[1]: held[keys[1]]}
        fmt, buf = on_ours(fmt), on_ours(buf)
        for i, e in enumerate(events):
            if any(k in getattr(e, 'olds', {}) for k in keys):
                events[i] = on_ours(e)
        want = (fmt, win, buf)
        same = self.o_shown is not None and want[1:] == self.o_shown[1:]
        if at is not None:
            del events[at - 1:at + 2]
            if not same:
                events[at - 1:at - 1] = want
        elif not same:
            end = len(events)
            while end and events[end - 1][0] == 'schedule':
                end -= 1
            events[end:end] = want
        if not same:
            self.o_shown = want
        return events

    def dump(self, text, hot):
        """The vendor's dump -> ours': the window size as ours placed it."""
        grow = hot if self.placed_by_move else (0, 0)
        return re.sub(r'Cursor Gwin Size\[(-?\d+),(-?\d+)\]', lambda m: f'Cursor Gwin Size[{off_screen_0(int(m[1]) - grow[0])},'
                      f'{off_screen_0(int(m[2]) - grow[1])}]', text)


class CursorAlpha:
    """An alpha record that turns the cursor's blending off is kept by ours, so its read and its dump give
    it back; the vendor's keeps the last one that was on. Ours' want: the vendor's answer with that record in it."""

    def __init__(self):
        self.off = None

    def call(self, mask, rc, alpha):
        if rc == 0 and mask & 4:
            self.off = None if alpha[0] else alpha

    def get(self, got):
        rc, body = got
        return got if self.off is None or rc else (rc, body[:16] + self.off + body[23:])

    def dump(self, text):
        if self.off is None:
            return text
        a = self.off
        return re.sub(r'Cursor AlphaBlend Enable=\d+\nCursor MultiAlpha Enable=\d+\nCursor Global Alpha Val=0x[0-9a-f]+\n'
                      r'Cursor Alpha0=0x[0-9a-f]+,Alpha1=0x[0-9a-f]+,',
                      f'Cursor AlphaBlend Enable=0\nCursor MultiAlpha Enable={a[1]}\nCursor Global Alpha Val={a[5]:#x}\n'
                      f'Cursor Alpha0={a[3]:#x},Alpha1={a[4]:#x},', text)


def var_lines(env, info, var):
    """How many lines of var's virtual width the plane's memory holds, counted in bytes."""
    xv, bpp = struct.unpack_from('<I', var, 8)[0], struct.unpack_from('<I', var, 0x18)[0]
    pb = 4 if bpp == 32 else 2 if bpp == 16 else 1
    return env.m.u32(info + env.L.FB_SMEM_LEN_OFF) // (xv * pb) if xv else None


def decided_check_var(env, info, vb):
    """Ours' want from the vendor's check_var: a height of 0 asked as the current height, and every
    asked virtual line in the memory (the vendor counts the current height's)."""
    rc, out = env.check_var(info, vb)
    var = bytearray(vb)
    if rc != -22 and not struct.unpack_from('<I', var, 4)[0]:     # past the format checks, the height defaults
        struct.pack_into('<I', var, 4, struct.unpack_from('<I', env.read_var(info), 4)[0])
        rc, out = env.check_var(info, bytes(var))
    lines = var_lines(env, info, out)
    if rc in (0, -12) and lines is not None:
        rc = -12 if lines < struct.unpack_from('<I', out, 12)[0] else 0
    return rc, out


def decided_set_par(env, info):
    """Ours' want from the vendor's set_par: too few virtual lines become as many whole pages (up to
    three) as the memory holds, counted in bytes (the vendor's in bits)."""
    before = env.read_var(info)
    rc = env.set_par(info)
    var = bytearray(env.read_var(info))
    yres, yv = struct.unpack_from('<I', before, 4)[0], struct.unpack_from('<I', before, 12)[0]
    if yv < yres:
        lines = var_lines(env, info, var)
        struct.pack_into('<I', var, 12, min(3, lines // yres) * yres if lines is not None and yres else 0)
    return rc, bytes(var)


def decided_open(env, rc, events):
    """An open: ours checks the mode before it touches the GOP, so a refused open leaves the GOP and the interrupt alone
    (the vendor's sets the plane's base and takes the interrupt first); ARGB1555's levels an open gives (GET, the dump)
    are set after the format's defaults, so they are what the GOP holds (the vendor's then writes level 0 back to 0)."""
    out, full, hooked = [], set(), []
    for e in events:
        if rc and (e[0] in ('MHAL_DISP_GetDevIrqById', 'irq_request') or isinstance(e, GopWrite)):
            hooked += [e] if not isinstance(e, GopWrite) else []
            continue
        if e[0] == 'MHAL_RGN_GopSetArgb1555AlphaVal' and e[3] == 0:
            if e[4] == 0xff:
                full.add(e[1:3])
            elif e[1:3] in full:
                env.gop[('1555 level', *e[1:3], 0)] = 0xff      # the vendor's GOP from here as ours holds it
                continue
        out.append(e)
    return out, hooked


def decided_dump(env, text):
    """The dump after an open: ours shows the GWIN's address the open set (the vendor's 0 until the next scan-out)."""
    def plane(m):
        if 'Gop ID=' not in m[0]:
            return m[0]
        gop = int(re.search(r'Gop ID=(\d+)', m[0])[1]) + 8
        gwin = int(re.search(r'Gwin ID=(\d+)', m[0])[1])
        return m[0].replace('Gwin PhyAddr=0x0\n', f'Gwin PhyAddr={env.gop.get(("address", gop, gwin), 0):#x}\n')
    return re.sub(r'Framebuffer id = .*\n(?:(?!Framebuffer id|#).*\n)*', plane, text)


def decided_colreg(info_visual, events):
    """A true-colour palette entry is the console's pixel only: ours writes no GOP palette for it."""
    return [e for e in events if not (info_visual in (2, 4) and e[0] == 'MHAL_RGN_GopSetPalette')]


def per_plane(events):
    """Own-fbdev3: ours loads and unloads plane by plane; the vendor's two passes (every palette, then every registration;
    every plane hidden and freed, then every one unregistered) put in that order."""
    ev, names = list(events), [e[0] for e in events]
    if 'fb_alloc_cmap' in names:
        i = names.index('fb_alloc_cmap')
        n = 0
        while names[i + n:i + n + 1] == ['fb_alloc_cmap']:
            n += 1
        if all(x == 'register_framebuffer' for x in names[i + n:i + 2 * n]):
            ev[i:i + 2 * n] = [x for pair in zip(ev[i:i + n], ev[i + n:i + 2 * n]) for x in pair]
    if 'unregister_framebuffer' in names:
        u = names.index('unregister_framebuffer')
        drops = [k for k in range(u) if names[k] == 'MHAL_RGN_GopGwinDisable']
        n = 0
        while names[u + 3 * n:u + 3 * n + 1] == ['unregister_framebuffer']:
            n += 1
        if n > 1 and len(drops) >= n:
            starts = drops[-n:] + [u]
            ev[starts[0]:u + 3 * n] = [x for k in range(n) for x in ev[starts[k]:starts[k + 1]] + ev[u + 3 * k:u + 3 * k + 3]]
    return ev


def decided_cleanup(env, events):
    """Ours' unload from the vendor's: no media-heap free of an mmap.ini area, /proc/mi_modules/fb gone."""
    areas = {addr for _miu, addr, _size in env.mmap_table.values()}
    out = []
    for e in per_plane(events):
        if e[0] == 'mi_sys_MMA_Free' and e[1] in areas:
            continue
        out.append(e)
        if e[0] == 'mi_sys_UnRegisterDev':
            out.append(('proc_remove', PROC_FB))
    return out


def decided_mmap(env, info, kw, got, events):
    """Ours' mmap from the vendor's: the plane's own address mapped (where the vendor's maps the caller's
    offset, an mmap.ini plane), a length past the plane refused before anything is set."""
    smem_start, smem_len = struct.unpack_from('<II', env.read_fix(info), 0x10)
    if kw.get('size', 0x100000) > smem_len:
        prot = kw.get('prot', 0x1f)
        return (-22, env.prot_name(prot, prot), kw.get('pgoff', 0)), []
    if any(e[0] == 'mi_sys_Miu2Cpu_BusAddr' for e in events):
        return got, events
    page = env.bus(smem_start) >> 12
    return (got[0], got[1], page), [('mi_sys_Miu2Cpu_BusAddr', smem_start)] + \
        [e[:2] + (page,) + e[3:] if e[0] == 'remap_pfn_range' else e for e in events]


def cursor_hot(env):
    """The hotspot the driver keeps, as FBIOGET_CURSOR_ATTRIBUTE gives it."""
    return struct.unpack_from('<II', env.ioctl(env.fb0(), FBIOGET_CURSOR_ATTR, bytes(52))[1], 8)


def random_cases(vendor_ko, ours_ko, check, decided, seed=1):
    """Random inputs, the same for both drivers (fixed seed): the paths the scripted cases above take once."""
    import random
    rng = random.Random(seed)

    def pair(**kw):
        return FbEnv(vendor_ko, frames_at=0x38, **kw), FbEnv(ours_ko, frames_at=0, **kw)

    base = open(DEF_INI, 'rb').read()

    def ini(layer=1, fmt=5, outc=0, w=1600, h=900, kib=8192, cursor=(0, 6, 1), second=None):
        t = (f'[FB_DEVICE]\nFB_HWLAYER_ID = {layer}\nFB_HWWIN_ID = 0\nFB_HWLAYER_DST = 3\nFB_HWWIN_FORMAT = {fmt}\n'
             f'FB_HWLAYER_OUTPUTCOLOR = {outc}\nFB_WIDTH = {w}\nFB_HEIGHT = {h}\nFB_TIMMING_WIDTH = 1920\n'
             f'FB_TIMMING_HEIGHT = 1080\nFB_MMAP_NAME = E_MMAP_ID_FB\nFB_BUFFER_LEN = {kib}\n')
        if second:
            t += (f'[FB_DEVICE]\nFB_HWLAYER_ID = {second[0]}\nFB_HWWIN_ID = 0\nFB_HWLAYER_DST = 3\n'
                  f'FB_HWWIN_FORMAT = {second[1]}\nFB_HWLAYER_OUTPUTCOLOR = {second[2]}\nFB_WIDTH = 800\nFB_HEIGHT = 600\n'
                  'FB_TIMMING_WIDTH = 1920\nFB_TIMMING_HEIGHT = 1080\nFB_MMAP_NAME = E_MMAP_ID_FB2\nFB_BUFFER_LEN = 2048\n')
        if cursor:
            t += (f'[FB_CURSOR]\nFB_HWLAYER_ID = {cursor[0]}\nFB_HWWIN_ID = 0\nFB_HWLAYER_DST = 3\n'
                  f'FB_HWWIN_FORMAT = {cursor[1]}\nFB_HWLAYER_OUTPUTCOLOR = {cursor[2]}\nFB_MMAP_NAME = E_MMAP_ID_HW_CURSOR\n')
        return t.encode()

    def state(e):
        if not e.registered_fbs:
            return None
        return [(e.read_var(i), e.read_fix(i)) for i in e.registered_fbs]

    # -- the ini file and the first open
    inis = {
        'camera': base, 'no cursor': base.split(b'[FB_CURSOR]')[0], 'empty': b'', 'two planes': ini(second=(3, 6, 1)),
        'cursor on layer 1': ini(layer=0, fmt=6, w=640, h=480, kib=2048, cursor=(1, 6, 1)),
        'hex number': base.replace(b'FB_WIDTH = 1600', b'FB_WIDTH = 0x640'),
        'gwin 300': base.replace(b'FB_HWWIN_ID = 0', b'FB_HWWIN_ID = 300', 1),
        'width 70000': base.replace(b'FB_WIDTH = 1600', b'FB_WIDTH = 70000'),
        'no width': base.replace(b'FB_WIDTH = 1600\n', b''), 'no length': base.replace(b'FB_BUFFER_LEN = 8192\n', b''),
        'tabs, comments, CRLF': base.replace(b' = ', b'\t=  ').replace(b'\n', b' # x\r\n'),
        'layer 5': base.replace(b'FB_HWLAYER_ID = 1', b'FB_HWLAYER_ID = 5'),
        'odd width': base.replace(b'FB_WIDTH = 1600', b'FB_WIDTH = 1601'),
        'quotes, ; comments': base.replace(b'FB_MMAP_NAME = E_MMAP_ID_FB', b'FB_MMAP_NAME = " E_MMAP_ID_FB"" ; fb')
                                  .replace(b'FB_WIDTH = 1600', b'FB_WIDTH = "1600";')
                                  .replace(b'FB_HEIGHT = 900', b'; FB_HEIGHT = 2\nFB_HEIGHT = 900'),
        # the planes: as many as [FB_DEVICE] sections, read from the first one on, whatever the names that follow
        'device, cursor, device': ini() + ini(cursor=None).replace(b'FB_MMAP_NAME = E_MMAP_ID_FB', b'FB_MMAP_NAME = E_MMAP_ID_FB2'),
        'device, other, device': ini(cursor=None) + b'[OTHER]\nFB_WIDTH = 64\nFB_HEIGHT = 32\n' + ini(cursor=None, w=320, h=240),
        # FB_BUFFER_LEN only for a plane without an mmap.ini area
        'bad length': base.replace(b'FB_BUFFER_LEN = 8192', b'FB_BUFFER_LEN = 8k'),
    }
    for f in range(0, 12):      # from 12 on the vendor's reads past its format table
        inis[f'format {f}'] = ini(fmt=f)
    for layer in range(4):
        inis[f'layer {layer} ARGB1555 YUV out'] = ini(layer=layer, fmt=6, outc=1)
    mmaps = {'none': {}, 'fb': {'E_MMAP_ID_FB': (0, 0x18000000, 0x900000)},
             'fb+cursor': {'E_MMAP_ID_FB': (0, 0x18000000, 0x900000), 'E_MMAP_ID_HW_CURSOR': (1, 0x98800000, 0x20000)}}
    for name, text in inis.items():
        for mname, mm in mmaps.items():
            if mname != 'none' and name not in ('camera', 'no cursor', 'cursor on layer 1', 'bad length'):
                continue
            v, o = pair(ini_bytes=text, mmap_table=mm, disp_active=False)
            rv, ro = v.init(), o.init()
            want = per_plane(v.events)
            if rv:      # a failed load: ours takes its node and class back, the vendor's leaves them registered
                want += [('device_destroy', True, 240 << 20), ('class_destroy', True), ('unregister_chrdev', 240, 0, 256, 'sstarfb')]
            # each plane's colour engine by its own layer and output colour
            own_engine = {'two planes': ('MHAL_DISP_DeviceSetConfig', 1, 2, 1),
                          'device, cursor, device': ('MHAL_DISP_DeviceSetConfig', 0, 2, 1)}
            if name in own_engine:
                at = [i for i, x in enumerate(want) if x[0] == 'MHAL_DISP_DeviceSetConfig'][1]
                want[at] = own_engine[name]
            check(f'ini {name} / mmap {mname}: init [decided: a failed load unregisters, each plane its own engine]',
                  (rv, want, state(v)), (ro, o.events, state(o)))
            if v.registered_fbs and o.registered_fbs:
                later_hooks = []
                for k in range(len(v.registered_fbs)):
                    v.clear_events(); o.clear_events()
                    rv = v.open_fb(v.registered_fbs[k], 1); ro = o.open_fb(o.registered_fbs[k], 1)
                    want, hooked = decided_open(v, rv, v.events)
                    later_hooks += hooked
                    check(f'ini {name} / mmap {mname}: open fb{k} [decided: a refused open touches nothing, '
                          f'ARGB1555 levels as given]', (rv, want, state(v)), (ro, o.events, state(o)))
                for k in range(len(v.registered_fbs)):
                    for gi, cmd, n in ((0, FBIOGET_GLOBAL_ALPHA, 7), (1, FBIOGET_DISPLAYLAYER_ATTR, 52)):
                        check(f'ini {name} / mmap {mname}: fb{k} get {gi}',
                              no_pad(cmd, v.ioctl(v.registered_fbs[k], cmd, bytes(n))),
                              no_pad(cmd, o.ioctl(o.registered_fbs[k], cmd, bytes(n))))
                    # the key a plane has, set again: taken whatever the format (YUV422 too)
                    check(f'ini {name} / mmap {mname}: fb{k} set the key it has',
                          v.ioctl(v.registered_fbs[k], FBIOSET_COLORKEY, bytes(4))[0],
                          o.ioctl(o.registered_fbs[k], FBIOSET_COLORKEY, bytes(4))[0])
                v.clear_events(); o.clear_events()
                cur = struct.pack('<IIII7s4sBIIIIIHH', 30, 40, 2, 2, b'\1' + bytes(6), bytes(4), 0, 0, 0, 0, 6, 0, 0x0a, 0)
                try:
                    rv = v.ioctl(v.fb0(), FBIOSET_CURSOR_ATTR, cur)[0]
                except RuntimeError as x:     # where the vendor's faults, ours refuses: not compared
                    print(f'note: ini {name} / mmap {mname}: the vendor faults setting the cursor up ({x})')
                    continue
                check(f'ini {name} / mmap {mname}: cursor up [decided: the interrupt a refused open did not take]',
                      (rv, later_hooks + v.events), (o.ioctl(o.fb0(), FBIOSET_CURSOR_ATTR, cur)[0], o.events))
                v.clear_events(); o.clear_events()
                v.cleanup(); o.cleanup()
                check(f'ini {name} / mmap {mname}: cleanup [decided: only its own freed, /proc gone]',
                      decided_cleanup(v, v.events), o.events)

    def opened(**kw):
        v, o = pair(disp_active=False, **kw)
        v.init(); o.init()
        v.open_fb(v.fb0(), 1); o.open_fb(o.fb0(), 1)
        v.clear_events(); o.clear_events()
        return v, o

    bitfields = [((16, 8), (8, 8), (0, 8), (24, 8)), ((11, 5), (5, 6), (0, 5), (0, 0)), ((8, 4), (4, 4), (0, 4), (12, 4)),
                 ((10, 5), (5, 5), (0, 5), (15, 1)), ((0, 16), (0, 16), (0, 16), (0, 0)), ((0, 8), (0, 8), (0, 8), (0, 0)),
                 ((11, 5), (6, 5), (1, 5), (0, 1)), ((0, 5), (5, 6), (11, 5), (0, 0)), ((16, 8), (8, 8), (0, 8), (0, 0))]

    def rand_var():
        r, g, b, a = rng.choice(bitfields)
        xr = rng.choice([0, 1, 64, 100, 101, 640, 800, 1024, 1280, 1600, 1920, 3840])
        yr = rng.choice([0, 1, 48, 480, 600, 720, 900, 1080, 2160])
        return make_var(xr, yr, rng.choice([0, xr, xr * 2, 1600, 4096]), rng.choice([0, yr, yr * 2, yr * 3, 3000]),
                        rng.choice([0, 0, 8, 16, 33]), rng.choice([0, 0, 100, 900]),
                        rng.choice([1, 2, 4, 8, 8, 12, 15, 16, 16, 16, 24, 32, 32, 48]), r=r, g=g, b=b, a=a,
                        gray=rng.choice([0, 0, 1]), vmode=rng.choice([0, 0, 0x200, 0x100, 1]))

    # -- check_var, set_par, pan
    v, o = opened()
    for n in range(300):
        vb = rand_var()
        check(f'random check_var {n} [decided: the asked lines in bytes]', decided_check_var(v, v.fb0(), vb),
              o.check_var(o.fb0(), vb))
    for n in range(120):
        vb = rand_var()
        v.m.write(v.fb0() + v.L.FB_VAR_OFF, vb); o.m.write(o.fb0() + o.L.FB_VAR_OFF, vb)
        check(f'random set_par {n} [decided: pages in bytes]', (decided_set_par(v, v.fb0()), v.read_fix(v.fb0()), v.events),
              ((o.set_par(o.fb0()), o.read_var(o.fb0())), o.read_fix(o.fb0()), o.events))
    for layer in (0, 1):
        v, o = opened(ini_bytes=ini(layer=layer, fmt=rng.choice([1, 2, 5, 6])))
        for n in range(80):
            vb = rand_var() if rng.random() < 0.4 else make_var(*struct.unpack('<8I', v.read_var(v.fb0())[:32])[:4],
                                                                    rng.choice([0, 4, 16]), rng.choice([0, 1, 100]))
            v.clear_events(); o.clear_events()
            check(f'random pan layer {layer} {n}', (v.pan_display(v.fb0(), vb), v.events),
                  (o.pan_display(o.fb0(), vb), o.events))

    # -- palette
    v, o = opened()
    for n in range(200):
        vis, gray, bf = rng.choice([0, 1, 2, 2, 3, 3, 4]), rng.choice([0, 1]), rng.choice(bitfields)
        for e in (v, o):
            vb = bytearray(make_var(1600, 900, 1600, 900, 0, 0, 32, r=bf[0], g=bf[1], b=bf[2], a=bf[3], gray=gray))
            e.m.write(e.fb0() + e.L.FB_VAR_OFF, bytes(vb))
            e.m.write(e.fb0() + e.L.FB_VISUAL_OFF, struct.pack('<I', vis))
            e.clear_events()
        args = (rng.choice([0, 1, 15, 16, 200, 255, 256, 300]),) + tuple(rng.choice([0, 0x12, 0xff, 0x100, 0x1234, 0xffff])
                                                                         for _ in range(4))
        pv = v.m.u32(v.fb0() + v.L.FB_PSEUDO_PAL_OFF); po = o.m.u32(o.fb0() + o.L.FB_PSEUDO_PAL_OFF)
        rv, ro = v.setcolreg(v.fb0(), *args), o.setcolreg(o.fb0(), *args)
        check(f'random setcolreg {n} [decided: no GOP palette in true colour]',
              (rv, decided_colreg(struct.unpack_from('<I', o.read_fix(o.fb0()), 32)[0], v.events), v.m.read(pv, 64)),
              (ro, o.events, o.m.read(po, 64)))

    # -- the 'F' ioctls in random order, on each layer kind and format
    def pack_la(x=0, y=0, dw=1920, dh=1080, bw=1600, bh=900, tw=1920, th=1080, premul=0, fmt=5, outc=0, dst=3, mask=0):
        return struct.pack('<IIIIIIIIB3xIIII', x, y, dw, dh, bw, bh, tw, th, premul, fmt, outc, dst, mask)
    gets = [(FBIOGET_SHOW, 1), (FBIOGET_SCREEN_LOCATION, 8), (FBIOGET_GLOBAL_ALPHA, 7), (FBIOGET_COLORKEY, 4),
            (FBIOGET_DISPLAYLAYER_ATTR, 52)]
    for layer, fmt, kib in [(1, 5, 8192), (1, 6, 8192), (0, 6, 2048), (0, 5, 8192), (2, 6, 4096), (3, 2, 8192), (1, 9, 8192)]:
        text = ini(layer=layer, fmt=fmt, w=rng.choice([640, 1600]), h=rng.choice([480, 900]), kib=kib)
        v, o = opened(ini_bytes=text)
        done = []       # the calls that changed both sides alike, to bring the vendor's back to ours'
        for n in range(150):
            k = rng.randrange(6)
            if k == 0:
                cmd, arg = FBIOSET_SHOW, bytes([rng.choice([0, 1, 2])])
            elif k == 1:
                cmd, arg = FBIOSET_SCREEN_LOCATION, struct.pack('<4H', rng.choice([0, 10, 100, 400]), rng.choice([0, 20, 300]),
                                                                rng.choice([0, 640, 800, 1600, 1700, 1920, 2000]),
                                                                rng.choice([0, 480, 600, 900, 950, 1080, 1200]))
            elif k == 2:
                cmd, arg = FBIOSET_GLOBAL_ALPHA, bytes([rng.choice([0, 1, 1, 2]), rng.choice([0, 1, 1, 2]), rng.choice([0, 1]),
                                                        rng.randrange(256), rng.randrange(256), rng.randrange(256), rng.randrange(3)])
            elif k == 3:
                cmd, arg = FBIOSET_COLORKEY, bytes([rng.choice([0, 1, 2]), rng.randrange(256), rng.randrange(256), rng.randrange(256)])
            elif k == 4:
                cmd, arg = FBIOSET_DISPLAYLAYER_ATTR, pack_la(
                    x=rng.choice([0, 0, 8, 10, 300]), y=rng.choice([0, 0, 20, 300]), dw=rng.choice([0, 640, 800, 1280, 1600, 1920, 2000]),
                    dh=rng.choice([0, 480, 600, 720, 900, 1080, 1100]), bw=rng.choice([0, 100, 101, 640, 800, 1280, 1600, 1920, 2000]),
                    bh=rng.choice([0, 1, 480, 600, 720, 900, 1080]), tw=rng.choice([1920, 1280]), th=rng.choice([1080, 720]),
                    premul=rng.choice([0, 1]), fmt=rng.choice([0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11]), outc=rng.choice([0, 1, 2]),
                    dst=rng.choice([0, 1, 3]), mask=rng.choice([1, 2, 3, 4, 8, 0x10, 0x20, 0x24, 0x27, 0x40, 0x58, 0x7f, 0xff,
                                                                rng.randrange(256)]))
            else:
                cmd, arg = rng.choice(gets)
                check(f'random ioctl L{layer} F{fmt} {n} get', no_pad(cmd, v.ioctl(v.fb0(), cmd, bytes(arg))),
                      no_pad(cmd, o.ioctl(o.fb0(), cmd, bytes(arg))))
                continue
            v.clear_events(); o.clear_events()
            o_was = o.read_var(o.fb0()), o.read_fix(o.fb0())
            rv, ro = v.ioctl(v.fb0(), cmd, arg)[0], o.ioctl(o.fb0(), cmd, arg)[0]
            if cmd == FBIOSET_DISPLAYLAYER_ATTR and (rv, ro) == (0, -22) and struct.unpack_from('<I', arg, 48)[0] & 0x24 == 0x20:
                # a format alone whose line the pitch step (16 bytes) does not take; the vendor's takes it
                xres, bpp = struct.unpack_from('<I', v.read_var(v.fb0()))[0], struct.unpack_from('<I', v.read_var(v.fb0()), 0x18)[0]
                decided(f'random ioctl L{layer} F{fmt} {n} {arg.hex()}: a format alone off the pitch step',
                        '-EINVAL, nothing changed', (rv, xres * bpp // 8 % 16 != 0),
                        (ro, o.events, (o.read_var(o.fb0()), o.read_fix(o.fb0())) == o_was), (0, True), (-22, [], True))
                v, o = opened(ini_bytes=text)
                for c, a in done:
                    v.ioctl(v.fb0(), c, a); o.ioctl(o.fb0(), c, a)
                continue
            done.append((cmd, arg))
            check(f'random ioctl L{layer} F{fmt} {n} {cmd:#x} {arg.hex()}', (rv, v.events, v.read_var(v.fb0()), v.read_fix(v.fb0())),
                  (ro, o.events, o.read_var(o.fb0()), o.read_fix(o.fb0())))
        for cmd, n in gets:
            check(f'random ioctl L{layer} F{fmt} end get {cmd:#x}', no_pad(cmd, v.ioctl(v.fb0(), cmd, bytes(n))),
                  no_pad(cmd, o.ioctl(o.fb0(), cmd, bytes(n))))
        vr, vd = v.proc_dump(); vd = decided_dump(v, vd); or_, od = o.proc_dump()
        check(f'random ioctl L{layer} F{fmt} dump', (vr, vd), (or_, od))

    # -- the cursor
    for cl, pl in [(0, 1), (1, 0), (2, 3), (3, 1)]:
        v, o = opened(ini_bytes=ini(layer=pl, fmt=6, w=1600, h=900, kib=8192, cursor=(cl, 6, rng.choice([0, 1]))))
        icon = bytes(rng.randrange(256) for _ in range(128 * 128 * 16))   # room for 128 lines of 512 pixels, 4 bytes each
        iv, io_ = v.m.alloc(icon), o.m.alloc(icon)
        cw, ca = CursorWindow(cl + 8), CursorAlpha()
        for n in range(150):
            w, h = rng.choice([1, 2, 7, 16, 32, 33, 64, 128, 129]), rng.choice([1, 16, 31, 64, 128, 130])
            hx, hy = rng.choice([0, 0, 1, 4, 15]), rng.choice([0, 0, 2, 4, 9])
            x, y = rng.choice([0, 1, 2, 3, 50, 100, 1000, 1900, 1915, 1919, 1920, 2000]), rng.choice([0, 1, 3, 500, 1070, 1079, 1080, 1200])
            alpha = bytes([rng.choice([0, 1]), rng.choice([0, 1]), rng.choice([0, 1]), rng.randrange(256), rng.randrange(256),
                           rng.randrange(256), 0])
            key = bytes([rng.choice([0, 1]), rng.randrange(256), rng.randrange(256), rng.randrange(256)])
            fmt = rng.choice([5, 6, 6, 6, 2, 1])
            mask = rng.choice([0, 1, 2, 3, 4, 8, 0x10, 0x20, 0x0b, 0x2f, 0x34, 0x3f, rng.randrange(64)])
            bad = rng.random() < 0.05

            def cur(data):
                return struct.pack('<IIII7s4sBIIIIIHH', x, y, hx, hy, alpha, key, rng.choice([0, 1]) if False else 1, w, h,
                                   w, fmt, 0xD0000000 if bad else data, mask, 0)
            v.clear_events(); o.clear_events()
            rv, ro = v.ioctl(v.fb0(), FBIOSET_CURSOR_ATTR, cur(iv))[0], o.ioctl(o.fb0(), FBIOSET_CURSOR_ATTR, cur(io_))[0]
            hot = cursor_hot(v)
            check(f'random cursor L{cl} {n} mask {mask:#x} {w}x{h}@{x},{y} hot {hx},{hy} fmt {fmt} alpha {alpha.hex()} key {key.hex()} [decided: a move keeps the clipped size, off the screen 0]',
                  (rv, cw.call(mask, rv, hot, v.events, o)), (ro, o.events))
            gv, go = v.ioctl(v.fb0(), FBIOGET_CURSOR_ATTR, bytes(52)), o.ioctl(o.fb0(), FBIOGET_CURSOR_ATTR, bytes(52))
            ca.call(mask, rv, alpha)
            check(f'random cursor L{cl} {n} get [decided: an alpha off is kept]', ca.get((gv[0], gv[1][:50])),
                  (go[0], go[1][:50]))
            if n % 5 == 4:
                for e in (v, o):
                    e.clear_events(); e.written_files.clear()
                # before any icon the vendor's command opens the file, writes nothing and returns a stray value
                rv, ro = v.proc_cmd('CURSOR_DUMP', ['/d']), o.proc_cmd('CURSOR_DUMP', ['/d'])
                check(f'random cursor L{cl} {n} dump file', (rv if rv <= 0 else 0, v.written_files), (ro, o.written_files))
                vr, vd = v.proc_dump(); vd = decided_dump(v, vd); or_, od = o.proc_dump()
                check(f'random cursor L{cl} {n} proc dump [decided: a move keeps the clipped size, off the screen 0]',
                      (vr, ca.dump(cw.dump(vd, hot))), (or_, od))

    # -- the debug commands
    v, o = opened(ini_bytes=ini(second=(3, 6, 1)))
    for n in range(80):
        name = rng.choice(['GUI_SHOW', 'CURSOR_SHOW', 'GUI_SET_CLRKEY', 'GUI_DISABLE_CLRKEY', 'GUI_SETALPHA_ARGB1555'])
        args = {'GUI_SHOW': lambda: [rng.choice(['0', '1', '2', 'x']), rng.choice(['on', 'off', 'x'])],
                'CURSOR_SHOW': lambda: [rng.choice(['on', 'off', 'x'])],
                'GUI_SET_CLRKEY': lambda: [rng.choice(['0', '1', '2']), rng.choice(['12', 'ff', '100', 'zz']), '34', '56'],
                'GUI_DISABLE_CLRKEY': lambda: [rng.choice(['0', '1', '2', 'x'])],
                'GUI_SETALPHA_ARGB1555': lambda: ['0', '1', '2']}[name]()
        v.clear_events(); o.clear_events()
        rv = v.proc_cmd(name, args)
        if name in ('GUI_SHOW', 'GUI_SET_CLRKEY', 'GUI_DISABLE_CLRKEY') and args[0] == str(len(v.registered_fbs)):
            rv = -22    # the number one past the last framebuffer, which the vendor's takes
        check(f'random command {n} {name} {args} [decided: no framebuffer past the last]', (rv, v.events, v.dbg_lines),
              (o.proc_cmd(name, args), o.events, o.dbg_lines))
        for k in range(2):
            check(f'random command {n} fb{k} key', v.ioctl(v.registered_fbs[k], FBIOGET_COLORKEY, bytes(4)),
                  o.ioctl(o.registered_fbs[k], FBIOGET_COLORKEY, bytes(4)))
            check(f'random command {n} fb{k} show', v.ioctl(v.registered_fbs[k], FBIOGET_SHOW, b'\xaa'),
                  o.ioctl(o.registered_fbs[k], FBIOGET_SHOW, b'\xaa'))

    # -- mmap
    for mm in ({}, {'E_MMAP_ID_FB': (1, 0x90000000, 0x800000)}):
        v, o = opened(mmap_table=mm)
        for n in range(20):
            kw = dict(start=0x10000000, size=rng.choice([0x1000, 0x100000, 0x900000]), prot=rng.choice([0, 0x1f, 0x7ff]),
                      pgoff=rng.choice([0, 1, 0x1234]))
            got = v.mmap_fb(v.fb0(), **kw)
            check(f'random mmap {mm and "mmap.ini"} {n} [decided: its own address, no longer than the plane]',
                  decided_mmap(v, v.fb0(), kw, got, v.events), (o.mmap_fb(o.fb0(), **kw), o.events))
            v.clear_events(); o.clear_events()


def run_suite(vendor_ko, ours_ko, verbose=False, seed=1):
    passed, failed = 0, 0

    def check(name, v_val, o_val):
        nonlocal passed, failed
        v_val, o_val = seen(v_val), seen(o_val)
        if v_val == o_val:
            passed += 1
            if verbose:
                print(f'PASS {name}')
        else:
            failed += 1
            print(f'FAIL {name}\n  vendor: {v_val!r}\n  ours:   {o_val!r}')

    def decided(name, why, stock, ours, want_stock, want_ours):
        """A case ours answers otherwise on purpose: the vendor's answer as it is,
        ours as decided; a want built from a vendor run holds ours to the vendor's wherever the decision is silent."""
        check(f'{name} [decided: {why}]', (stock, ours), (want_stock, want_ours))

    def outcome(act):
        """The call's result, or 'fault' where the driver reads or writes unmapped memory."""
        try:
            return act()
        except RuntimeError as exc:
            if '_UNMAPPED' not in str(exc):
                raise
            return 'fault'

    def pair(**kw):
        # the frame counters: the vendor's at +0x38 of its interrupt cookie (rgn-gop.md §5.5), ours first in struct vsync
        return FbEnv(vendor_ko, frames_at=0x38, **kw), FbEnv(ours_ko, frames_at=0, **kw)

    # ---- 1. Missing ini file ----
    v, o = pair()
    v.ini_bytes = o.ini_bytes = None
    check('init missing ini rc, framebuffers', (v.init(), len(v.registered_fbs)), (o.init(), len(o.registered_fbs)))

    # ---- 2. Init with mmap.ini entries present ----
    mm = {'E_MMAP_ID_FB': (0, 0x18000000, 0x800000), 'E_MMAP_ID_HW_CURSOR': (0, 0x18800000, 0x20000)}
    v, o = pair(mmap_table=mm, disp_active=False)
    check('init mmap rc', v.init(), o.init())
    check('init mmap events', v.events, o.events)
    check('init mmap fix', v.read_fix(v.fb0()), o.read_fix(o.fb0()))
    check('init mmap var', v.read_var(v.fb0()), o.read_var(o.fb0()))
    v.clear_events(); o.clear_events()
    v.cleanup(); o.cleanup()
    check('cleanup mmap events [decided: only its own freed, /proc gone]', decided_cleanup(v, v.events), o.events)

    # loaded and unloaded with no open: the media-heap layer has no memory yet
    v, o = pair(disp_active=False)
    check('init no open rc', v.init(), o.init())
    v.clear_events(); o.clear_events()
    v.cleanup(); o.cleanup()
    check('cleanup no open events', v.events, o.events)

    # ---- 3. Main session with real camera fbdev.ini (MMA fallback, disp_active=False so wait_vsync does not block) ----
    v, o = pair(disp_active=False)
    check('init real ini rc', v.init(), o.init())
    check('init real ini events', v.events, o.events)
    check('init real ini fix', v.read_fix(v.fb0()), o.read_fix(o.fb0()))
    check('init real ini var', v.read_var(v.fb0()), o.read_var(o.fb0()))

    # fbcon open/release (user=0)
    v.clear_events(); o.clear_events()
    check('open user=0 rc', v.open_fb(v.fb0(), 0), o.open_fb(o.fb0(), 0))
    check('open user=0 events', v.events, o.events)
    check('release user=0 rc', v.release_fb(v.fb0(), 0), o.release_fb(o.fb0(), 0))
    check('release ref=0 rc', v.release_fb(v.fb0(), 1), o.release_fb(o.fb0(), 1))

    # pan_display while ref_count=0 (no-op)
    v.clear_events(); o.clear_events()
    check('pan ref=0 rc', v.pan_display(v.fb0(), v.read_var(v.fb0())),
          o.pan_display(o.fb0(), o.read_var(o.fb0())))
    check('pan ref=0 events', v.events, o.events)

    # First real open (user=1)
    v.clear_events(); o.clear_events()
    check('open user=1 rc', v.open_fb(v.fb0(), 1), o.open_fb(o.fb0(), 1))
    check('open user=1 events', v.events, o.events)
    check('open user=1 var', v.read_var(v.fb0()), o.read_var(o.fb0()))
    check('open user=1 fix', v.read_fix(v.fb0()), o.read_fix(o.fb0()))
    # Verify framebuffer memory was zeroed
    v_sb = v.m.u32(v.fb0() + v.L.FB_SCREEN_BASE_OFF)
    o_sb = o.m.u32(o.fb0() + o.L.FB_SCREEN_BASE_OFF)
    check('open zeroed screen_base head', v.m.read(v_sb, 64), o.m.read(o_sb, 64))

    # Second open (ref_count 1->2, no hardware re-init)
    v.clear_events(); o.clear_events()
    check('open second rc', v.open_fb(v.fb0(), 1), o.open_fb(o.fb0(), 1))
    check('open second events', v.events, o.events)

    # ---- 4. check_var & set_par across formats and edge cases ----
    var_cases = [
        ('ARGB8888 1600x900', make_var(1600, 900, 1600, 900, 0, 0, 32)),
        ('RGB565 1280x720', make_var(1280, 720, 1280, 1440, 0, 0, 16, r=(11, 5), g=(5, 6), b=(0, 5), a=(0, 0))),
        ('ARGB4444 1280x720', make_var(1280, 720, 1280, 720, 0, 0, 16, r=(8, 4), g=(4, 4), b=(0, 4), a=(12, 4))),
        ('ARGB1555 800x600', make_var(800, 600, 800, 600, 0, 0, 16, r=(10, 5), g=(5, 5), b=(0, 5), a=(15, 1))),
        ('RGBA5551 800x600', make_var(800, 600, 800, 600, 0, 0, 16, r=(11, 5), g=(6, 5), b=(1, 5), a=(0, 1))),
        ('YUV422 800x600', make_var(800, 600, 800, 600, 0, 0, 16, r=(0, 16), g=(0, 16), b=(0, 16), a=(0, 0))),
        ('I8 3840x2160', make_var(3840, 2160, 3840, 2160, 0, 0, 8, r=(0, 8), g=(0, 8), b=(0, 8), a=(0, 0))),
        ('1bpp 640x480', make_var(640, 480, 640, 480, 0, 0, 1)),
        ('invalid bpp 24', make_var(640, 480, 640, 480, 0, 0, 24)),
        ('invalid bpp 48', make_var(640, 480, 640, 480, 0, 0, 48)),
        ('unaligned pitch xres=101 bpp=32', make_var(101, 100, 101, 100, 0, 0, 32)),
        ('unaligned pitch xres=102 bpp=16', make_var(102, 100, 102, 100, 0, 0, 16, r=(8, 4), g=(4, 4), b=(0, 4), a=(12, 4))),
        ('zero xres/yres', make_var(0, 0, 0, 0, 0, 0, 32)),
        ('CONUPDATE vmode', make_var(1600, 900, 1600, 900, 10, 20, 32, vmode=0x200)),
        ('ENOMEM huge xres_virtual', make_var(3840, 2160, 3840, 2160, 0, 0, 32)),
    ]
    for label, vb in var_cases:
        vr, vout = decided_check_var(v, v.fb0(), vb)
        or_, oout = o.check_var(o.fb0(), vb)
        check(f'check_var {label} rc [decided: the asked lines in bytes]', vr, or_)
        check(f'check_var {label} var [decided: the asked lines in bytes]', vout, oout)
    # the virtual height's two sides: a height of 0, a mode past the memory (rgn-gop.md §5.10), pages too few
    yres = [struct.unpack_from('<I', e.check_var(e.fb0(), make_var(800, 0, 0, 0, 0, 0, 32))[1], 4)[0] for e in (v, o)]
    decided('check_var height 0', 'the current height', yres[0], yres[1], 1600, 900)
    big = make_var(3840, 2160, 3840, 2160, 0, 0, 16, r=(8, 4), g=(4, 4), b=(0, 4), a=(12, 4))
    decided('check_var 3840x2160 ARGB4444', 'more than the memory is -ENOMEM', v.check_var(v.fb0(), big)[0],
            o.check_var(o.fb0(), big)[0], 0, -12)
    few = make_var(800, 600, 800, 300, 0, 0, 32)
    for e in (v, o):
        e.m.write(e.fb0() + e.L.FB_VAR_OFF, few)
        e.set_par(e.fb0())
    decided('set_par 800x600 with 300 lines', 'pages counted in bytes', struct.unpack_from('<I', v.read_var(v.fb0()), 12)[0],
            struct.unpack_from('<I', o.read_var(o.fb0()), 12)[0], 0, 1800)

    # set_par for 32bpp, 16bpp, 8bpp, 1bpp
    for label, vb in [
        ('set_par 16bpp', make_var(1280, 720, 1280, 1440, 0, 0, 16, r=(8, 4), g=(4, 4), b=(0, 4), a=(12, 4))),
        ('set_par 8bpp yv<y', make_var(640, 480, 640, 200, 0, 0, 8)),
        ('set_par 1bpp', make_var(640, 480, 640, 480, 0, 0, 1)),
        ('set_par 32bpp restore', make_var(1600, 900, 1600, 900, 0, 0, 32)),
    ]:
        v.m.write(v.fb0() + v.L.FB_VAR_OFF, vb)
        o.m.write(o.fb0() + o.L.FB_VAR_OFF, vb)
        check(f'{label} rc', v.set_par(v.fb0()), o.set_par(o.fb0()))
        check(f'{label} fix', v.read_fix(v.fb0()), o.read_fix(o.fb0()))
        check(f'{label} var', v.read_var(v.fb0()), o.read_var(o.fb0()))

    # ---- 5. setcolreg (TRUECOLOR, grayscale, regno 16, PSEUDOCOLOR) ----
    v.clear_events(); o.clear_events()
    check('setcolreg tc 0', v.setcolreg(v.fb0(), 0, 0x12, 0x34, 0x56, 0x78),
          o.setcolreg(o.fb0(), 0, 0x12, 0x34, 0x56, 0x78))
    check('setcolreg tc 16 EINVAL', v.setcolreg(v.fb0(), 16, 1, 2, 3, 4),
          o.setcolreg(o.fb0(), 16, 1, 2, 3, 4))
    check('setcolreg tc events [decided: no GOP palette in true colour]', decided_colreg(2, v.events), o.events)
    v_pal = v.m.u32(v.m.u32(v.fb0() + v.L.FB_PSEUDO_PAL_OFF))
    o_pal = o.m.u32(o.m.u32(o.fb0() + o.L.FB_PSEUDO_PAL_OFF))
    check('setcolreg pseudo_palette[0]', v_pal, o_pal)

    # PSEUDOCOLOR + grayscale
    v.m.write(v.fb0() + v.L.FB_VISUAL_OFF, struct.pack('<I', 3))
    o.m.write(o.fb0() + o.L.FB_VISUAL_OFF, struct.pack('<I', 3))
    v.clear_events(); o.clear_events()
    check('setcolreg pc 200', v.setcolreg(v.fb0(), 200, 0x11aa, 0x22bb, 0x33cc, 0x44dd),
          o.setcolreg(o.fb0(), 200, 0x11aa, 0x22bb, 0x33cc, 0x44dd))
    check('setcolreg pc events', v.events, o.events)
    v.m.write(v.fb0() + v.L.FB_VISUAL_OFF, struct.pack('<I', 2))
    o.m.write(o.fb0() + o.L.FB_VISUAL_OFF, struct.pack('<I', 2))

    # ---- 6. blank & pan_display (1st pan frees logo + ts, 2nd pan with yoffset) ----
    check('blank rc', v.blank(v.fb0(), 1), o.blank(o.fb0(), 1))
    v.clear_events(); o.clear_events()
    vvar = v.read_var(v.fb0())
    check('pan #1 rc', v.pan_display(v.fb0(), vvar), o.pan_display(o.fb0(), vvar))
    check('pan #1 events', v.events, o.events)
    v.clear_events(); o.clear_events()
    vvar2 = make_var(1600, 900, 1600, 1800, 16, 100, 32)
    check('pan #2 offset rc', v.pan_display(v.fb0(), vvar2), o.pan_display(o.fb0(), vvar2))
    check('pan #2 offset events', v.events, o.events)

    # ---- 7. mmap (success, remap_fail, smem_start=0) ----
    v.clear_events(); o.clear_events()
    for label in ('ok', 'EAGAIN'):
        v.remap_fail = o.remap_fail = label == 'EAGAIN'
        v.clear_events(); o.clear_events()
        got = v.mmap_fb(v.fb0())
        decided(f'mmap {label}, an mmap.ini plane', 'its own address', (got, v.events), (o.mmap_fb(o.fb0()), o.events),
                (got, v.events), decided_mmap(v, v.fb0(), {}, got, v.events))
    v.clear_events(); o.clear_events()
    kw = dict(size=0x801000)
    got = v.mmap_fb(v.fb0(), **kw)
    decided('mmap past the plane', '-EINVAL', (got, v.events), (o.mmap_fb(o.fb0(), **kw), o.events),
            (got, v.events), decided_mmap(v, v.fb0(), kw, got, v.events))
    v.remap_fail = o.remap_fail = False
    check('mmap NULL vma', s32(v.m.call(v.fbop(v.fb0(), v.L.FBOPS_MMAP), [v.fb0(), 0])),
          s32(o.m.call(o.fbop(o.fb0(), o.L.FBOPS_MMAP), [o.fb0(), 0])))

    # ---- 8. Custom 'F' ioctls ----
    # Invalid type / size / unknown / EFAULT
    check('ioctl bad type', v.ioctl(v.fb0(), 0x40044700, b'\0' * 4)[0],
          o.ioctl(o.fb0(), 0x40044700, b'\0' * 4)[0])
    check('ioctl size > 0x34', v.ioctl(v.fb0(), 0x40384660, b'\0' * 56)[0],
          o.ioctl(o.fb0(), 0x40384660, b'\0' * 56)[0])
    decided('ioctl unknown F cmd', '-ENOTTY', v.ioctl(v.fb0(), 0x8004467f, b'\0' * 4)[0],
            o.ioctl(o.fb0(), 0x8004467f, b'\0' * 4)[0], 0, -25)
    check('ioctl write EFAULT', v.ioctl(v.fb0(), FBIOSET_SHOW, arg_override=0)[0],
          o.ioctl(o.fb0(), FBIOSET_SHOW, arg_override=0)[0])
    # a read into a bad pointer: the vendor returns the bytes it could not copy, ours -EFAULT
    for cmd in (FBIOGET_SCREEN_LOCATION, FBIOGET_GLOBAL_ALPHA, FBIOGET_COLORKEY, FBIOGET_DISPLAYLAYER_ATTR):
        decided(f'ioctl read {cmd:#x} bad ptr', '-EFAULT', v.ioctl(v.fb0(), cmd, arg_override=0xD0000000)[0],
                o.ioctl(o.fb0(), cmd, arg_override=0xD0000000)[0], (cmd >> 16) & 0x3fff, -14)
    check('ioctl read SHOW bad ptr', v.ioctl(v.fb0(), FBIOGET_SHOW, arg_override=0xD0000000)[0],
          o.ioctl(o.fb0(), FBIOGET_SHOW, arg_override=0xD0000000)[0])

    # WAITFORVSYNC
    v.clear_events(); o.clear_events()
    check('WAITFORVSYNC rc', v.ioctl(v.fb0(), FBIO_WAITFORVSYNC, b'\0' * 4)[0],
          o.ioctl(o.fb0(), FBIO_WAITFORVSYNC, b'\0' * 4)[0])
    check('WAITFORVSYNC events', v.events, o.events)

    # SHOW get / set same / hide / show
    check('GET_SHOW initial', v.ioctl(v.fb0(), FBIOGET_SHOW, b'\xaa'),
          o.ioctl(o.fb0(), FBIOGET_SHOW, b'\xaa'))
    v.clear_events(); o.clear_events()
    check('SET_SHOW same=1', v.ioctl(v.fb0(), FBIOSET_SHOW, b'\x01')[0],
          o.ioctl(o.fb0(), FBIOSET_SHOW, b'\x01')[0])
    check('SET_SHOW same events', v.events, o.events)
    check('SET_SHOW off', v.ioctl(v.fb0(), FBIOSET_SHOW, b'\x00')[0],
          o.ioctl(o.fb0(), FBIOSET_SHOW, b'\x00')[0])
    check('SET_SHOW off events', v.events, o.events)
    check('GET_SHOW after off', v.ioctl(v.fb0(), FBIOGET_SHOW, b'\xaa'),
          o.ioctl(o.fb0(), FBIOGET_SHOW, b'\xaa'))
    v.clear_events(); o.clear_events()
    check('SET_SHOW on', v.ioctl(v.fb0(), FBIOSET_SHOW, b'\x01')[0],
          o.ioctl(o.fb0(), FBIOSET_SHOW, b'\x01')[0])
    check('SET_SHOW on events', v.events, o.events)

    # SCREEN_LOCATION
    check('GET_SCREEN_LOC', v.ioctl(v.fb0(), FBIOGET_SCREEN_LOCATION, bytes(8)),
          o.ioctl(o.fb0(), FBIOGET_SCREEN_LOCATION, bytes(8)))
    for label, rect in [
        ('same', struct.pack('<HHHH', 0, 0, 1920, 1080)),
        ('smaller than src EINVAL', struct.pack('<HHHH', 0, 0, 800, 600)),
        ('x+w > timing EINVAL', struct.pack('<HHHH', 400, 0, 1600, 900)),
        ('y+h > timing EINVAL', struct.pack('<HHHH', 0, 200, 1600, 900)),
        ('valid move/resize', struct.pack('<HHHH', 100, 50, 1700, 950)),
    ]:
        v.clear_events(); o.clear_events()
        check(f'SET_SCREEN_LOC {label} rc', v.ioctl(v.fb0(), FBIOSET_SCREEN_LOCATION, rect)[0],
              o.ioctl(o.fb0(), FBIOSET_SCREEN_LOCATION, rect)[0])
        check(f'SET_SCREEN_LOC {label} events', v.events, o.events)
    check('GET_SCREEN_LOC after set', v.ioctl(v.fb0(), FBIOGET_SCREEN_LOCATION, bytes(8)),
          o.ioctl(o.fb0(), FBIOGET_SCREEN_LOCATION, bytes(8)))

    # GLOBAL_ALPHA
    check('GET_ALPHA init', v.ioctl(v.fb0(), FBIOGET_GLOBAL_ALPHA, bytes(7)),
          o.ioctl(o.fb0(), FBIOGET_GLOBAL_ALPHA, bytes(7)))
    for label, a in [
        ('disable', struct.pack('<7B', 0, 0, 0, 0, 0, 0x80, 0)),
        ('const 0x60', struct.pack('<7B', 1, 0, 0, 0, 0, 0x60, 0)),
        ('pixel 0xc0', struct.pack('<7B', 1, 1, 0, 0x10, 0xf0, 0xc0, 0x55)),
        ('same noop', struct.pack('<7B', 1, 1, 0, 0x10, 0xf0, 0xc0, 0x55)),
    ]:
        v.clear_events(); o.clear_events()
        check(f'SET_ALPHA {label} rc', v.ioctl(v.fb0(), FBIOSET_GLOBAL_ALPHA, a)[0],
              o.ioctl(o.fb0(), FBIOSET_GLOBAL_ALPHA, a)[0])
        check(f'SET_ALPHA {label} events', v.events, o.events)
    check('GET_ALPHA after', v.ioctl(v.fb0(), FBIOGET_GLOBAL_ALPHA, bytes(7)),
          o.ioctl(o.fb0(), FBIOGET_GLOBAL_ALPHA, bytes(7)))

    # COLORKEY
    check('GET_COLORKEY init', v.ioctl(v.fb0(), FBIOGET_COLORKEY, bytes(4)),
          o.ioctl(o.fb0(), FBIOGET_COLORKEY, bytes(4)))
    for label, ck in [
        ('enable RGB', struct.pack('<4B', 1, 0x12, 0x34, 0x56)),
        ('same noop', struct.pack('<4B', 1, 0x12, 0x34, 0x56)),
        ('disable', struct.pack('<4B', 0, 0x12, 0x34, 0x56)),
    ]:
        v.clear_events(); o.clear_events()
        check(f'SET_COLORKEY {label} rc', v.ioctl(v.fb0(), FBIOSET_COLORKEY, ck)[0],
              o.ioctl(o.fb0(), FBIOSET_COLORKEY, ck)[0])
        check(f'SET_COLORKEY {label} events', v.events, o.events)

    # DISPLAYLAYER_ATTRIBUTES
    v_la_rc, v_la = v.ioctl(v.fb0(), FBIOGET_DISPLAYLAYER_ATTR, bytes(52))
    o_la_rc, o_la = o.ioctl(o.fb0(), FBIOGET_DISPLAYLAYER_ATTR, bytes(52))
    check('GET_LAYER_ATTR rc', v_la_rc, o_la_rc)
    # Mask out 3 pad bytes at +0x21..+0x23 (vendor leaves stack garbage there)
    def norm_la(b):
        return b[:0x21] + b'\0\0\0' + b[0x24:]
    check('GET_LAYER_ATTR body', norm_la(v_la), norm_la(o_la))

    def pack_la(x=0, y=0, dw=1920, dh=1080, bw=1600, bh=900, tw=1920, th=1080,
                premul=0, fmt=5, outc=0, dst=3, mask=0):
        return struct.pack('<IIIIIIIIB3xIIII', x, y, dw, dh, bw, bh, tw, th, premul, fmt, outc, dst, mask)

    for label, payload in [
        ('bad fmt 9', pack_la(fmt=9, mask=0x20)),
        ('dst_disp mask EINVAL', pack_la(dst=1, mask=0x80)),
        ('dst_disp 2 mask EINVAL', pack_la(dst=2, mask=0x80)),
        ('buf > timing EINVAL', pack_la(bw=2000, bh=900, mask=0x04)),
        ('disp < buf EINVAL', pack_la(x=0, y=0, dw=1000, dh=900, bw=1600, bh=900, mask=0x03)),
        ('buf+fmt ARGB1555 1280x720', pack_la(x=10, y=20, dw=1600, dh=900, bw=1280, bh=720, fmt=6, mask=0x27)),
        ('premul+out_color+screen', pack_la(premul=1, outc=1, mask=0x58)),
    ]:
        v.clear_events(); o.clear_events()
        check(f'SET_LAYER_ATTR {label} rc', v.ioctl(v.fb0(), FBIOSET_DISPLAYLAYER_ATTR, payload)[0],
              o.ioctl(o.fb0(), FBIOSET_DISPLAYLAYER_ATTR, payload)[0])
        check(f'SET_LAYER_ATTR {label} events', v.events, o.events)

    # Test GLOBAL_ALPHA on ARGB1555 layer 1 (no per-value 1555 alpha) with zero_opaque=1
    for label, a in [
        ('1555 pixel zero_opaque=0', struct.pack('<7B', 1, 1, 0, 0x20, 0xd0, 0x80, 0)),
        ('1555 pixel zero_opaque=1', struct.pack('<7B', 1, 1, 1, 0x20, 0xd0, 0x80, 0)),
    ]:
        v.clear_events(); o.clear_events()
        check(f'SET_ALPHA {label} rc', v.ioctl(v.fb0(), FBIOSET_GLOBAL_ALPHA, a)[0],
              o.ioctl(o.fb0(), FBIOSET_GLOBAL_ALPHA, a)[0])
        check(f'SET_ALPHA {label} events', v.events, o.events)
    check('GET_ALPHA 1555 after', v.ioctl(v.fb0(), FBIOGET_GLOBAL_ALPHA, bytes(7)),
          o.ioctl(o.fb0(), FBIOGET_GLOBAL_ALPHA, bytes(7)))

    # ---- 9. Proc dump BEFORE cursor init ----
    vr, vd = v.proc_dump(); vd = decided_dump(v, vd)
    or_, od = o.proc_dump()
    check('proc dump pre-cursor', (vr, vd), (or_, od))

    # ---- 10. Hardware cursor GET/SET ----
    check('GET_CURSOR before init EINVAL',
          v.ioctl(v.fb0(), FBIOGET_CURSOR_ATTR, bytes(52))[0],
          o.ioctl(o.fb0(), FBIOGET_CURSOR_ATTR, bytes(52))[0])

    def pack_cur(x=0, y=0, hx=0, hy=0, alpha=b'\x01\x00\x00\x00\x00\x00\x00',
                 ck=b'\x00\x00\x00\x00', shown=0, w=32, h=32, pitch=32, fmt=6, data=0, mask=0):
        return struct.pack('<IIII7s4sBIIIIIHH', x, y, hx, hy, alpha, ck, shown, w, h, pitch, fmt, data, mask, 0)

    check('SET_CURSOR mask=0 noop',
          v.ioctl(v.fb0(), FBIOSET_CURSOR_ATTR, pack_cur(mask=0))[0],
          o.ioctl(o.fb0(), FBIOSET_CURSOR_ATTR, pack_cur(mask=0))[0])
    check('SET_CURSOR 129x32 EINVAL',
          v.ioctl(v.fb0(), FBIOSET_CURSOR_ATTR, pack_cur(w=129, h=32, mask=1))[0],
          o.ioctl(o.fb0(), FBIOSET_CURSOR_ATTR, pack_cur(w=129, h=32, mask=1))[0])

    icon_bytes = bytes((i * 37 + 13) & 0xFF for i in range(16 * 16 * 2))  # 16x16 ARGB1555
    v_icon_p = v.m.alloc(icon_bytes)
    o_icon_p = o.m.alloc(icon_bytes)

    # First cursor SET: ICON + POS + SHOW + COLORKEY + ALPHA
    v.clear_events(); o.clear_events()
    v_ca = pack_cur(x=100, y=80, hx=4, hy=4,
                    alpha=struct.pack('<7B', 1, 1, 0, 0x10, 0xe0, 0x90, 0),
                    ck=struct.pack('<4B', 1, 0xaa, 0xbb, 0xcc),
                    w=16, h=16, pitch=16, fmt=6, data=v_icon_p, mask=0x2f)
    o_ca = pack_cur(x=100, y=80, hx=4, hy=4,
                    alpha=struct.pack('<7B', 1, 1, 0, 0x10, 0xe0, 0x90, 0),
                    ck=struct.pack('<4B', 1, 0xaa, 0xbb, 0xcc),
                    w=16, h=16, pitch=16, fmt=6, data=o_icon_p, mask=0x2f)
    check('SET_CURSOR init+icon+pos+show rc',
          v.ioctl(v.fb0(), FBIOSET_CURSOR_ATTR, v_ca)[0],
          o.ioctl(o.fb0(), FBIOSET_CURSOR_ATTR, o_ca)[0])
    cw, calpha = CursorWindow(8), CursorAlpha()
    hot = cursor_hot(v)
    icon = [struct.unpack_from('<II', e.ioctl(e.fb0(), FBIOGET_CURSOR_ATTR, bytes(52))[1], 28) for e in (v, o)]
    sizes = [[x[3:5] for x in e.events if x[0] == CursorWindow.WIN][-1] for e in (v, o)]
    decided('SET_CURSOR init+icon+pos+show window', 'a move keeps the clipped size', sizes[0], sizes[1],
            (icon[0][0] + hot[0], icon[0][1] + hot[1]), icon[0])
    check('SET_CURSOR init+icon+pos+show events [decided: a move keeps the clipped size]',
          cw.call(0x2f, 0, hot, v.events, o), o.events)

    # Verify GET_CURSOR_ATTR (mask out pad u16 at +0x32..0x33)
    v_gr, v_gb = v.ioctl(v.fb0(), FBIOGET_CURSOR_ATTR, bytes(52))
    o_gr, o_gb = o.ioctl(o.fb0(), FBIOGET_CURSOR_ATTR, bytes(52))
    check('GET_CURSOR after init rc', v_gr, o_gr)
    check('GET_CURSOR after init body', v_gb[:50], o_gb[:50])

    # Move cursor to all 4 clipped edges + HIDE + disable ckey + disable alpha
    for label, x, y, mask in [
        ('pos left edge', 2, 100, 0x02),
        ('pos top edge', 100, 1, 0x02),
        ('pos right edge', 1915, 100, 0x02),
        ('pos bottom edge', 100, 1075, 0x02),
        ('hide + ckey off + alpha off', 100, 100, 0x34),
    ]:
        v.clear_events(); o.clear_events()
        ca = pack_cur(x=x, y=y, alpha=bytes(7), ck=bytes(4), mask=mask)
        check(f'SET_CURSOR {label} rc',
              v.ioctl(v.fb0(), FBIOSET_CURSOR_ATTR, ca)[0],
              o.ioctl(o.fb0(), FBIOSET_CURSOR_ATTR, ca)[0])
        check(f'SET_CURSOR {label} events [decided: a move keeps the clipped size]', cw.call(mask, 0, hot, v.events, o),
              o.events)
        calpha.call(mask, 0, bytes(7))
    decided('GET_CURSOR after alpha off', 'an alpha off is kept',
            v.ioctl(v.fb0(), FBIOGET_CURSOR_ATTR, bytes(52))[1][16:23], o.ioctl(o.fb0(), FBIOGET_CURSOR_ATTR, bytes(52))[1][16:23],
            struct.pack('<7B', 1, 1, 0, 0x10, 0xe0, 0x90, 0), bytes(7))

    # ---- 11. Proc dump AFTER cursor init + all 6 debug commands ----
    vr, vd = v.proc_dump(); vd = decided_dump(v, vd)
    or_, od = o.proc_dump()
    check('proc dump post-cursor [decided: a move keeps the clipped size, an alpha off is kept]',
          (vr, calpha.dump(cw.dump(vd, hot))), (or_, od))
    for cmd, args in [
        ('GUI_SHOW', ['0', 'off']),
        ('GUI_SHOW', ['0', 'on']),
        ('GUI_SHOW', ['0', 'bogus']),
        ('GUI_SHOW', ['9', 'on']),
        ('CURSOR_SHOW', ['on']),
        ('CURSOR_SHOW', ['off']),
        ('CURSOR_SHOW', ['bogus']),
        ('GUI_SET_CLRKEY', ['0', '12', '34', '56']),
        ('GUI_SET_CLRKEY', ['9', '12', '34', '56']),
        ('GUI_DISABLE_CLRKEY', ['0']),
        ('GUI_SETALPHA_ARGB1555', ['0', '1', '2']),
        ('CURSOR_DUMP', ['/tmp/fbtest']),
    ]:
        v.clear_events(); o.clear_events()
        check(f'proc cmd {cmd} {args} rc', v.proc_cmd(cmd, args), o.proc_cmd(cmd, args))
        check(f'proc cmd {cmd} {args} events, text', (v.events, v.dbg_lines), (o.events, o.dbg_lines))
    check('CURSOR_DUMP file bytes',
          v.written_files.get('/tmp/fbtest/CursorData.raw'),
          o.written_files.get('/tmp/fbtest/CursorData.raw'))
    for fail in ('open', 'short'):      # as stock: 0x1f
        v.write_fail = o.write_fail = fail
        check(f'CURSOR_DUMP, the file {fail}', v.proc_cmd('CURSOR_DUMP', ['/tmp/fbtest']), o.proc_cmd('CURSOR_DUMP', ['/tmp/fbtest']))
    v.write_fail = o.write_fail = None

    # ---- 12. Vsync ISR + timing auto-sync workqueue (1920x1080 -> 3840x2160) ----
    # Re-open cleanly to re-arm auto-sync (SET_SCREEN_LOC/SET_LAYER_ATTR turned it off)
    v.release_fb(v.fb0(), 1); o.release_fb(o.fb0(), 1)
    v.release_fb(v.fb0(), 1); o.release_fb(o.fb0(), 1)
    v.open_fb(v.fb0(), 1); o.open_fb(o.fb0(), 1)
    v.disp_active = o.disp_active = True
    v.disp_timing = o.disp_timing = (3840, 2160)
    v.clear_events(); o.clear_events()
    v.fire_vsync(50); o.fire_vsync(50)
    check('vsync ISR events', v.events, o.events)
    v.clear_events(); o.clear_events()
    check('timing sync work ran', v.run_works(), o.run_works())
    check('timing sync work events', v.events, o.events)
    v.disp_active = o.disp_active = False

    # ---- 13. Suspend & Resume ----
    v.clear_events(); o.clear_events()
    check('suspend rc', v.suspend(), o.suspend())
    check('suspend events', v.events, o.events)
    v.clear_events(); o.clear_events()
    check('resume rc', v.resume(), o.resume())
    check('resume events', v.events, o.events)

    # ---- 14. Release, destroy, cleanup ----
    v.clear_events(); o.clear_events()
    check('release rc', v.release_fb(v.fb0(), 1), o.release_fb(o.fb0(), 1))
    check('release events', v.events, o.events)
    v.clear_events(); o.clear_events()
    v.destroy_fb(v.fb0()); o.destroy_fb(o.fb0())
    check('destroy events', v.events, o.events)
    v.clear_events(); o.clear_events()
    v.cleanup(); o.cleanup()
    check('cleanup events [decided: only its own freed, /proc gone]', decided_cleanup(v, v.events), o.events)

    # ---- 15. Extra edge cases: layer 0 (1555 alpha support), YUV422 ckey, grayscale, mmap miu!=0, cursor EFAULT ----
    ini_layer0 = (
        b'[FB_DEVICE]\nFB_HWLAYER_ID = 0\nFB_HWWIN_ID = 0\nFB_HWLAYER_DST = 3\n'
        b'FB_HWWIN_FORMAT = 6\nFB_HWLAYER_OUTPUTCOLOR = 0\nFB_WIDTH = 640\nFB_HEIGHT = 480\n'
        b'FB_TIMMING_WIDTH = 1920\nFB_TIMMING_HEIGHT = 1080\nFB_MMAP_NAME = E_MMAP_ID_FB\nFB_BUFFER_LEN = 2048\n'
        b'[FB_CURSOR]\nFB_HWLAYER_ID = 1\nFB_HWWIN_ID = 0\nFB_HWLAYER_DST = 3\n'
        b'FB_HWWIN_FORMAT = 6\nFB_HWLAYER_OUTPUTCOLOR = 1\nFB_MMAP_NAME = E_MMAP_ID_HW_CURSOR\n'
    )
    v2, o2 = pair(ini_bytes=ini_layer0, disp_active=False)
    check('layer0 init rc', v2.init(), o2.init())
    v2.clear_events(); o2.clear_events()
    check('layer0 open rc', v2.open_fb(v2.fb0(), 1), o2.open_fb(o2.fb0(), 1))
    check('layer0 open events [decided: ARGB1555 levels as given]', decided_open(v2, 0, v2.events)[0], o2.events)
    check('layer0 open var', v2.read_var(v2.fb0()), o2.read_var(o2.fb0()))
    check('layer0 open fix', v2.read_fix(v2.fb0()), o2.read_fix(o2.fb0()))
    v2.clear_events(); o2.clear_events()
    check('layer0 first pan rc', v2.pan_display(v2.fb0(), v2.read_var(v2.fb0())),
          o2.pan_display(o2.fb0(), o2.read_var(o2.fb0())))
    check('layer0 first pan events', v2.events, o2.events)
    # ARGB1555 on layer 0 supports per-value alpha0/alpha1
    v2.clear_events(); o2.clear_events()
    a1555 = struct.pack('<7B', 1, 1, 0, 0x11, 0xee, 0x80, 0)
    check('layer0 SET_ALPHA 1555 rc', v2.ioctl(v2.fb0(), FBIOSET_GLOBAL_ALPHA, a1555)[0],
          o2.ioctl(o2.fb0(), FBIOSET_GLOBAL_ALPHA, a1555)[0])
    check('layer0 SET_ALPHA 1555 events', v2.events, o2.events)
    # Grayscale setcolreg
    v2.m.write(v2.fb0() + v2.L.FB_VAR_OFF + 0x1c, struct.pack('<I', 1))
    o2.m.write(o2.fb0() + o2.L.FB_VAR_OFF + 0x1c, struct.pack('<I', 1))
    v2.clear_events(); o2.clear_events()
    check('layer0 setcolreg gray rc', v2.setcolreg(v2.fb0(), 1, 0x80, 0x40, 0x20, 0xff),
          o2.setcolreg(o2.fb0(), 1, 0x80, 0x40, 0x20, 0xff))
    check('layer0 setcolreg gray events [decided: no GOP palette in true colour]',
          decided_colreg(struct.unpack_from('<I', o2.read_fix(o2.fb0()), 32)[0], v2.events), o2.events)
    # Pan with resolution + format change (YUV422 -> then ckey rejected)
    v2.clear_events(); o2.clear_events()
    vyuv = make_var(800, 600, 800, 600, 0, 0, 16, r=(0, 16), g=(0, 16), b=(0, 16), a=(0, 0))
    check('layer0 pan YUV422 rc', v2.pan_display(v2.fb0(), vyuv), o2.pan_display(o2.fb0(), vyuv))
    check('layer0 pan YUV422 events', v2.events, o2.events)
    check('layer0 SET_COLORKEY YUV422 EINVAL',
          v2.ioctl(v2.fb0(), FBIOSET_COLORKEY, struct.pack('<4B', 1, 1, 2, 3))[0],
          o2.ioctl(o2.fb0(), FBIOSET_COLORKEY, struct.pack('<4B', 1, 1, 2, 3))[0])
    # Display layer attr errors: alignment, disp out of screen, ENOMEM
    check('layer0 SET_LAYER_ATTR align EINVAL',
          v2.ioctl(v2.fb0(), FBIOSET_DISPLAYLAYER_ATTR, pack_la(bw=101, bh=100, fmt=5, mask=0x24))[0],
          o2.ioctl(o2.fb0(), FBIOSET_DISPLAYLAYER_ATTR, pack_la(bw=101, bh=100, fmt=5, mask=0x24))[0])
    check('layer0 SET_LAYER_ATTR out-of-screen EINVAL',
          v2.ioctl(v2.fb0(), FBIOSET_DISPLAYLAYER_ATTR, pack_la(x=1000, y=0, dw=1000, dh=480, bw=640, bh=480, mask=0x03))[0],
          o2.ioctl(o2.fb0(), FBIOSET_DISPLAYLAYER_ATTR, pack_la(x=1000, y=0, dw=1000, dh=480, bw=640, bh=480, mask=0x03))[0])
    check('layer0 SET_LAYER_ATTR ENOMEM',
          v2.ioctl(v2.fb0(), FBIOSET_DISPLAYLAYER_ATTR, pack_la(x=0, y=0, dw=1920, dh=1080, bw=1600, bh=900, fmt=5, mask=0x27))[0],
          o2.ioctl(o2.fb0(), FBIOSET_DISPLAYLAYER_ATTR, pack_la(x=0, y=0, dw=1920, dh=1080, bw=1600, bh=900, fmt=5, mask=0x27))[0])
    # Cursor on scale-up layer 1 + EFAULT icon ptr
    v2.clear_events(); o2.clear_events()
    bad_cur = pack_cur(x=20, y=20, w=8, h=8, pitch=8, fmt=6, data=0xD0000000, mask=0x01)
    check('layer0 cursor scale-up EFAULT rc',
          v2.ioctl(v2.fb0(), FBIOSET_CURSOR_ATTR, bad_cur)[0],
          o2.ioctl(o2.fb0(), FBIOSET_CURSOR_ATTR, bad_cur)[0])
    check('layer0 cursor scale-up EFAULT events [decided: the window waits for the icon]',
          [e for e in v2.events if e[0] not in (CursorWindow.WIN, CursorWindow.BUF, CursorWindow.FMT)], o2.events)
    # Cursor alpha on non-1555-alpha layer 1
    v2.clear_events(); o2.clear_events()
    a_cur = pack_cur(alpha=struct.pack('<7B', 1, 1, 0, 0x20, 0xc0, 0x70, 0), mask=0x04)
    check('layer0 cursor alpha on layer1 rc',
          v2.ioctl(v2.fb0(), FBIOSET_CURSOR_ATTR, a_cur)[0],
          o2.ioctl(o2.fb0(), FBIOSET_CURSOR_ATTR, a_cur)[0])
    check('layer0 cursor alpha on layer1 events', v2.events, o2.events)
    v2.cleanup(); o2.cleanup()

    # mmap with miu_sel=1 (via mmap.ini)
    mm1 = {'E_MMAP_ID_FB': (1, 0x90000000, 0x800000)}
    v3, o3 = pair(mmap_table=mm1, disp_active=False)
    v3.init(); o3.init()
    v3.open_fb(v3.fb0(), 1); o3.open_fb(o3.fb0(), 1)
    v3.clear_events(); o3.clear_events()
    got = v3.mmap_fb(v3.fb0(), pgoff=0x1234)
    decided('mmap miu=1', 'its own address', (got, v3.events), (o3.mmap_fb(o3.fb0(), pgoff=0x1234), o3.events),
            (got, v3.events), decided_mmap(v3, v3.fb0(), dict(pgoff=0x1234), got, v3.events))
    v3.cleanup(); o3.cleanup()

    # ---- 16. A running display: the timing reads and the frame waits each call makes ----
    def pack_live_cur(**kw):
        return pack_cur(**kw)
    v, o = pair(disp_active=True, disp_timing=(1280, 720))
    v.init(); o.init()
    for label, act in [
        ('open', lambda e: e.open_fb(e.fb0(), 1)),
        ('pan', lambda e: e.pan_display(e.fb0(), make_var(1600, 900, 1600, 900, 0, 0, 32))),
        ('WAITFORVSYNC', lambda e: e.ioctl(e.fb0(), FBIO_WAITFORVSYNC, bytes(4))[0]),
        ('GET_SHOW', lambda e: e.ioctl(e.fb0(), FBIOGET_SHOW, b'\xaa')),
        ('SET_SHOW off', lambda e: e.ioctl(e.fb0(), FBIOSET_SHOW, b'\x00')[0]),
        ('SET_SHOW on', lambda e: e.ioctl(e.fb0(), FBIOSET_SHOW, b'\x01')[0]),
        ('SET_SCREEN_LOC', lambda e: e.ioctl(e.fb0(), FBIOSET_SCREEN_LOCATION, struct.pack('<HHHH', 10, 10, 1600, 900))[0]),
        ('SET_SCREEN_LOC too big', lambda e: e.ioctl(e.fb0(), FBIOSET_SCREEN_LOCATION, struct.pack('<HHHH', 0, 0, 1920, 1080))[0]),
        ('SET_ALPHA', lambda e: e.ioctl(e.fb0(), FBIOSET_GLOBAL_ALPHA, struct.pack('<7B', 1, 0, 0, 0, 0, 0x40, 0))[0]),
        ('SET_COLORKEY', lambda e: e.ioctl(e.fb0(), FBIOSET_COLORKEY, struct.pack('<4B', 1, 1, 2, 3))[0]),
        ('SET_LAYER_ATTR', lambda e: e.ioctl(e.fb0(), FBIOSET_DISPLAYLAYER_ATTR,
                                             pack_la(x=0, y=0, dw=1280, dh=720, bw=1024, bh=600, fmt=6, mask=0x27))[0]),
        ('GET_LAYER_ATTR', lambda e: e.ioctl(e.fb0(), FBIOGET_DISPLAYLAYER_ATTR, bytes(52))[0]),
        ('cursor show', lambda e: e.ioctl(e.fb0(), FBIOSET_CURSOR_ATTR, pack_cur(x=5, y=6, mask=0x08))[0]),
        ('cursor pos', lambda e: e.ioctl(e.fb0(), FBIOSET_CURSOR_ATTR, pack_cur(x=1270, y=700, mask=0x02))[0]),
        ('GUI_SHOW off', lambda e: e.proc_cmd('GUI_SHOW', ['0', 'off'])),
        ('CURSOR_SHOW on', lambda e: e.proc_cmd('CURSOR_SHOW', ['on'])),
        ('suspend', lambda e: e.suspend()),
        ('resume', lambda e: e.resume()),
        ('release', lambda e: e.release_fb(e.fb0(), 1)),
        ('open again', lambda e: e.open_fb(e.fb0(), 1)),
    ]:
        v.clear_events(); o.clear_events()
        check(f'live {label}', (act(v), v.events), (act(o), o.events))
    v.disp_timing = o.disp_timing = (3840, 2160)
    v.clear_events(); o.clear_events()
    v.fire_vsync(50); o.fire_vsync(50)
    check('live vsync at a new timing', v.events, o.events)
    v.clear_events(); o.clear_events()
    check('live refit', (v.run_works(), v.events), (o.run_works(), o.events))
    v.clear_events(); o.clear_events()
    v.fire_vsync(50); o.fire_vsync(50)
    check('live vsync at the same timing', (v.events, v.queued_works), (o.events, o.queued_works))
    # a pan of a hidden plane shows it
    v.ioctl(v.fb0(), FBIOSET_SHOW, b'\0'); o.ioctl(o.fb0(), FBIOSET_SHOW, b'\0')
    v.clear_events(); o.clear_events()
    # (the first pan since the resume above: time-stamped again, as the first after the load)
    rv, ro = v.pan_display(v.fb0(), v.read_var(v.fb0())), o.pan_display(o.fb0(), o.read_var(o.fb0()))
    check('live pan of a hidden plane', (rv, v.events), (ro, o.events))
    check('live pan of a hidden plane: shown', v.ioctl(v.fb0(), FBIOGET_SHOW, bytes(1)), o.ioctl(o.fb0(), FBIOGET_SHOW, bytes(1)))
    # a new timing an ioctl reads before the next frame: the frame still refits the plane (the ioctl keeps its read)
    v.disp_timing = o.disp_timing = (1280, 720)
    v.ioctl(v.fb0(), FBIOGET_SHOW, bytes(1)); o.ioctl(o.fb0(), FBIOGET_SHOW, bytes(1))
    v.clear_events(); o.clear_events()
    v.fire_vsync(50); o.fire_vsync(50)
    check('live vsync at a new timing an ioctl read', (v.events, len(v.queued_works)), (o.events, len(o.queued_works)))
    v.clear_events(); o.clear_events()
    check('live refit after an ioctl read the timing', (v.run_works(), v.events), (o.run_works(), o.events))
    # a plane closed by its last user no longer follows the timing
    v.release_fb(v.fb0(), 1); o.release_fb(o.fb0(), 1)
    v.disp_timing = o.disp_timing = (1920, 1080)
    v.clear_events(); o.clear_events()
    v.fire_vsync(50); o.fire_vsync(50)
    check('live vsync at a new timing, the plane closed', (v.events, len(v.queued_works)), (o.events, len(o.queued_works)))
    v.run_works(); o.run_works()
    v.clear_events(); o.clear_events()
    v.cleanup(); o.cleanup()
    check('live cleanup [decided: only its own freed, /proc gone]', decided_cleanup(v, v.events), o.events)

    # ---- 16b. FBIOPUT_VSCREENINFO as the kernel runs it (put_var: set_par, then a pan of info->var itself) and pans of
    # a foreign size, on a running display: the stretch window each step sets and the dump's after it ----
    def v16(w, h):
        return make_var(w, h, w, h, 0, 0, 16, r=(10, 5), g=(5, 5), b=(0, 5), a=(15, 1))

    def la_buf(e, w, h, fmt):
        rc, b = e.ioctl(e.fb0(), FBIOGET_DISPLAYLAYER_ATTR, bytes(52))
        b = bytearray(b)
        struct.pack_into('<II', b, 16, w, h)
        struct.pack_into('<I', b, 36, fmt)
        struct.pack_into('<I', b, 48, 0x24)
        return e.ioctl(e.fb0(), FBIOSET_DISPLAYLAYER_ATTR, bytes(b))[0]
    i8 = make_var(640, 480, 640, 480, 0, 0, 8, r=(0, 8), g=(0, 8), b=(0, 8), a=(0, 0))
    v24 = bytearray(v16(800, 600))
    struct.pack_into('<I', v24, 0x18, 24)
    loc = struct.pack('<4H', 10, 20, 1600, 900)
    put = {
        'camera tester': [('SET_LAYER_ATTR 1280x720 ARGB4444', lambda e: la_buf(e, 1280, 720, 2)),
                          ('PUT 800x600 ARGB1555', lambda e: e.put_var(e.fb0(), v16(800, 600))),
                          ('PUT bpp24', lambda e: e.put_var(e.fb0(), bytes(v24))),
                          ('PUT 640x480 I8', lambda e: e.put_var(e.fb0(), i8))],
        'PUT twice': [('PUT 800x600', lambda e: e.put_var(e.fb0(), v16(800, 600))),
                      ('PUT 1600x900', lambda e: e.put_var(e.fb0(), make_var(1600, 900, 1600, 900, 0, 0, 32)))],
        'PUT same size': [('PUT 1600x900 16 bpp', lambda e: e.put_var(e.fb0(), v16(1600, 900)))],
        'located': [('SET_SCREEN_LOCATION', lambda e: e.ioctl(e.fb0(), FBIOSET_SCREEN_LOCATION, loc)[0]),
                    ('pan 800x600', lambda e: e.pan_display(e.fb0(), make_var(800, 600, 800, 600, 0, 0, 32))),
                    ('PUT 800x600', lambda e: e.put_var(e.fb0(), v16(800, 600)))],
        'foreign pans': [('pan 800x600', lambda e: e.pan_display(e.fb0(), make_var(800, 600, 800, 600, 0, 0, 32))),
                         ('pan 800x600 again', lambda e: e.pan_display(e.fb0(), make_var(800, 600, 800, 600, 0, 0, 32))),
                         ('pan 1600x900', lambda e: e.pan_display(e.fb0(), make_var(1600, 900, 1600, 900, 0, 0, 32))),
                         ('PUT 800x600', lambda e: e.put_var(e.fb0(), make_var(800, 600, 800, 600, 0, 0, 32)))],
        'after a timing change': [('timing 1080p', lambda e: (setattr(e, 'disp_timing', (1920, 1080)), e.fire_vsync(50),
                                                              e.run_works())[2]),
                                  ('PUT 800x600', lambda e: e.put_var(e.fb0(), v16(800, 600)))],
        # at 16 bits the alpha field's length, then its offset, name the layout (as stock)
        'odd 16-bit fields': [(f'PUT 16 bpp r{r} a{al}', lambda e, r=r, al=al: e.put_var(
                                  e.fb0(), make_var(800, 600, 800, 600, 0, 0, 16, r=r, g=(5, 5), b=(0, 5), a=al)))
                              for r, al in (((8, 4), (12, 2)), ((0, 16), (15, 1)), ((11, 5), (0, 2)),
                                            ((10, 5), (15, 0)), ((0, 16), (0, 0)), ((10, 5), (14, 1)))],
    }
    for timing in ((3840, 2160), (1280, 720)):
        for name, steps in put.items():
            v, o = pair(disp_active=True, disp_timing=timing)
            v.init(); o.init()
            v.open_fb(v.fb0(), 1); o.open_fb(o.fb0(), 1)
            for label, act in steps:
                v.clear_events(); o.clear_events()
                tag = f'put_var {timing[0]}x{timing[1]} {name}: {label}'
                check(tag, (act(v), v.events, v.read_var(v.fb0()), v.read_fix(v.fb0())),
                      (act(o), o.events, o.read_var(o.fb0()), o.read_fix(o.fb0())))
                vr, vd = v.proc_dump(); vd = decided_dump(v, vd); or_, od = o.proc_dump()
                check(f'{tag} dump [decided: the GWIN address the open set]', (vr, vd), (or_, od))
            v.cleanup(); o.cleanup()

    # ---- 16c. Frame waits: a display that sends no frames, a signal, a second device's timing ----
    for what, sig, want in (('no frames', False, -110), ('no frames, a signal', True, -512)):
        v, o = pair(disp_active=True)
        v.init(); o.init()
        v.open_fb(v.fb0(), 1); o.open_fb(o.fb0(), 1)
        for e in (v, o):
            e.stalled, e.sig_pending = True, sig
        try:
            rv = v.ioctl(v.fb0(), FBIO_WAITFORVSYNC, bytes(4))[0]
        except RuntimeError as exc:
            rv = 'endless' if 'never ends' in str(exc) else exc
        decided(f'WAITFORVSYNC, {what}', 'ends', rv, o.ioctl(o.fb0(), FBIO_WAITFORVSYNC, bytes(4))[0], 'endless', want)
    two = open(DEF_INI, 'rb').read().replace(b'[FB_CURSOR]', b'[FB_DEVICE]\nFB_HWLAYER_ID = 3\nFB_HWWIN_ID = 0\n'
        b'FB_HWLAYER_DST = 3\nFB_HWWIN_FORMAT = 6\nFB_HWLAYER_OUTPUTCOLOR = 0\nFB_WIDTH = 800\nFB_HEIGHT = 600\n'
        b'FB_TIMMING_WIDTH = 1920\nFB_TIMMING_HEIGHT = 1080\nFB_MMAP_NAME = E_MMAP_ID_FB2\nFB_BUFFER_LEN = 2048\n[FB_CURSOR]')
    v, o = pair(disp_active=True, ini_bytes=two)
    v.init(); o.init()
    for e in (v, o):
        e.open_fb(e.registered_fbs[0], 1); e.open_fb(e.registered_fbs[1], 1)
    src = [x[2] for x in v.events if x[0] == 'MHAL_RGN_GopSetBaseWindow' and x[1] == 11][-1]
    v.disp_timing = o.disp_timing = (3840, 2160)
    got = []
    for e in (v, o):
        e.clear_events()
        e.fire_vsync(51)
        e.run_works()
        got.append(e.events)
    decided('vsync of device 1 at a new timing', 'its planes follow', got[0], got[1], v.events,
            [*v.events, ('queue_work',), ('MHAL_RGN_GopSetBaseWindow', 11, src, (0, 0, 3840, 2160))])

    # ---- 16e. A debug command's framebuffer number one past the last: -EINVAL ----
    v, o = pair(disp_active=False)
    v.init(); o.init()
    v.open_fb(v.fb0(), 1); o.open_fb(o.fb0(), 1)
    for name, args in (('GUI_SHOW', ['1', 'on']), ('GUI_SET_CLRKEY', ['1', '12', '34', '56']), ('GUI_DISABLE_CLRKEY', ['1'])):
        decided(f'{name} {args}, one framebuffer', '-EINVAL', outcome(lambda: v.proc_cmd(name, args)),
                o.proc_cmd(name, args), 0, -22)
    v.cleanup(); o.cleanup()

    # ---- 16d. No media-heap memory at the first open: -ENOMEM, the open not counted ----
    v, o = pair(disp_active=False, mma_fail=True)
    v.init(); o.init()
    decided('open without media-heap memory, then release', '-ENOMEM, not counted',
            (v.open_fb(v.fb0(), 1), v.release_fb(v.fb0(), 1)), (o.open_fb(o.fb0(), 1), o.release_fb(o.fb0(), 1)),
            (0, 0), (-12, -22))

    # ---- 17a. No [FB_CURSOR]: the vendor reads the cursor through a NULL pointer, ours refuses ----
    nc = open(DEF_INI, 'rb').read().split(b'[FB_CURSOR]')[0]
    v, o = pair(disp_active=False, ini_bytes=nc)
    v.init(); o.init()
    v.open_fb(v.fb0(), 1); o.open_fb(o.fb0(), 1)
    decided('GET_CURSOR without [FB_CURSOR]', '-EINVAL',
            outcome(lambda: v.ioctl(v.fb0(), FBIOGET_CURSOR_ATTR, bytes(52))[0]),
            o.ioctl(o.fb0(), FBIOGET_CURSOR_ATTR, bytes(52))[0], 'fault', -22)

    # ---- 17. The cursor's memory: no address or no mapping is -ENOMEM, nothing cleared ----
    for what, kw in (('address 0', dict(mma_fail=True)), ('no mapping', dict(vmap_fail_size=0x20000))):
        v, o = pair(disp_active=False, **kw)
        v.init(); o.init()
        v.open_fb(v.fb0(), 1); o.open_fb(o.fb0(), 1)
        v.clear_events(); o.clear_events()
        rv = outcome(lambda: v.ioctl(v.fb0(), FBIOSET_CURSOR_ATTR, pack_cur(x=10, y=10, mask=0x0a))[0])
        ro = o.ioctl(o.fb0(), FBIOSET_CURSOR_ATTR, pack_cur(x=10, y=10, mask=0x0a))[0]
        vmaps = [e[1:3] for e in v.events if e[0] == 'mi_sys_Vmap'], [e[1:3] for e in o.events if e[0] == 'mi_sys_Vmap']
        if what == 'address 0':     # the vendor maps and clears address 0; ours maps nothing
            decided(f'cursor up, {what}', '-ENOMEM, nothing mapped', (rv, vmaps[0]), (ro, vmaps[1]),
                    (rv, [(0, 0x20000)]), (-12, []))
        else:                       # the vendor clears through NULL; ours stops at the failed mapping
            decided(f'cursor up, {what}', '-ENOMEM', (rv, vmaps[0]), (ro, vmaps[1]), ('fault', vmaps[0]), (-12, vmaps[0]))
        v.cleanup() if rv != 'fault' else None
        o.cleanup()

    # ---- 17b. An icon line: w pixels of a user's line of pitch pixels, the vendor's copies the whole pitch ----
    w, h, pitch, line = 64, 16, 256, 0x200
    icon = bytes((i * 131 + (i >> 10)) & 0xff for i in range(pitch * 4 * h))
    v, o = pair(disp_active=False)
    v.init(); o.init()
    v.open_fb(v.fb0(), 1); o.open_fb(o.fb0(), 1)
    for e in (v, o):
        e.ioctl(e.fb0(), FBIOSET_CURSOR_ATTR, pack_cur(x=10, y=10, w=w, h=h, pitch=pitch, fmt=5, data=e.m.alloc(icon), mask=0x03))
        e.written_files.clear()
        e.proc_cmd('CURSOR_DUMP', ['/d'])
    vf, of = v.written_files.get('/d/CursorData.raw'), o.written_files.get('/d/CursorData.raw')
    want = bytearray(len(vf))       # the buffers are clear when the cursor is set up
    for y in range(h):
        want[y * line:y * line + w * 4] = vf[y * line:y * line + w * 4]
    decided('cursor icon of pitch 256, 64 wide: the dump', 'w pixels a line', vf, of, vf, bytes(want))
    check('cursor icon of pitch 256: the vendor\'s lines run on', vf[w * 4:line] == icon[w * 4:line], True)
    v.cleanup(); o.cleanup()

    # ---- 17d. A pointer past 16 bits: the vendor's takes its low 16 bits, ours refuses it ----
    v, o = pair(disp_active=False)
    v.init(); o.init()
    v.open_fb(v.fb0(), 1); o.open_fb(o.fb0(), 1)
    for e in (v, o):
        e.ioctl(e.fb0(), FBIOSET_CURSOR_ATTR, pack_cur(x=10, y=10, mask=0x02))
        e.clear_events()
    far = pack_cur(x=0x10000 + 20, y=10, mask=0x02)
    rv = v.ioctl(v.fb0(), FBIOSET_CURSOR_ATTR, far)[0]
    vx = struct.unpack_from('<I', v.ioctl(v.fb0(), FBIOGET_CURSOR_ATTR, bytes(52))[1])[0]
    ro = o.ioctl(o.fb0(), FBIOSET_CURSOR_ATTR, far)[0]
    ox = struct.unpack_from('<I', o.ioctl(o.fb0(), FBIOGET_CURSOR_ATTR, bytes(52))[1])[0]
    decided('SET_CURSOR at x 0x10014', '-EINVAL, the pointer kept', (rv, vx), (ro, ox, o.events), (0, 20), (-22, 10, []))
    v.cleanup(); o.cleanup()

    # ---- 17c. A format alone whose line the GOP's pitch step does not take: -EINVAL, nothing changed ----
    v, o = pair(disp_active=False)
    v.init(); o.init()
    v.open_fb(v.fb0(), 1); o.open_fb(o.fb0(), 1)
    for e in (v, o):
        e.ioctl(e.fb0(), FBIOSET_DISPLAYLAYER_ATTR, pack_la(bw=100, bh=100, fmt=5, mask=0x24))   # 400 bytes a line
        e.clear_events()
    before = v.read_var(v.fb0()), v.read_fix(v.fb0())
    rv = v.ioctl(v.fb0(), FBIOSET_DISPLAYLAYER_ATTR, pack_la(fmt=1, mask=0x20))[0]                 # RGB565: 200
    stock = rv, v.events, (v.read_var(v.fb0()), v.read_fix(v.fb0())) != before
    ro = o.ioctl(o.fb0(), FBIOSET_DISPLAYLAYER_ATTR, pack_la(fmt=1, mask=0x20))[0]
    decided('SET_LAYER_ATTR RGB565 alone on a 100-pixel line', '-EINVAL, nothing changed', stock,
            (ro, o.events, (o.read_var(o.fb0()), o.read_fix(o.fb0())) != before), (0, v.events, True), (-22, [], False))
    v.cleanup(); o.cleanup()

    # ---- 17e. Two planes as stock: one pair of rules around them in the dump; a failed registration
    # takes the load down (ours plane by plane: the same calls in its order). A plane never opened dumps its ini size
    # and an H start of 0; with the output stopped the timing shown is 1920x1080, not the ini's ----
    two = open(DEF_INI, 'rb').read().replace(b'[FB_CURSOR]', b'[FB_DEVICE]\nFB_HWLAYER_ID = 3\nFB_HWWIN_ID = 0\n'
        b'FB_HWLAYER_DST = 3\nFB_HWWIN_FORMAT = 6\nFB_HWLAYER_OUTPUTCOLOR = 1\nFB_WIDTH = 800\nFB_HEIGHT = 600\n'
        b'FB_TIMMING_WIDTH = 1280\nFB_TIMMING_HEIGHT = 720\nFB_MMAP_NAME = E_MMAP_ID_FB2\nFB_BUFFER_LEN = 2048\n[FB_CURSOR]')
    v, o = pair(disp_active=False, ini_bytes=two)
    v.init(); o.init()
    for e in (v, o):
        e.open_fb(e.fb0(), 1)
    vr, vd = v.proc_dump(); vd = decided_dump(v, vd)
    check('two planes: dump, the second never opened', (vr, vd), o.proc_dump())
    for e in (v, o):
        e.open_fb(e.registered_fbs[1], 1)
    vr, vd = v.proc_dump(); vd = decided_dump(v, vd)
    check('two planes: dump', (vr, vd), o.proc_dump())
    check('two planes: fb1 get layer attributes, the output stopped',
          no_pad(FBIOGET_DISPLAYLAYER_ATTR, v.ioctl(v.registered_fbs[1], FBIOGET_DISPLAYLAYER_ATTR, bytes(52))),
          no_pad(FBIOGET_DISPLAYLAYER_ATTR, o.ioctl(o.registered_fbs[1], FBIOGET_DISPLAYLAYER_ATTR, bytes(52))))
    # a resume sets each plane up again and shows the cursor after each
    for e in (v, o):
        e.ioctl(e.fb0(), FBIOSET_CURSOR_ATTR, pack_cur(fmt=6, data=e.m.alloc(bytes(32 * 32 * 2)), mask=0x09))
        e.suspend()
        e.clear_events()
    check('two planes: resume, the cursor shown', (v.resume(), v.events), (o.resume(), o.events))
    v.cleanup(); o.cleanup()
    v, o = pair(disp_active=False, ini_bytes=two)
    v.register_fail_at = o.register_fail_at = 1
    rv, ro = v.init(), o.init()
    want = v.events + [('device_destroy', True, 240 << 20), ('class_destroy', True), ('unregister_chrdev', 240, 0, 256, 'sstarfb')]
    check('two planes: the second not registered [decided: plane by plane, the node taken back]',
          (rv < 0, sorted(map(repr, want))), (ro < 0, sorted(map(repr, o.events))))

    # ---- 17d. The cursor as stock: each call fits its stretch window to the timing; an alpha record it
    # already has is not written again, also after a plane on its GOP changed the GOP's format ----
    shared = open(DEF_INI, 'rb').read().replace(b'[FB_CURSOR]\nFB_HWLAYER_ID = 0', b'[FB_CURSOR]\nFB_HWLAYER_ID = 1')
    v, o = pair(disp_active=True, disp_timing=(1920, 1080), ini_bytes=shared)
    v.init(); o.init()
    v.open_fb(v.fb0(), 1); o.open_fb(o.fb0(), 1)
    icon = bytes(32 * 32 * 2)
    a40 = b'\x01\x01\x00\x00\x00\x40\x00'
    for e in (v, o):
        e.ioctl(e.fb0(), FBIOSET_CURSOR_ATTR, pack_cur(alpha=a40, fmt=6, data=e.m.alloc(icon), mask=0x05))
        e.ioctl(e.fb0(), FBIOSET_DISPLAYLAYER_ATTR, pack_la(fmt=5, mask=0x20))
        e.clear_events()
    check('cursor alpha it has, after the plane changed the GOP format',
          (v.ioctl(v.fb0(), FBIOSET_CURSOR_ATTR, pack_cur(alpha=a40, mask=0x04))[0], v.events),
          (o.ioctl(o.fb0(), FBIOSET_CURSOR_ATTR, pack_cur(alpha=a40, mask=0x04))[0], o.events))
    v.disp_timing = o.disp_timing = (1280, 720)
    for e in (v, o):
        e.clear_events()
    check('cursor call at a new timing',
          (v.ioctl(v.fb0(), FBIOSET_CURSOR_ATTR, pack_cur(mask=0x08))[0], v.events),
          (o.ioctl(o.fb0(), FBIOSET_CURSOR_ATTR, pack_cur(mask=0x08))[0], o.events))
    v.cleanup(); o.cleanup()

    # ---- 17f. The layer SET as stock: a GWIN other than the one programmed (a pan elsewhere counts) shows
    # the buffer from its start on a cleared buffer, and only a new size or format resets the pan; the buffer is held to
    # the timing whatever the mask; a refusal of the window or the memory waits a frame. A pan first: until one the
    # vendor's keeps the GWIN at address 0 (decided_dump), so its first SET after an open always clears ----
    small = open(DEF_INI, 'rb').read().replace(b'FB_BUFFER_LEN = 8192', b'FB_BUFFER_LEN = 6000')
    def la_case(timing, yoff, la, ini=None):
        res = []
        for e in pair(disp_active=True, disp_timing=timing, **({'ini_bytes': ini} if ini else {})):
            e.init()
            e.open_fb(e.fb0(), 1)
            e.put_var(e.fb0(), make_var(1600, 900, 1600, 900, 0, 0, 32))
            e.pan_display(e.fb0(), make_var(1600, 900, 1600, 1800, 0, yoff, 32))
            va = next(iter(e.vmap_mem.values()))[0]
            e.m.write(va, b'\x55' * 4)
            e.clear_events()
            rc = e.ioctl(e.fb0(), FBIOSET_DISPLAYLAYER_ATTR, la)[0]
            res.append((rc, list(e.events), e.read_var(e.fb0()), e.m.read(va, 4)))
            e.cleanup()
        return res
    for name, timing, yoff, la, *more in (
        ('position, panned', (1920, 1080), 100, pack_la(x=8, y=8, dw=1600, dh=900, mask=0x03)),
        ('position, the GWIN it has', (1920, 1080), 0, pack_la(x=8, y=8, dw=1600, dh=900, mask=0x03)),
        ('buffer size, panned', (1920, 1080), 100, pack_la(bw=1280, bh=720, mask=0x04)),
        ('the buffer size it has', (1920, 1080), 0, pack_la(bw=1600, bh=900, mask=0x04)),
        ('format alone, the buffer wider than the timing', (1280, 720), 0, pack_la(fmt=6, mask=0x20)),
        ('premultiplied alpha alone, the buffer wider than the timing', (1280, 720), 0, pack_la(premul=1, mask=0x10)),
        ('a window smaller than the buffer', (1920, 1080), 0, pack_la(dw=1000, dh=900, mask=0x03)),
        ('a window off screen', (1920, 1080), 0, pack_la(x=400, y=0, dw=1600, dh=900, mask=0x03)),
        ('a buffer past the memory', (1920, 1080), 0, pack_la(dw=1920, dh=1080, bw=1920, bh=1080, mask=0x07), small),
    ):
        vr, orr = la_case(timing, yoff, la, *more)
        check(f'SET_LAYER_ATTR as stock: {name}', vr, orr)

    random_cases(vendor_ko, ours_ko, check, decided, seed)
    print(f'fbdevemucompare: {passed} passed, {failed} failed')
    return 0 if failed == 0 else 1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--vendor', default=DEF_VENDOR)
    ap.add_argument('--ours', default=DEF_OURS)
    ap.add_argument('-v', '--verbose', action='store_true')
    ap.add_argument('--seed', type=int, default=1, help='of the random cases (default 1)')
    args = ap.parse_args()
    sys.exit(run_suite(args.vendor, args.ours, args.verbose, args.seed))


if __name__ == '__main__':
    main()
