"""The world around mhal's SCL block under Unicorn: a CMDQ interface table that records every slot call, the scaler
clock with its parents, the files the debug surface reads and writes, mi_scl's five allocator callbacks, the chip
revision and a clock that only moves when the block waits.

Both modules (the vendor's mhal.ko and ours) get the same world, so a test compares what each does
in it: returns, output structures, RIU writes, CMDQ commands (with the address of the caller), clock and device calls.

usage (as a library, from mhal_scl_compare.py):
  w = World(ko_path, chip_rev=2)
  w.call('_DrvSclVpeModuleInit'); w.call('MHalVpeSclInit', [w.ops, 0])"""
import struct

from unicorn.arm_const import UC_ARM_REG_LR

from mhal_emu import MhalEmu, RIU_SIZE, RIU_VA

SCL_PARENT_RATES = (480000000, 432000000, 384000000, 320000000, 288000000, 240000000, 172800000, 123400000)  # fclk1's sources

# The CMDQ interface table's slots (mhal-scl-jpe-cmdq.md §2.3) and the arguments each takes after the table.
CMDQ_SLOTS = {
    0x0c: ('check_avail', 1), 0x10: ('write_dummy', 1), 0x14: ('read_dummy', 1), 0x18: ('write_mask', 3),
    0x1c: ('write_mask_multi', 2), 0x24: ('write', 2), 0x28: ('write_multi', 2), 0x2c: ('poll', 4),
    0x30: ('wait_event', 1), 0x34: ('abort', 0), 0x38: ('reset', 0), 0x3c: ('read_status', 1),
    0x40: ('kick', 0), 0x44: ('clear_trigger', 0), 0x48: ('is_empty_idle', 1), 0x50: ('kick_by_tag', 1),
    0x54: ('delay', 1), 0x58: ('get_number', 0), 0x5c: ('poll_by_time', 5), 0x60: ('app_event_addr', 0),
    0x64: ('set_weight', 1), 0x90: ('register_isr', 1), 0x94: ('delete_isr', 0),
}

PARAM_NAMES = ('drv_scl_module.m_s32PreSetClkIdx', 'drv_scl_module.m_u32PreSetClkRate',
               'drv_scl_module.m_u32IsODLevel', 'drv_scl_module.gbHistints', 'drv_scl_module.gbHvspLpfSetting')
PARAM_DEFAULTS = {'drv_scl_module.m_s32PreSetClkIdx': -1, 'drv_scl_module.m_u32PreSetClkRate': 0,
                  'drv_scl_module.m_u32IsODLevel': 0, 'drv_scl_module.gbHistints': 1,
                  'drv_scl_module.gbHvspLpfSetting': 0}


class World:
    def __init__(self, ko_path, *, params=None, chip_rev=2, dt=None, files=None,
                 cmdq_avail=None, poll_hook=None, parent_rates=SCL_PARENT_RATES, fail=()):
        self.ko_path = ko_path
        self.cmdq_ops = []          # [(slot name, args..., caller)]
        self.cmdq_lrs = []
        self.held = set()           # the mutexes and semaphores the module holds now
        self.cmdq_unlocked = []     # the CMDQ slots called with none of them held
        self.cmdq_avail = list(cmdq_avail or [])
        self.ops_calls = []         # mi_scl allocator callbacks: [(name, args)]
        self.files = dict(files or {})   # path -> bytes, for filp_open / vfs_read
        self.file_writes = {}       # path -> bytearray
        self.file_ops = []
        self.now_us = 0
        self.parent_rates = parent_rates
        self.fail = set(fail)
        self._open = {}             # fp -> [path, pos]
        self._hws = {}
        self._parents = {}
        self.dev_unregs = []
        params = dict(params or {})
        self.params = {k: params.get(k, PARAM_DEFAULTS[k]) for k in PARAM_NAMES}
        self.chip_rev = chip_rev
        self.poll_hook = poll_hook
        handlers = self._handlers()
        self.env = env = MhalEmu(ko_path, extra_handlers=handlers, dt=dt)
        self.ko = env.ko
        self.riu_log = []           # [(register offset, 16-bit value before, after, now_us)], every RIU write
        env.on_mmio_write_range(RIU_VA, RIU_VA + RIU_SIZE, self._riu_logged)
        self.param_locs = param_locs(ko_path)
        for k, v in self.params.items():
            sec, off, va = self.param_locs[k]
            size = 2 if k.endswith(('gbHistints', 'gbHvspLpfSetting')) else 4
            env.ko.write(va, (v & ((1 << (8 * size)) - 1)).to_bytes(size, 'little'))
        for take, give in (('mutex_lock', 'mutex_unlock'), ('CamOsMutexLock', 'CamOsMutexUnlock'),
                           ('CamOsTsemDown', 'CamOsTsemUp')):
            self._note_lock(take, self.held.add)
            self._note_lock(give, self.held.discard)
        self.cmdq = self._make_cmdq()
        self.ops = self._make_ops()

    # ---- plumbing ----
    def _riu_logged(self, m, va, size, val):
        """Called before the write lands: the register's value before and after it."""
        key = (va - RIU_VA) & ~1
        old = m.rd16(RIU_VA + key)
        if size == 1:
            new = (old & 0x00ff) | (val << 8) if va & 1 else (old & 0xff00) | val
        else:
            new = val & 0xffff
        self.riu_log.append((key, old, new, self.now_us))

    def call(self, fn, args=(), limit=4_000_000_000):
        return self.env.call(fn, args, limit=limit)

    def alloc(self, data):
        return self.ko.alloc(data)

    def _note_lock(self, name, note):
        inner = self.ko.h[name]

        def h(m, a):
            note(a[0])
            return inner(m, a)
        self.ko.h[name] = h

    def _lr(self, m):
        return m.u.reg_read(UC_ARM_REG_LR) & ~1

    def _make_cmdq(self):
        q = self.ko.alloc(bytes(0x98))
        for off, (name, nargs) in CMDQ_SLOTS.items():
            self.ko.h[f'__scl_cmdq_{name}'] = self._cmdq_slot(name, nargs)
            self.ko.write(q + off, struct.pack('<I', self.ko.add_stub(f'__scl_cmdq_{name}')))
        self.ko.write(q + 0x4c, struct.pack('<I', self.ko.alloc(bytes(0x200))))
        return q

    def _cmdq_slot(self, name, nargs):
        def h(m, a):
            lr = self._lr(m)
            self.cmdq_lrs.append(lr)
            if not self.held:
                self.cmdq_unlocked.append(name)
            args = list(a[1:1 + min(nargs, 3)])
            if nargs > 3:
                args += [m.stack_arg(i) for i in range(nargs - 3)]
            if name == 'write_mask_multi':
                buf, n = args
                ent = [struct.unpack('<IHH', m.read(buf + 8 * i, 8)) for i in range(n)]
                self.cmdq_ops.append((name, tuple(ent)))
                return n
            if name == 'write_multi':
                buf, n = args
                ent = [struct.unpack('<II', m.read(buf + 8 * i, 8)) for i in range(n)]
                self.cmdq_ops.append((name, tuple(ent)))
                return n
            self.cmdq_ops.append((name,) + tuple(args))
            if name == 'check_avail':
                return self.cmdq_avail.pop(0) if self.cmdq_avail else 0x1000
            if name == 'read_dummy' and args[0]:
                m.write(args[0], b'\0\0')
            return 0
        return h

    def _make_ops(self):
        names = ('alloc', 'free', 'map', 'unmap', 'flush')
        ptrs = []
        for n in names:
            self.ko.h[f'__scl_ops_{n}'] = self._op(n)
            ptrs.append(self.ko.add_stub(f'__scl_ops_{n}'))
        return self.ko.alloc(struct.pack('<5I', *ptrs) + bytes(12))

    def _op(self, name):
        # mi_scl's callbacks over mi_sys: alloc(name, size, u64 *phys, flags) -> 0, map(u64 phys, size, cached) -> va
        def h(m, a):
            if name == 'alloc':
                phys = m.alloc(bytes(max(a[1], 16)))
                self.ops_calls.append((name, (a[0], a[1], a[3])))
                if a[2]:
                    m.write(a[2], struct.pack('<Q', phys))
                return 0
            if name == 'map':
                self.ops_calls.append((name, (a[2], a[3])))
                return a[0]
            if name == 'unmap':
                self.ops_calls.append((name, (a[1],)))
                return 0
            if name == 'free':
                self.ops_calls.append((name, ()))
                return 0
            self.ops_calls.append((name, tuple(a[:4])))
            return 0
        return h

    # ---- kernel / CamOs imports the SCL block uses that mhal_emu.py does not give ----
    def _handlers(self):
        w = self

        def strsep(m, a):
            sp = m.u32(a[0])
            if not sp:
                return 0
            s, ct = m.cstr(sp), m.cstr(a[1])
            for i, ch in enumerate(s):
                if ch in ct:
                    m.write(sp + i, b'\0')
                    m.write(a[0], struct.pack('<I', sp + i + 1))
                    return sp
            m.write(a[0], struct.pack('<I', 0))
            return sp

        def clk_get_hw(m, a):
            if not a[0]:
                return 0
            if a[0] not in w._hws:
                w._hws[a[0]] = m.alloc(struct.pack('<IIII', 0, a[0], 0, 0))
            return w._hws[a[0]]

        def clk_parent(m, a):
            idx = a[1]
            if idx >= len(w.parent_rates):
                return 0
            if idx not in w._parents:
                rate = w.parent_rates[idx]
                clk = w.env._alloc_clk(f"{w.env._clks.get(m.u32(a[0] + 4), {}).get('name', 'fclk1')}#{idx}")
                w.env._clks[clk]['rate'] = rate
                w._parents[idx] = m.alloc(struct.pack('<IIII', 0, clk, 0, 0))
            return w._parents[idx]

        def parent_count(m, a):
            return len(w.parent_rates)

        def mono(m, a):
            if a[0]:
                m.write(a[0], struct.pack('<II', w.now_us // 1000000, (w.now_us % 1000000) * 1000))
            return 0

        def tod(m, a):
            if a[0]:
                m.write(a[0], struct.pack('<II', w.now_us // 1000000, w.now_us % 1000000))
            return 0

        def usdelay(m, a):
            w.now_us += a[0]
            w.env.sleeps.append(('us', a[0]))
            return 0

        def mssleep(m, a):
            w.now_us += a[0] * 1000
            w.env.sleeps.append(('ms', a[0]))
            return 0

        def filp_open(m, a):
            path = m.cstr(a[0]).decode('latin1')
            w.file_ops.append(('open', path, a[1], a[2]))
            if path not in w.files and not (a[1] & 0x40):
                return (-2) & 0xFFFFFFFF
            fp = m.alloc(bytes(64))
            w._open[fp] = [path, 0]
            if a[1] & 0x40:
                w.file_writes.setdefault(path, bytearray())
            return fp

        def filp_close(m, a):
            w.file_ops.append(('close', w._open.get(a[0], ['?'])[0]))
            return 0

        def vfs_read(m, a):
            fp, buf, n, pos_p = a[0], a[1], a[2], a[3]
            path = w._open[fp][0]
            data = w.files.get(path, b'')
            pos = struct.unpack('<q', m.read(pos_p, 8))[0] if pos_p else w._open[fp][1]
            chunk = data[pos:pos + n]
            m.write(buf, chunk)
            if pos_p:
                m.write(pos_p, struct.pack('<q', pos + len(chunk)))
            w._open[fp][1] = pos + len(chunk)
            w.file_ops.append(('read', path, n, len(chunk)))
            return len(chunk)

        def vfs_write(m, a):
            fp, buf, n, pos_p = a[0], a[1], a[2], a[3]
            path = w._open[fp][0]
            w.file_writes.setdefault(path, bytearray()).extend(m.read(buf, n))
            if pos_p:
                pos = struct.unpack('<q', m.read(pos_p, 8))[0]
                m.write(pos_p, struct.pack('<q', pos + n))
            w.file_ops.append(('write', path, n))
            return n

        def llseek(m, a):
            fp = a[0]
            off = a[2] | (a[3] << 32)
            if off >> 63:
                off -= 1 << 64
            whence = m.stack_arg(0)
            path = w._open[fp][0]
            end = len(w.files.get(path, b''))
            cur = w._open[fp][1]
            pos = off if whence == 0 else cur + off if whence == 1 else end + off
            w._open[fp][1] = pos
            w.file_ops.append(('llseek', path, off, whence))
            pos &= (1 << 64) - 1
            return (pos & 0xFFFFFFFF, pos >> 32)

        held = {}       # CamOs's list of DMEM buffers: va -> name

        def direct_release(m, a):
            # CamOs releases only a buffer it holds (ours: mhal's list, before msys)
            if held.pop(a[0], None) is not None:
                w.ops_calls.append(('CamOsDirectMemRelease', (a[0], a[1])))
            return 0

        def direct_alloc(m, a):
            # CamOsDirectMemAlloc(name, size, &va, &pa, &miu)
            name = m.cstr(a[0]).decode('latin1') if a[0] else ''
            size = a[1]
            if name[:14] in held.values():     # CamOs refuses a name it holds (ours, in mhal, before msys)
                return 1
            w.ops_calls.append(('CamOsDirectMemAlloc', (name, size)))
            va = m.alloc(bytes(max(size, 4)))
            held[va] = name[:14]
            if a[2]:
                m.write(a[2], struct.pack('<I', va))
            if a[3]:
                m.write(a[3], struct.pack('<Q', va))
            if m.stack_arg(0):
                m.write(m.stack_arg(0), struct.pack('<Q', va))
            return 0

        def divu64(m, a):
            # CamOsMathDivU64(u64 dividend, u64 divisor, u64 *remainder) -> u64 quotient
            n, d = a[0] | (a[1] << 32), a[2] | (a[3] << 32)
            q, r = (n // d, n % d) if d else (0, 0)
            if m.stack_arg(0):
                m.write(m.stack_arg(0), struct.pack('<Q', r))
            return (q & 0xFFFFFFFF, q >> 32)

        def fail_or(name, fn):
            def h(m, a):
                if name in w.fail:
                    return (-12) & 0xFFFFFFFF
                return fn(m, a)
            return h

        def ktime_ts64(m, a):
            m.write(a[0], struct.pack('<qi', w.now_us // 1000000, (w.now_us % 1000000) * 1000))
            return 0

        def camos_irq(m, a):
            name = m.cstr(a[2]).decode('latin1') if a[2] else ''
            w.env.irqs[a[0]] = {'handler': a[1], 'thread_fn': 0, 'flags': 0x2080, 'name': name, 'dev_id': a[3]}
            return 0

        def req_irq(m, a):
            name_p, dev_id = m.stack_arg(0), m.stack_arg(1)
            name = m.cstr(name_p).decode('latin1') if name_p else ''
            w.env.irqs[a[0]] = {'handler': a[1], 'thread_fn': a[2], 'flags': a[3], 'name': name, 'dev_id': dev_id}
            return 0

        env_dev_create = lambda m, a: w.env._device_create(m, a)
        return {
            'ktime_get_ts64': ktime_ts64,
            'CamOsIrqRequest': camos_irq,
            'request_threaded_irq': req_irq,
            'enable_irq': lambda m, a: w.env.clk_ops.append(('irq_enable', str(a[0]), 0)) or 0,
            'disable_irq': lambda m, a: w.env.clk_ops.append(('irq_disable', str(a[0]), 0)) or 0,
            '__clk_get_hw': clk_get_hw,
            'clk_hw_get_parent_by_index': clk_parent,
            'of_clk_get_parent_count': parent_count,
            'clk_hw_get_num_parents': parent_count,
            'device_create': fail_or('device', env_dev_create),
            'strsep': strsep,
            '__CamClkGetHw': clk_get_hw,
            'CamClkGetParentByIndex': clk_parent,
            'CamOfClkGetParentCount': parent_count,
            'CamOsChipRevision': lambda m, a: w.chip_rev,
            'CamOsGetMonotonicTime': mono,
            'CamOsGetTimeOfDay': tod,
            'CamOsUsDelay': usdelay,
            'CamOsMsSleep': mssleep,
            'CamOsIrqEnable': lambda m, a: w.env.clk_ops.append(('irq_enable', str(a[0]), 0)) or 0,
            'CamOsIrqDisable': lambda m, a: w.env.clk_ops.append(('irq_disable', str(a[0]), 0)) or 0,
            'CamOsDirectMemAlloc': direct_alloc,
            'CamOsDirectMemRelease': direct_release,
            'CamOsDirectMemPhysToMiu': lambda m, a: (a[0] - 0x20000000) & 0xFFFFFFFF,
            'CamOsDirectMemMiuToPhys': lambda m, a: (a[0] + 0x20000000) & 0xFFFFFFFF,
            'CamOsMemFlush': lambda m, a: 0,
            'CamOsMutexTryLock': lambda m, a: 0,
            'CamOsThreadSchedule': lambda m, a: 0,
            'CamOsCopyFromUpperLayer': lambda m, a: m.write(a[0], m.read(a[1], a[2])) or 0,
            'CamOsCopyToUpperLayer': lambda m, a: m.write(a[0], m.read(a[1], a[2])) or 0,
            'CamOsMathDivU64': divu64,
            'CamOsPanic': lambda m, a: 0,
            'CamDeviceUnregister': lambda m, a: w.dev_unregs.append(a[0]) or 0,
            'CamDeviceCreate': fail_or('device', env_dev_create),
            'alloc_chrdev_region': fail_or('chrdev', lambda m, a: w.env._alloc_chrdev_region(m, a)),
            'cdev_add': fail_or('cdev', lambda m, a: w.env._cdev_add(m, a)),
            'filp_open': filp_open,
            'filp_close': filp_close,
            'vfs_read': vfs_read,
            'vfs_write': vfs_write,
            'vfs_llseek': llseek,
            '__stack_chk_fail': lambda m, a: 0,
            '__init_waitqueue_head': lambda m, a: 0,
            '__wake_up': lambda m, a: 0,
            'of_clk_get': lambda m, a: w.env._of_clk_get(m, a),
            'clk_put': lambda m, a: 0,
        }

    def set_after_reads(self, bank, reg, bits, reads):
        """A status register whose bits come up after the given number of CPU reads (a done flag the code polls)."""
        va = RIU_VA + (bank << 9) + (reg << 2)
        n = [0]

        def rd(env, a, size):
            n[0] += 1
            if n[0] >= reads:
                env.wr16(va, env.rd16(va) | bits)
        self.env.on_mmio_read(va, rd)
        return n

    # ---- helpers for the tests ----
    def riu16(self, bank, reg):
        return self.env.riu_rd16(bank, reg)

    def writes(self):
        return [(a - RIU_VA, sz, v) for a, sz, v in self.env.mmio_writes]

    def clear(self):
        self.env.clear_trace()
        self.clock_at = self.env.clock_mark()
        self.riu_log.clear()
        self.cmdq_ops.clear()
        self.cmdq_lrs.clear()
        self.cmdq_unlocked.clear()
        self.ops_calls.clear()
        self.file_ops.clear()


def param_locs(ko_path):
    """{param name: (section, offset, runtime VA)} from __param and its relocations."""
    from elftools.elf.elffile import ELFFile
    from mhal_emu import elf_section_bounds
    bounds = elf_section_bounds(ko_path)
    out = {}
    with open(ko_path, 'rb') as fp:
        elf = ELFFile(fp)
        psec = elf.get_section_by_name('__param')
        prel = elf.get_section_by_name('.rel__param')
        syms = list(elf.get_section_by_name('.symtab').iter_symbols())
        by_off = {r['r_offset']: r for r in prel.iter_relocations()}
        pdata = psec.data()
        for off in range(0, len(pdata), 20):
            nadd, _, _, _, _, _, aadd = struct.unpack_from('<IIIHbBI', pdata, off)
            nsy = syms[by_off[off]['r_info_sym']]
            nsec = elf.get_section(nsy['st_shndx']).data()
            ns = nsy['st_value'] + nadd
            pname = nsec[ns:nsec.index(0, ns)].decode('latin1')
            asy = syms[by_off[off + 16]['r_info_sym']]
            asec = elf.get_section(asy['st_shndx']).name
            aoff = asy['st_value'] + aadd
            out[pname] = (asec, aoff, bounds[asec][0] + aoff)
    return out
