#!/usr/bin/env python3
"""The media heap's CPU side in microcam_sys (kmods/microcam-sys/sys_mem.c), its 4.9 build against its 7.3 build.
One allocation script runs on each build under unicorn: the heap taken by the MMU, allocations, kernel mappings cached
and uncached, mappings into the process (MI_SYS_Mmap), flushes, frees, the heap's chunk listing, and allocations at the
edge of the free slices. The kernel under it is played: the boot memory border (sys_boot.c, left out of the test
build) answers the camera's heap and Linux memory, the MIU MMU calls and the mapping calls are recorded (7.3's user
mapping through the module's own mmap of an anonymous file).
Compared: the MMU calls, the allocations' addresses and answers, what each mapping maps and how, the listing's text; and
every flush against the stock mi_sys.ko's MI_SYS_IMPL_FlushInvCache run on the same address, size and process: the same
answer, and where the stock one calls CamOsMemFlush (the cache op, then the MIU pipe), ours the cache op over the same
range, then the barrier; where it calls nothing, nothing.
Beside the heap, on each build: an output task the hardware has run goes on or back by the answer of the module's
check, and every check's answer, a running task's too, is counted, as the stock mi_sys does (mi_sys-1-engine.md §4.5: the
dequeue call's answer is dropped, the count is taken before the branches); and a
release and an mmap lookup with no name answer as the stock mi_sys.ko's run on the same call.

usage: mmacompare.py [-v]   (the stock mi_sys.ko from the dump, tools/hostconf.py MICROCAM_SYSROOT)
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools).
  Exit 0 when every case matches, 1 on any mismatch."""
import argparse
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
from koload import Ko  # noqa: E402
import klayout  # noqa: E402
from unicorn import UC_HOOK_CODE  # noqa: E402
from unicorn.arm_const import UC_ARM_REG_C13_C0_3, UC_ARM_REG_LR, UC_ARM_REG_PC  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

SYS = os.path.join(REPO, 'kmods/microcam-sys')
SYSROOT = hostconf.get('MICROCAM_SYSROOT')
STOCK = os.path.join(SYSROOT, 'miservice/modules/4.9.227/mi_sys.ko')
TI = 0x7f1fe000		# the thread_info under the emulator's stack (koload STACK + STACK_SZ - 0x2000)
STOCK_TI_TASK, STOCK_TASK_MM = 12, 0x230	# what the stock MI_SYS_IMPL_FlushInvCache reads
HEAP = ('mma_heap_name0', 0x24700000, 0xB000000)	# kernel/camera.dts, the installer's heap
LINUX = ((0x20000000, 0xffe0000),)			# the stock boot line's LX_MEM
E_PARAM = 0xA0092003

# test-only: one output task the hardware has run, on a pass whose module answers its check and its dequeue as set
PROBE = r'''
#include "sys.h"
static int check_says, dequeue_says;
static int probe_check(void *q, u32 *out, u32 ms, void *usr) { return check_says; }
static int probe_dequeue(void *q, u32 *out, void *usr) { return dequeue_says; }
static struct {
	struct sys_dev d;
	struct sys_pass dp;
	struct sys_cpass cp;
	struct sys_otask o;
	struct sys_task t;
	struct direct_task dt;
} P;
void *probe_task(int check, int deq)
{
	memset(&P, 0, sizeof(P));
	check_says = check;
	dequeue_says = deq;
	P.dp.dev = &P.d;
	P.dp.ops.out_check = probe_check;
	P.dp.ops.out_dequeue = probe_dequeue;
	mutex_init(&P.dp.task_lock);
	mutex_init(&P.dp.done_lock);
	INIT_LIST_HEAD(&P.dp.in_tasks);
	INIT_LIST_HEAD(&P.dp.async_tasks);
	P.o.dp = &P.dp;
	P.o.cp = &P.cp;
	P.o.direct = &P.dt;
	P.o.enq_jiffies = jiffies;
	list_add_tail(&P.o.node, &P.dp.async_tasks);
	return &P.dp;
}
void *probe_rt(void) { return &P.dp.rt; }
int probe_direct_res(void) { return P.dt.out_res; }
u32 probe_counted(int r) { return P.cp.out_res[r]; }
/* an input task still running: its check answers 0 */
void *probe_in_task(void)
{
	probe_task(0, 0);
	P.dp.ops.in_check = probe_check;
	list_del_init(&P.o.node);
	P.t.cp = &P.cp;
	P.t.enq_jiffies = jiffies;
	list_add_tail(&P.t.node, &P.dp.in_tasks);
	return &P.dp;
}
u32 probe_in_counted(int r) { return P.cp.in_res[r]; }
'''


def sys_ko(rel):
    """microcam_sys built for `rel` without its boot memory border, which the test answers, and with the task probe."""
    files = {f: open(os.path.join(SYS, f), 'rb').read() for f in os.listdir(SYS)
             if f.endswith(('.c', '.h')) and f != 'sys_boot.c' and not f.endswith('.mod.c')}
    files['zz_probe.c'] = PROBE.encode()
    objs = ' '.join(f[:-2] + '.o' for f in sorted(files) if f.endswith('.c'))
    out = klayout.build(rel, 'mmasys', files, f'obj-m := mmasys.o\nmmasys-y := {objs}\n'
                        f'ccflags-y := -march=armv7-a -I{REPO}/kmods/include\n')
    return os.path.join(out, 'mmasys.ko')


class Kernel:
    """One build of sys over the played kernel: what it asked of it."""

    def __init__(self, rel):
        self.rel = rel
        self.L = klayout.load(rel, 'mma')
        self.log = []		# MMU calls, mappings, cache ops and barriers, in order
        self.maps = {}		# va -> (cpu address, size, cached)
        self.next_va = 0xE0100000	# above the played high_memory, below VMALLOC_END
        self.next_uva = 0x10000000	# the process's mappings
        self.lines = []		# the listing's text
        self.page_base = 0x5f000000	# the played mem_map
        h = {n: (lambda m, a: 0) for n in (
            'mutex_lock', 'mutex_unlock', '_raw_spin_lock', '_raw_spin_unlock', '_raw_spin_lock_irqsave',
            '_raw_spin_unlock_irqrestore', 'printk', '_printk', '__mutex_init', 'mutex_init_generic', 'proc_create_data', 'kfree',
            '__init_waitqueue_head', '__wake_up', 'down', 'up', 'down_write', 'up_write', 'down_read', 'up_read',
            'CamOsPrintf', 'dump_stack', 'vprintk', 'vprintk_emit', '__rcu_read_lock', '__rcu_read_unlock',
            '__wake_up_sync_key', 'complete')}
        h.update({
            'boot_heap': self.boot_heap, 'boot_linux': self.boot_linux,
            'mutex_trylock': lambda m, a: 1, 'jiffies_to_msecs': lambda m, a: a[0] * 10, 'div_s64_rem': div_s64_rem,
            '__aeabi_idivmod': idivmod,
            'ktime_get': lambda m, a: (0, 0), 'ktime_get_mono_fast_ns': lambda m, a: (0, 0),
            '__kmalloc': self.kmalloc, 'kmem_cache_alloc': lambda m, a: self.kmalloc(m, [4096]), 'kmem_cache_free': lambda m, a: 0,
            '__kmalloc_noprof': self.kmalloc, '__kmalloc_cache_noprof': lambda m, a: self.kmalloc(m, [a[2]]),
            'kmalloc_caches': None, 'vzalloc': self.kmalloc, 'vmalloc': self.kmalloc, 'vfree': lambda m, a: 0,
            '__kvmalloc_node_noprof': self.kmalloc, 'kvfree': lambda m, a: 0,
            'strcmp': lambda m, a: (m.cstr(a[0]) > m.cstr(a[1])) - (m.cstr(a[0]) < m.cstr(a[1])),
            'strncmp': lambda m, a: (m.cstr(a[0])[:a[2]] > m.cstr(a[1])[:a[2]]) -
            (m.cstr(a[0])[:a[2]] < m.cstr(a[1])[:a[2]]),
            'strscpy': self.strscpy, 'sized_strscpy': self.strscpy, 'kmem_cache_alloc_noprof': lambda m, a: self.kmalloc(m, [4096]), 'strlcpy': self.strscpy, 'strncpy': self.strscpy,
            'strlen': lambda m, a: len(m.cstr(a[0])),
            'strchr': lambda m, a: (a[0] + m.cstr(a[0]).index(bytes([a[1] & 0xFF]))) if bytes([a[1] & 0xFF]) in
            m.cstr(a[0]) else 0,
            'memset': lambda m, a: m.write(a[0], bytes([a[1] & 0xFF]) * a[2]) or a[0],
            'memcpy': lambda m, a: m.write(a[0], m.read(a[1], a[2])) or a[0],
            'snprintf': self.snprintf, 'scnprintf': self.snprintf,
            '__aeabi_uidiv': lambda m, a: a[0] // a[1] if a[1] else 0,
            '__aeabi_idiv': lambda m, a: (int(a[0] - (1 << 32) if a[0] >> 31 else a[0]) //
                                          int(a[1] - (1 << 32) if a[1] >> 31 else a[1])) & 0xFFFFFFFF,
            # the MIU MMU (ifaces §7.3)
            'MDrv_MMU_Reset': self.rec('Reset'), 'MDrv_MMU_SetPageSize': self.rec('SetPageSize', 1),
            'MDrv_MMU_SetRegion': self.rec('SetRegion', 2), 'MDrv_MMU_Map': self.rec('Map', 2),
            'MDrv_MMU_UnMap': self.rec('UnMap', 1), 'MDrv_MMU_Enable': self.rec('Enable', 1),
            'MDrv_MMU_CallbackFunc': lambda m, a: 0,
            # mapping: 4.9 the vendor's CamOs, 7.3 the kernel's
            'CamOsMemMap': lambda m, a: self.map(a[0] | a[1] << 32, a[2], a[3] & 0xFF),
            'CamOsMemUnmap': lambda m, a: self.unmap(a[0]),
            'memremap': lambda m, a: self.map(a[0] | a[1] << 32, a[2], int(a[3] == 1)),
            'vunmap': lambda m, a: self.unmap(a[0]),
            'pfn_valid': lambda m, a: int(0x20000 <= a[0] < 0x20000 + LINUX[0][1] // 4096 and
                                          not HEAP[1] // 4096 <= a[0] < (HEAP[1] + HEAP[2]) // 4096),
            # the cache op and the MIU-pipe barrier
            'v7_flush_kern_dcache_area': lambda m, a: self.log.append(('cache', a[0], a[1])) or 0,
            'Chip_Flush_MIU_Pipe': lambda m, a: self.log.append(('barrier',)) or 0,
            'arm_heavy_mb': lambda m, a: self.log.append(('barrier',)) or 0,
            # into the process: 4.9 the vendor's CamOs, 7.3 an anonymous file mapped by the module's own mmap
            'CamOsMemFromUserModeMap': lambda m, a: self.umap(a[0] | a[1] << 32, a[2], a[3] & 0xFF),
            'CamOsMemFromUserModeUnmap': lambda m, a: self.uunmap(a[0], a[1]),
            'anon_inode_getfile': self.anon_file, 'vm_mmap': self.vm_mmap, 'fput': lambda m, a: 0,
            'remap_pfn_range': self.remap, 'vm_munmap': lambda m, a: self.uunmap(a[0], a[1]),
            # the listing
            'seq_puts': lambda m, a: self.lines.append(m.cstr(a[1]).decode()) or 0,
            'seq_write': lambda m, a: self.lines.append(m.read(a[1], a[2]).decode()) or 0,
            'seq_putc': lambda m, a: self.lines.append(chr(a[1] & 0xFF)) or 0,
            'seq_printf': lambda m, a: self.lines.append(printf(m, m.cstr(a[1]).decode(), 2)) or 0,
        })
        self.h = {k: v for k, v in h.items() if v is not None}
        pv = struct.pack('<I', 0x20000)
        self.m = Ko(sys_ko(rel), self.h, data={'mem_map': struct.pack('<I', self.page_base),
                                              '__pv_phys_pfn_offset': pv, 'high_memory': struct.pack('<I', 0xD0000000),
                                              'kmalloc_caches': 4096, 'max_mapnr': 4, 'jiffies': 4})
        m = self.m
        # the running task: a kernel thread (no mm) until the user steps give it one
        self.task = m.alloc(bytes(8192))
        if 'TI_TASK' in self.L:
            m.write(TI + self.L['TI_TASK'], struct.pack('<I', self.task))
        else:
            m.u.reg_write(UC_ARM_REG_C13_C0_3, self.task)
        self.stock = Stock()

    def process(self, on):
        """The running task with a process (its mm) or a kernel thread."""
        self.m.write(self.task + self.L['TASK_MM'], struct.pack('<I', 0x5e000000 if on else 0))
        self.stock.process(on)

    # ---- the played kernel ----
    def boot_heap(self, m, a):
        return self._area(m, a[1], [HEAP][a[0]] if a[0] < 1 else None)

    def boot_linux(self, m, a):
        return self._area(m, a[1], (None,) + LINUX[a[0]] if a[0] < len(LINUX) else None)

    def _area(self, m, at, area):
        if not area:
            return 0
        name, start, size = area
        m.write(at + self.L['AREA_NAME'], struct.pack('<I', m.alloc(name.encode() + b'\0') if name else 0))
        m.write(at + self.L['AREA_START'], struct.pack('<Q', start))
        m.write(at + self.L['AREA_SIZE'], struct.pack('<Q', size))
        return 1

    def kmalloc(self, m, a):
        return m.alloc(bytes(max(a[0], 4)))

    def strscpy(self, m, a):
        s = m.cstr(a[1])[:a[2] - 1]
        m.write(a[0], s + b'\0')
        return len(s)

    def snprintf(self, m, a):
        t = printf(m, m.cstr(a[2]).decode(), 3).encode()[:max(a[1], 1) - 1]
        m.write(a[0], t + b'\0')
        return len(t)

    def rec(self, name, n=0):
        return lambda m, a: self.log.append(('mmu', name) + tuple(a[:n])) or 0

    def map(self, cpu, size, cached):
        va = self.next_va + (cpu & 0xFFF)
        self.next_va += (size + (cpu & 0xFFF) + 0x1FFF) & ~0xFFF
        self.maps[va & ~0xFFF] = (cpu & ~0xFFF, (size + (cpu & 0xFFF) + 0xFFF) & ~0xFFF, cached)
        self.log.append(('map', cpu, size, cached))
        return va

    def unmap(self, va):
        self.maps.pop(va & ~0xFFF, None)
        self.log.append(('unmap',))
        return 0

    def umap(self, cpu, size, cached):
        va = self.next_uva + (cpu & 0xFFF)
        self.next_uva += (size + (cpu & 0xFFF) + 0x1FFF) & ~0xFFF
        self.log.append(('umap', cpu, size, cached))
        return va

    def uunmap(self, va, size):
        self.log.append(('uunmap', va, size))
        return 0

    def anon_file(self, m, a):
        f = m.alloc(bytes(512))
        m.write(f + self.L['FILE_PRIV'], struct.pack('<I', a[2]))
        self.fops = a[1]
        return f

    def vm_mmap(self, m, a):
        """The kernel's mmap of the file: a new area, then the file's own mmap fills it."""
        size = a[2]
        va = self.next_uva
        self.next_uva += size + 0x1000
        vma = m.alloc(bytes(256))
        m.write(vma + self.L['VMA_START'], struct.pack('<II', va, va + size))
        m.write(vma + self.L['VMA_PROT'], struct.pack('<I', 0x1C))	# L_PTE_MT_WRITEALLOC, as a shared mapping's
        r = m.call(m.u32(self.fops + self.L['FOPS_MMAP']), [a[0], vma])
        return r if r else va

    def remap(self, m, a):
        # remap_pfn_range(vma, addr, pfn, size, prot): cached while the prot keeps write-allocate
        self.log.append(('umap', a[2] << 12, a[3], int(m.stack_arg(0) & 0x3C == 0x1C)))
        return 0

    # ---- the script's steps ----
    def call(self, fn, *args):
        r = self.m.call(fn, list(args))
        return r

    def heap(self):
        name, cpu, size = HEAP
        return self.call('heap_create', self.m.alloc(name.encode() + b'\0'), 0, cpu & 0xFFFFFFFF, cpu >> 32, size)

    def alloc(self, size):
        pa = self.m.alloc(bytes(8))
        r = self.call('mma_alloc', self.m.alloc(HEAP[0].encode() + b'\0'), self.m.alloc(b'test\0'), size, pa, 0, 0)
        return r, struct.unpack('<Q', self.m.read(pa, 8))[0]

    def free(self, pa):
        return self.call('mma_free', pa & 0xFFFFFFFF, pa >> 32)

    def vmap(self, pa, size, cached):
        return self.call('mem_vmap', pa & 0xFFFFFFFF, pa >> 32, size, int(cached))

    def flush(self, va, size):
        """Ours and the stock one on the same flush: the answer of each, and what each did in its kernel."""
        n = len(self.log)
        r = self.call('mem_flush', va, size)
        did = self.log[n:]
        del self.log[n:]
        self.log.append(('flush', va, size, r, did) + self.stock.flush(va, size))
        return r

    def map_user(self, pa, size, cached):
        va = self.m.alloc(bytes(8))
        r = self.call('mem_map_user', pa & 0xFFFFFFFF, pa >> 32, size, int(cached), va)
        return r, self.m.u32(va)

    def listing(self, heap):
        s = self.m.alloc(bytes(256))
        self.m.write(s + self.L['SEQ_PRIVATE'], struct.pack('<I', heap))
        self.lines = []
        self.call('heap_proc_show', s, 0)
        return ''.join(self.lines)


def div_s64_rem(m, a):
    """A step's time in µs; the steps' times are not compared."""
    if a[3]:
        m.write(a[3], bytes(4))
    return (0, 0)


def idivmod(m, a):
    n, d = (x - (1 << 32) if x >> 31 else x for x in a[:2])
    q = abs(n) // abs(d) * (1 if (n < 0) == (d < 0) else -1)
    return (q, n - q * d)


def task_end(k):
    """The output task's end for each pair of answers (check, dequeue): finished or dropped, the direct task's result,
    the counter it went to; a task still running (check 0) does not end, but is counted. Stock (mi_sys-1-engine.md §4.5): finish
    on the check's 1, the direct record gets the check's answer, the counters are indexed by it, every answer counted
    before its branches; an input task's check the same way."""
    m, out = k.m, []
    ended = []

    def end(kind):
        def hook(u, a, size, _):
            ended.append(kind)
            u.reg_write(UC_ARM_REG_PC, u.reg_read(UC_ARM_REG_LR))
        return hook
    for name in ('finish_out_task', 'drop_out_task'):
        at = m.syms[name] & ~1
        m.u.hook_add(UC_HOOK_CODE, end(name.split('_')[0]), begin=at, end=at)
    for check, deq in ((0, 1), (1, 0), (1, 1), (2, 1), (3, 1)):
        ended.clear()
        dp = m.call('probe_task', [check, deq])
        m.call('process_done', [m.call('probe_rt', []), dp])
        res = m.call('probe_direct_res', [])
        counted = [m.call('probe_counted', [r]) for r in range(5)]
        kind = [] if check == 0 else 'finish' if check == 1 else 'drop'
        want = (kind, check, [int(r == check % 5) for r in range(5)])
        got = (ended[0] if len(ended) == 1 else ended, res, counted)
        out.append((f'task end, check {check} dequeue {deq}', got == want, f'ours {got}, stock {want}'))
    ended.clear()
    dp = m.call('probe_in_task', [])
    m.call('process_done', [m.call('probe_rt', []), dp])
    got, want = [m.call('probe_in_counted', [r]) for r in range(5)], [1, 0, 0, 0, 0]
    out.append(('input task running, check 0', got == want and not ended, f'ours {got} {ended}, stock {want}'))
    return out


def no_name(k):
    """A release and an mmap lookup with no name: our answers against the stock mi_sys.ko's; our mmap table holds one
    item, so that the lookup reaches the names."""
    out = []
    m = k.m
    m.write(m.syms['items'], struct.pack('<I', m.alloc(b'E_MMAP_ID_TEST\0')))
    m.write(m.syms['meminfo'] + 16, struct.pack('<I', 1))
    for name, args in (('mi_sys_FreeMMAPReservedArea', [0]), ('MI_SYSCFG_GetMmapInfo', [0, 0])):
        try:
            ours = hex(k.m.call(name, args))
        except RuntimeError as e:
            ours = f'fault {e}'
        stock = hex(k.stock.m.call(name, args))
        out.append((f'{name}(NULL)', ours == stock, f'ours {ours}, stock {stock}'))
    return out


class Stock:
    """The stock mi_sys.ko: its MI_SYS_IMPL_FlushInvCache on an address and a size, in a process or not."""

    def __init__(self):
        self.calls = []
        self.m = Ko(STOCK, {'CamOsMemFlush': lambda m, a: self.calls.append((a[0], a[1])) or 0,
                            # its error log (MI_SYS_LOG_IMPL_PrintLog), not compared
                            'memset': lambda m, a: m.write(a[0], bytes([a[1] & 0xFF]) * a[2]) or a[0],
                            'vsnprintf': lambda m, a: 0, 'MI_COMMON_Print': lambda m, a: 0,
                            'vprintk': lambda m, a: 0, 'printk': lambda m, a: 0})
        self.task = self.m.alloc(bytes(4096))
        self.m.write(TI + STOCK_TI_TASK, struct.pack('<I', self.task))

    def process(self, on):
        self.m.write(self.task + STOCK_TASK_MM, struct.pack('<I', 0x5e000000 if on else 0))

    def flush(self, va, size):
        self.calls = []
        r = self.m.call('MI_SYS_IMPL_FlushInvCache', [va, size])
        return r, self.calls


def printf(m, fmt, first):
    """The kernel's printf for the listing's formats; the arguments from register `first` on, then the stack."""
    from koload import ARGS as regs
    reg, stack = first, 0

    def word(wide):
        nonlocal reg, stack
        if wide:
            reg += reg & 1
            if reg + 1 < 4:
                v = m.u.reg_read(regs[reg]) | m.u.reg_read(regs[reg + 1]) << 32
                reg += 2
                return v
            reg, stack = 4, stack + (stack & 1)
            v = m.stack_arg(stack) | m.stack_arg(stack + 1) << 32
            stack += 2
            return v
        if reg < 4:
            reg += 1
            return m.u.reg_read(regs[reg - 1])
        stack += 1
        return m.stack_arg(stack - 1)

    def one(mt):
        width, length, conv = mt.groups()
        if conv == '%':
            return '%'
        v = word(length == 'll')
        s = (m.cstr(v).decode('latin-1') if conv == 's' else f'{v:x}' if conv == 'x' else
             str(v - (1 << 32) if v & 0x80000000 else v))
        return s.rjust(int(width or 0))
    return re.sub(r'%(\d*)(ll|l)?([dxs%])', one, fmt)


def script(k):
    """The allocation script; returns its answers, the record in k.log."""
    out = []
    heap = k.heap()
    out.append(('heap', bool(heap)))
    pas = []
    for size in (0x100000, 0x3000, 0x7E9000, 0x40000):
        r, pa = k.alloc(size)
        out.append(('alloc', size, r, hex(pa)))
        pas.append((pa, size))
    # in the kernel: a kernel thread maps and flushes
    for (pa, size), cached in zip(pas, (True, False, True, False)):
        va = k.vmap(pa, size, cached)
        out.append(('vmap', hex(pa), size, cached, bool(va)))
        if va:
            out.append(('flush', size, hex(k.flush(va, size))))
            out.append(('flush part', hex(k.flush(va + 0x40, 0x100))))
            out.append(('flush past', hex(k.flush(va, size + 0x2000))))
            out.append(('flush no size', hex(k.flush(va, 0))))
            k.call('mem_vunmap', va)
    out.append(('flush other', hex(k.flush(0xC0100000, 0x1000))))
    out.append(('flush no address', hex(k.flush(0, 0x1000))))
    out.append(('flush user address, no process', hex(k.flush(0x10000000, 0x1000))))
    # in a process: MI_SYS_Mmap's mappings and their flush
    k.process(True)
    for (pa, size), cached in zip(pas, (True, False, True, False)):
        r, va = k.map_user(pa, size, cached)
        out.append(('map user', hex(pa), size, cached, hex(r), bool(va)))
        if va:
            out.append(('flush user', hex(k.flush(va, size))))
            out.append(('flush user part', hex(k.flush(va + 0x1040, 0x80))))
            out.append(('unmap user', k.call('mem_unmap_user', va, size)))
    out.append(('map user unaligned', hex(k.map_user(pas[0][0] + 0x10, 0x100, True)[0])))
    out.append(('map user Linux memory', hex(k.map_user(0x100000, 0x1000, True)[0])))
    r, va = k.map_user(0x40000000, 0x2000, False)
    out.append(('map user not memory', hex(r), bool(va)))
    out.append(('flush user off the heaps', hex(k.flush(0x20000000, 0x1000))))
    out.append(('flush kernel address in a process', hex(k.flush(0xC0100000, 0x1000))))
    k.process(False)
    out.append(('listing', k.listing(heap)))
    for pa, _ in pas[::2]:
        out.append(('free', hex(pa), k.free(pa)))
    # the edge of the free slices: take what is left, one more, then give one back and take it again
    n = 0
    while True:
        r, pa = k.alloc(0x400000)
        if r:
            break
        pas.append((pa, 0x400000))
        n += 1
    out.append(('filled', n, hex(r)))
    out.append(('free last', k.free(pas[-1][0])))
    r, pa = k.alloc(0x400000)
    out.append(('again', hex(r), hex(pa)))
    out.append(('listing full', k.listing(heap)))
    return out


def check_flushes(log):
    """Each flush against the stock one on the same arguments: the same answer; the cache op over the same range and
    the barrier where the stock one calls CamOsMemFlush, nothing where it calls nothing."""
    bad = []
    for e in log:
        if e[0] != 'flush':
            continue
        _, va, size, r, did, rs, calls = e
        want = [x for c in calls for x in (('cache',) + c, ('barrier',))]
        if r != rs or did != want:
            bad.append(f'flush {va:#x} {size:#x}: ours {r:#x} {did}, stock {rs:#x} CamOsMemFlush {calls}')
    return bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('-v', action='store_true')
    a = ap.parse_args()
    runs, fails = {}, 0
    for rel in ('4.9.227', '7.3.6'):
        k = Kernel(rel)
        out = script(k)
        runs[rel] = (out, k.log, check_flushes(k.log))
        for name, ok, why in task_end(k) + no_name(k):
            fails += not ok
            print(('ok   ' if ok else 'FAIL ') + f'{rel}: {name}' + ('' if ok and not a.v else f'  {why}'))
    a49, a73 = runs['4.9.227'], runs['7.3.6']
    for x, y in zip(a49[0], a73[0]):
        ok = x == y
        fails += not ok
        if x[0].startswith('listing'):
            print(('ok   ' if ok else 'FAIL ') + f'{x[0]}: {len(x[1].splitlines())} lines')
            if a.v or not ok:
                print(x[1] + ('' if ok else f'7.3:\n{y[1]}'))
            continue
        print(('ok   ' if ok else 'FAIL ') + str(x) + ('' if ok else f'  7.3: {y}'))
    mmu = [[e for e in r[1] if e[0] in ('mmu', 'map', 'umap', 'uunmap')] for r in (a49, a73)]
    ok = mmu[0] == mmu[1]
    fails += not ok
    print(('ok   ' if ok else 'FAIL ') + f'MMU calls and mappings (kernel and user): {len(mmu[0])} on 4.9, {len(mmu[1])} on 7.3')
    if a.v or not ok:
        for x, y in zip(*mmu):
            print('  ', x, '' if x == y else f'  7.3: {y}')
    for rel, r in runs.items():
        n = sum(e[0] == 'flush' for e in r[1])
        fails += bool(r[2])
        print(('ok   ' if not r[2] else 'FAIL ') + f'{rel}: {n} flushes, each as the stock mi_sys.ko\'s: its answer, '
              f'the cache op and the barrier or nothing' + ''.join(f'\n   {b}' for b in r[2]))
    print(f'{"FAIL" if fails else "PASS"}: {fails} mismatches')
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
