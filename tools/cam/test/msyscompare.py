#!/usr/bin/env python3
"""Compare our microcam_msys.ko with the stock kernel's built-in msys under unicorn.
The stock msys runs from the raw kernel image (its functions by kallsyms, with its BDMA and MoveDMA HAL; every other
kernel function a Python handler), ours from its .ko (koload.py). Compared per case: each call's return, the record
it hands back (the DMEM record without its kernel address), the files' texts, every register write (bank, register,
value) outside the DMA engines, and the DMA moves. A move is compared as the bytes it moves: the registers of BDMA or
MoveDMA at each start, written by the stock side's HAL and on ours by our BDMA provider (mercury6-bdma, probed beside
ours, its channels 1 and 2 msys's as the DT gives them), each turned into runs of (source, destination, bytes) or a
fill with what its source registers hold.
The address 0xFFFFFFFF selects the second MIU on the stock side (Mercury6 has none) and is refused by ours: those
cases expect stock's move against our -1.

The same cases run our 4.9 or our 7.3 build (--ours); the DMA cases only the 7.3 build: the stock 4.9 kernel has no
dmaengine, so there our DMA calls have no channel.

usage: msyscompare.py [--vendor-image IMG] [--ksyms TXT] [--ours KO] [-v] [-k CASE] [--coverage]
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools).
  Exit 0 when every case matches, 1 on any mismatch."""
import argparse
import os
import re
import struct
import sys

from math import gcd

from unicorn import UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE
from unicorn.arm_const import UC_ARM_REG_C13_C0_3

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
import klayout  # noqa: E402
from koload import Ko, Image, STACK, STACK_SZ, STUBS_SZ  # noqa: E402
from miucompare import libc_handlers, s32  # noqa: E402
from chipcompare import CTYPE  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

DEFAULT_IMAGE = os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'kernel-Image')
DEFAULT_KSYMS = os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'kallsyms.txt')
DEFAULT_OURS = os.path.join(REPO, 'kmods/microcam-msys/microcam_msys.ko')
BDMA_SRC = os.path.join(REPO, 'kernel/src/drivers/dma/mercury6-bdma.c')
STOCK = [(0xc01f3aa0, 0xc01f4298),	# BDMA's and MoveDMA's HAL: the registers of a move
         (0xc01f4394, 0xc01f59a4),	# msys
         (0xc020eb58, 0xc020ed30),	# msys_request_dmem
         (0xc0207c38, 0xc0207ccc)]	# ms_get_temp
SYS_DEV_FILES = 0xc044d220 + 0xa8	# the class device's attributes, 16 bytes each
IO, IO_SZ = 0xFD000000, 0x400000	# the RIU: bank n at IO + n * 0x200
BDMA, MDMA = 0x1002, 0x100B
DMEM_PHYS = 0x23800000			# the CMA the buffers come from
FAULT = 0x10				# a user address whose copy fails
USER_END = 0xBF000000			# TASK_SIZE: from here up no user address
MAGIC = 0x4D530100			# 'MS', version 1.0


def at(bank, idx):
    return IO + bank * 0x200 + idx * 4


def ret64(e, v):
    """A 64-bit return: the high word in r1."""
    from unicorn.arm_const import UC_ARM_REG_R1
    e.u.reg_write(UC_ARM_REG_R1, v >> 32 & 0xffffffff)
    return v & 0xffffffff


def runs(src, dst, n, sw=0, sp=0, dw=0, dp=0):
    """The byte runs of a move of n bytes, lines on a side with a width (0: one run of bytes)."""
    out, p = [], 0
    while p < n:
        s_end = (p // sw + 1) * sw if sw else n
        d_end = (p // dw + 1) * dw if dw else n
        end = min(s_end, d_end, n)
        s = src + (p // sw * sp + p % sw if sw else p)
        d = dst + (p // dw * dp + p % dw if dw else p)
        if out and out[-1][0] + out[-1][2] == s and out[-1][1] + out[-1][2] == d:
            out[-1] = (out[-1][0], out[-1][1], out[-1][2] + end - p)
        else:
            out.append((s, d, end - p))
        p = end
    return out


def merge(moves):
    """Moves one after another as one list of runs (a blit ours splits in two is the same bytes)."""
    out = []
    for m in moves:
        if m[0] != 'copy' or not out or out[-1][0] != 'copy':
            out.append(m)
            continue
        rs = out[-1][1] + m[1]
        joined = [rs[0]]
        for r in rs[1:]:
            a = joined[-1]
            if a[0] + a[2] == r[0] and a[1] + a[2] == r[1]:
                joined[-1] = (a[0], a[1], a[2] + r[2])
            else:
                joined.append(r)
        out[-1] = ('copy', joined)
    return out


class Hw:
    def __init__(self, preset):
        self.mem, self.log, self.moves = {}, [], []
        for (bank, idx), v in preset.items():
            self.set16(at(bank, idx), v)

    def get16(self, a):
        return self.mem.get(a, 0) | self.mem.get(a + 1, 0) << 8

    def set16(self, a, v):
        self.mem[a], self.mem[a + 1] = v & 0xff, v >> 8 & 0xff

    def reg(self, bank, idx, n=1):
        return sum(self.get16(at(bank, idx + i)) << 16 * i for i in range(n))

    def write(self, a, size, v):
        w = a & ~3
        old = self.get16(w)
        for i in range(min(size, 2)):
            self.mem[a + i] = v >> 8 * i & 0xff
        bank, idx = (w - IO) // 0x200, (w - IO) % 0x200 // 4
        val = self.get16(w)
        if bank == BDMA and idx % 0x20 == 1:		# the status: a 1 written clears
            self.set16(w, old & ~val)
        elif bank == BDMA and idx % 0x20 == 0 and val & 1:
            self.bdma(idx)
        elif bank == MDMA and idx == 0 and val & 1:
            self.mdma()
        elif bank not in (BDMA, MDMA):
            self.log.append((hex(bank), hex(idx), hex(val)))

    def bdma(self, ch):
        r = lambda i, n=2: self.reg(BDMA, ch + i, n)  # noqa: E731
        path, sel = r(2, 1), r(3, 1)
        miu1 = [k for k, f in (('source', sel >> 12 & 3), ('destination', sel >> 14 & 3)) if f]
        lines = [r(0x12), r(0x14), r(0x16), r(0x18)] if r(0x10, 1) & 1 else [0, 0, 0, 0]
        if path & 0xf == 4:
            self.moves.append(('fill', r(6), r(8), hex(r(0xa)), 'source', hex(r(4)), *miu1))
        else:
            self.moves.append(('copy', runs(r(4), r(6), r(8), *lines), *miu1))
        # the move is over at once: done, and the interrupt if it is on
        self.set16(at(BDMA, ch + 1), self.reg(BDMA, ch + 1) | 8 | (4 if self.reg(BDMA, ch + 3) & 2 else 0))

    def mdma(self):
        r = lambda i: self.reg(MDMA, i, 2)  # noqa: E731
        lines = [r(9), r(0xb), r(0xd), r(0xf)] if self.reg(MDMA, 1) & 1 else [0, 0, 0, 0]
        sel = self.reg(MDMA, 0x30)
        miu1 = [k for k, b in (('source', 2), ('destination', 4)) if sel & b]
        self.moves.append(('copy', runs(r(3), r(5), self.reg(MDMA, 7) | (self.reg(MDMA, 8) & 0xfff) << 16, *lines),
                           *miu1))

    def read_hook(self, emu, a, size):
        emu.u.mem_write(a, bytes(self.mem.get(a + i, 0) for i in range(size)))


class Side:
    def __init__(self, vendor, args, case):
        self.vendor = vendor
        self.hw = Hw(case.get('regs', {}))
        self.notes, self.next_phys = [], DMEM_PHYS
        h = {n: (lambda e, a: 0) for n in (
            'mutex_lock', 'mutex_unlock', '__stack_chk_fail', 'printk', '_printk', 'vprintk', 'CamOsPrintf',
            'CamOsTsemInit', 'CamOsTsemDown', 'CamOsTsemDeinit', 'CamOsTsemTimedDown', 'down_read', 'up_read',
            'wait_for_completion', 'kfree', 'dma_alloc_from_coherent', 'dma_release_from_coherent', '__lock_text_start',
            'do_raw_spin_unlock', '_raw_spin_unlock_irqrestore', '_raw_spin_lock_irqsave', 'arm_heavy_mb',
            'warn_slowpath_null', 'v7_flush_kern_cache_all', 'flush_cache_all', 'Chip_Flush_CacheAll')}
        h.update(libc_handlers())
        h['sscanf'] = scan
        h['dump_stack'] = lambda e, a: (self.notes.append('dump_stack'), 0)[1]
        h['msleep'] = lambda e, a: (self.notes.append(('msleep', a[0])), 0)[1]
        h['msys_miu_client_switch'] = lambda e, a: (self.notes.append(('client_switch', a[0])), 0)[1]
        h['miu_set_bist'] = lambda e, a: (self.notes.append(('bist', a[0], a[1])), 0)[1]
        h['memset'] = h['mmioset'] = lambda e, a: (e.write(a[0], bytes([a[1] & 0xff]) * a[2]), a[0])[1]
        h['__memzero'] = h['mmiozero'] = lambda e, a: (e.write(a[0], bytes(a[1])), a[0])[1]
        h['vscnprintf'] = h['vsnprintf']
        h['gcd'] = lambda e, a: gcd(a[0], a[1])
        h['__aeabi_uidiv'] = lambda e, a: a[0] // a[1] if a[1] else 0
        h['Chip_Get_Device_ID'] = lambda e, a: self.hw.get16(at(0x1E, 0)) & 0xff
        h['Chip_Phys_to_MIU'] = lambda e, a: ret64(e, (a[0] | a[1] << 32) - 0x20000000)
        h['Chip_MIU_to_Phys'] = lambda e, a: ret64(e, (a[0] | a[1] << 32) + 0x20000000)
        h['Chip_Get_RIU_Phys'] = lambda e, a: ret64(e, 0x1F000000)
        h['Chip_Get_RIU_Size'] = lambda e, a: ret64(e, 0x400000)
        h['memcpy'] = h['mmiocpy'] = lambda e, a: (e.write(a[0], e.read(a[1], a[2])), a[0])[1]
        h['strcmp'] = lambda e, a: (e.cstr(a[0]) > e.cstr(a[1])) - (e.cstr(a[0]) < e.cstr(a[1]))
        h['strnlen'] = lambda e, a: min(len(e.cstr(a[0])), a[1])
        h['strncpy'] = lambda e, a: (e.write(a[0], e.cstr(a[1])[:a[2]].ljust(a[2], b'\0')), a[0])[1]
        h['strscpy'] = h['sized_strscpy'] = self.strscpy
        h['skip_spaces'] = lambda e, a: a[0] + len(e.cstr(a[0])) - len(e.cstr(a[0]).lstrip(b' \t\n'))
        h['kmem_cache_alloc'] = h['__kmalloc_cache_noprof'] = h['kmalloc_trace'] = lambda e, a: e.alloc(bytes(a[2] or 64))
        h['__kmalloc_noprof'] = lambda e, a: e.alloc(bytes(a[0]))
        h['kmem_cache_alloc'] = lambda e, a: e.alloc(bytes(256))
        h['arm_copy_from_user'] = h['__copy_from_user'] = self.copy_from_user
        h['arm_copy_to_user'] = h['__copy_to_user'] = h['__copy_to_user_std'] = self.copy_to_user
        h['sysctl_compaction_handler'] = lambda e, a: 0
        h['__class_create'] = lambda e, a: (self.notes.append(('class', e.cstr(a[1]).decode())), 0xc800)[1]
        h['class_create'] = lambda e, a: (self.notes.append(('class', e.cstr(a[0]).decode())), 0xc800)[1]
        h['__get_user_4'] = lambda e, a: (-14, 0, 0) if a[0] < 0x1000 else (0, 0, e.u32(a[0]))
        h['__put_user_4'] = lambda e, a: -14 if a[0] < 0x1000 else (e.write(a[0], struct.pack('<I', a[2])), 0)[1]
        h['get_user_pages'] = self.user_pages
        h['dma_alloc_attrs'] = lambda e, a: self.dma_alloc(e, a[1], a[2], 8)
        h['dma_free_attrs'] = h['arm_dma_free'] = lambda e, a: (self.notes.append(('free', hex(a[1]))), 0)[1]
        h['arm_dma_alloc'] = lambda e, a: self.dma_alloc(e, a[1], a[2], 4)
        if vendor:
            self.e = Image(args.vendor_image, args.ksyms, h, STOCK, args.cover)
            self.e.write(self.e.syms['m_ptBdmaParam'] + 0x90, b'\1' * 4)	# the channels' "initialised"
            for head in ('kept_mem_head', 'fixed_mem_head'):		# the DMEM lists (bss): empty
                a = self.e.syms[head]
                self.e.write(a, struct.pack('<II', a, a))
        else:
            self.L = L = klayout.load(args.ours, 'msys')
            data = {'mem_map': 4, '__pv_phys_pfn_offset': 4, '_ctype': CTYPE}
            if 'OPS_SIZE' in L:
                data['arm_dma_ops'] = L['OPS_SIZE']
            self.e = Ko(args.ours, h, data=data)
            e = self.e
            if 'OPS_SIZE' in L:
                ops = e.syms['arm_dma_ops']
                e.write(ops + L['OPS_ALLOC'], struct.pack('<I', e.add_stub('arm_dma_alloc')))
                e.write(ops + L['OPS_FREE'], struct.pack('<I', e.add_stub('arm_dma_free')))
            e.write(e.syms['riu'], struct.pack('<I', IO))
            e.write(e.syms['msys_pdev'], struct.pack('<I', e.alloc(bytes(1024))))
        # the caller's task, by its thread_info (4.9) and the register 7.3 keeps it in; its mm is never used: the
        # mmap lock and get_user_pages are handlers
        task = self.e.alloc(bytes(8192))
        ti = (STACK + STACK_SZ - 0x1000) & ~0x1fff
        self.e.write(ti + 8, struct.pack('<I', USER_END))	# addr_limit: the user range's end
        self.e.write(ti + 12, struct.pack('<I', task))
        self.e.u.reg_write(UC_ARM_REG_C13_C0_3, task)
        mm = self.e.syms['mem_map']
        self.e.write(mm, struct.pack('<I', 0xc1000000))
        self.e.write(self.e.syms['__pv_phys_pfn_offset'], struct.pack('<I', 0x20000))
        self.e.u.mem_map(IO, IO_SZ)
        hw = self.hw
        self.e.u.hook_add(UC_HOOK_MEM_WRITE, lambda u, acc, a, s, v, _: hw.write(a, s, v), begin=IO, end=IO + IO_SZ - 1)
        self.e.u.hook_add(UC_HOOK_MEM_READ, lambda u, acc, a, s, v, _: hw.read_hook(self.e, a, s), begin=IO,
                          end=IO + IO_SZ - 1)
        if not vendor and 'VD_NODE' in self.L:		# 4.9: no dmaengine, no provider
            self.provider(h)

    # ---- the kernel's side ----
    def strscpy(self, e, a):
        s = e.cstr(a[1])
        n = min(len(s), a[2] - 1)
        e.write(a[0], s[:n] + b'\0')
        return n if len(s) < a[2] else -7

    def copy_from_user(self, e, a):
        if a[1] == FAULT:
            return a[2]
        e.write(a[0], e.read(a[1], a[2]))
        return 0

    def copy_to_user(self, e, a):
        if a[0] == FAULT:
            return a[2]
        e.write(a[0], e.read(a[1], a[2]))
        return 0

    def user_pages(self, e, a):
        """One page: the user address's page in the fake mem_map, its frame the address's own."""
        start = a[0]
        pages = a[3]
        if start < 0x1000:
            return -14
        pfn = (start >> 12) - 0x20000
        e.write(pages, struct.pack('<I', 0xc1000000 + 32 * pfn))
        return 1

    def dma_alloc(self, e, size, handle, width):
        phys = self.next_phys
        self.next_phys += (size + 0xfff) & ~0xfff
        e.write(handle, struct.pack('<Q' if width == 8 else '<I', phys))
        return e.alloc(bytes(16), 4096)

    # ---- our BDMA provider, its channels msys's ----
    def provider(self, h):
        """mercury6-bdma probed beside ours with the kernel's dmaengine and virt-dma helpers as handlers; msys's
        "fill" and "copy" are its channels 1 and 2. Waiting for a move runs the channels' interrupt handlers."""
        e, L = self.e, self.L
        vcs, irqs, cookie = [], [], [0]

        def init_list(m, head):
            m.write(head, struct.pack('<II', head, head))

        def move_tail(m, node, head):
            nxt, prev = m.u32(node), m.u32(node + 4)
            m.write(prev, struct.pack('<I', nxt))
            m.write(nxt + 4, struct.pack('<I', prev))
            last = m.u32(head + 4)
            m.write(node, struct.pack('<II', head, last))
            m.write(last, struct.pack('<I', node))
            m.write(head + 4, struct.pack('<I', node))

        def vchan_init(m, a):
            for k in ('VC_ALLOCATED', 'VC_SUBMITTED', 'VC_ISSUED', 'VC_COMPLETED', 'VC_TERMINATED'):
                init_list(m, a[0] + L[k])
            m.write(a[0] + L['VC_CHAN'] + L['CHAN_DEVICE'], struct.pack('<I', a[1]))
            vcs.append(a[0])

        def tx_submit(m, a):				# the cookie, and the descriptor to the submitted list
            cookie[0] += 1
            m.write(a[0] + L['TX_COOKIE'], struct.pack('<i', cookie[0]))
            vc = m.u32(a[0] + L['TX_CHAN']) - L['VC_CHAN']
            move_tail(m, a[0] - L['VD_TX'] + L['VD_NODE'], vc + L['VC_SUBMITTED'])
            return cookie[0]

        def bit(m, a, test):
            w = a[1] + a[0] // 32 * 4
            old = m.u32(w)
            m.write(w, struct.pack('<I', old | 1 << a[0] % 32))
            return old >> a[0] % 32 & 1 if test else None

        h.update({
            'devm_kmalloc': lambda m, a: m.alloc(bytes(a[1])),
            'devm_platform_ioremap_resource': lambda m, a: at(BDMA, 0),
            'devm_clk_get_enabled': lambda m, a: m.alloc(bytes(64)),
            'platform_get_irq': lambda m, a: 72 + a[1],
            'devm_request_threaded_irq': lambda m, a: (irqs.append((a[1], a[2], m.stack_arg(2))), 0)[1],
            'vchan_init': vchan_init, 'vchan_tx_submit': tx_submit,
            '_set_bit': lambda m, a: bit(m, a, False), '_test_and_set_bit': lambda m, a: bit(m, a, True),
            'dma_async_tx_descriptor_init': lambda m, a: m.write(a[0] + L['TX_CHAN'], struct.pack('<I', a[1])),
            'dmaenginem_async_device_register': lambda m, a: 0, 'of_dma_controller_register': lambda m, a: 0,
            '__tasklet_schedule': lambda m, a: 0, '_raw_spin_lock': lambda m, a: 0, '_raw_spin_unlock': lambda m, a: 0,
            '__aeabi_uidivmod': lambda m, a: (a[0] // a[1], a[0] % a[1]),
            'wait_for_completion': lambda m, a: [m.call(fn, [irq, dev]) for irq, fn, dev in irqs] and 0,
        })
        ko = klayout.build('7.3.6', 'mercury6-bdma', {'mercury6-bdma.c': open(BDMA_SRC, 'rb').read()},
                           'obj-m := mercury6-bdma.o\nccflags-y := -I$(srctree)/drivers/dma '
                           # the kernel the tree built has the provider too: its export takes another name here
                           '-Dmercury6_bdma_prep_fill=t_mercury6_bdma_prep_fill\n')
        b = Ko(os.path.join(ko, 'mercury6-bdma.ko'), h, {'kmalloc_caches': 1024}, host=e,
               image_base=(e.stubs + STUBS_SZ + 0xFFFF) & ~0xFFFF)
        r = s32(e.call(b.syms['bdma_probe'], [e.alloc(bytes(2048))]))
        if r:
            raise SystemExit(f'mercury6-bdma: probe {r}')
        # msys's 32-bit fill is the provider's export: msys's import runs it with msys's registers and stack words
        fill = b.syms['t_mercury6_bdma_prep_fill']
        h['mercury6_bdma_prep_fill'] = lambda m, a: m.call(fill, a[:4] + [m.stack_arg(i) for i in range(3)])
        for name, n in (('fill_ch', 1), ('copy_ch', 2)):
            e.write(e.syms[name], struct.pack('<I', vcs[n] + L['VC_CHAN']))

    # ---- the calls ----
    def rec(self, name=b'', length=0, phys=0, tag=MAGIC, size=0x40):
        return struct.pack('<I32sIQQII', tag, name, length, phys, 0, 0, size)

    def unrec(self, a):
        tag, name, length, phys, kaddr, reserved, size = struct.unpack('<I32sIQQII', self.e.read(a, 0x40))
        return hex(tag), name.rstrip(b'\0').decode('latin1'), hex(length), hex(phys), bool(kaddr), reserved, size

    def ioctl(self, cmd, data, back):
        e = self.e
        arg = data if isinstance(data, int) else e.alloc(data)
        r = s32(e.call('msys_ioctl', [0, cmd, arg]))
        return r, e.read(arg, back).hex() if back and arg > 0x1000 else None

    def file(self, name):
        e = self.e
        if self.vendor:
            for i in range(11):
                a = SYS_DEV_FILES + 16 * i
                if e.cstr(e.u32(a)).decode() == name:
                    return a, e.u32(a + 8), e.u32(a + 12)
            raise KeyError(name)
        a = e.syms['dev_attr_' + name]
        return a, e.u32(a + 8), e.u32(a + 12)

    def step(self, op, *a):
        e = self.e
        if op == 'ioctl':				# cmd, record bytes or an address, bytes to read back
            r, back = self.ioctl(a[0], a[1], a[2])
            if back and a[0] in (0x530F, 0x5310):		# a DMEM record: without its kernel address
                back = self.unrec(e.alloc(bytes.fromhex(back)))
            if a[0] == 0x5319 and r:		# stock hands back a word it never set
                back = None
            return r, back
        if op == 'request':				# name, length: the exported call
            r = e.alloc(self.rec(a[0].encode(), a[1]))
            return s32(e.call('msys_request_dmem', [r])), self.unrec(r)
        if op == 'release':				# name, phys
            r = e.alloc(self.rec(a[0].encode(), 0, a[1]))
            return s32(e.call('msys_release_dmem', [r]))
        if op == 'by_phys':
            r = e.alloc(self.rec())
            return s32(e.call('msys_find_dmem_by_phys', [a[0], 0, r])), self.unrec(r)
        if op == 'by_name':
            r = e.alloc(self.rec())
            return s32(e.call('msys_find_dmem_by_name', [e.alloc(a[0].encode() + b'\0'), r])), self.unrec(r)
        if op in ('fix', 'unfix'):
            return s32(e.call(f'msys_{op}_dmem', [e.alloc(a[0].encode() + b'\0')]))
        if op == 'show':
            attr, show, _ = self.file(a[0])
            buf = e.alloc(bytes(4096))
            n = s32(e.call(show, [0, attr, buf]))
            return n, e.read(buf, n).decode('latin1') if 0 < n <= 4096 else None
        if op == 'store':
            attr, _, store = self.file(a[0])
            text = a[1].encode()
            return s32(e.call(store, [0, attr, e.alloc(text + b'\0'), len(text)]))
        if op == 'call':
            return s32(e.call(a[0], list(a[1:])))
        if op == 'void':				# a call without a value
            e.call(a[0], list(a[1:]))
            return None
        if op == 'uuid':
            buf = e.alloc(bytes(8))
            return s32(e.call('msys_read_uuid', [buf])), e.read(buf, 8).hex()
        if op in ('copy', 'fill', 'blit'):		# the record's words; the moves are compared after the case
            fmt = {'copy': '<QQI', 'fill': '<QII', 'blit': '<QQ5I'}[op]
            return s32(e.call(f'msys_dma_{op}', [e.alloc(struct.pack(fmt, *a))]))
        raise ValueError(op)


def run_case(args, name, case):
    out = []
    for vendor in (True, False):
        s = Side(vendor, args, case)
        res = []
        for st in case['steps']:
            try:
                res.append((st[0], s.step(*st)))
            except RuntimeError as err:
                res.append((st[0], 'error', str(err)))
                break
        out.append((res, s.hw.log, merge(s.hw.moves), [n for n in s.notes if n[0] != 'free']))
    (rv, lv, mv, nv), (ro, lo, mo, no) = out
    for (bank, idx), note in case.get('inlined', {}).items():	# stock's inlined call: ours imports it
        reg = (hex(bank), hex(idx))
        nv = nv + [note for w in lv if w[:2] == reg]
        lv = [w for w in lv if w[:2] != reg]
    for group in case.get('any_order', ()):	# writes the device sees as one setup: compared as a set
        lv, lo = any_order(lv, group), any_order(lo, group)
    diffs = []
    skip = case.get('skip', ())			# not compared: done by another module (its own compare)
    if 'writes' in skip:
        lv = lo = None
    if 'notes' in skip:
        nv = case['notes']
    expect = case.get('ours')			# what ours does instead where it differs on purpose
    if expect:
        ro_cmp, mo_cmp = [(st[0], expect['returns']) for st in case['steps']], expect['moves']
        if ro != ro_cmp or mo != mo_cmp:
            diffs.append(f'ours {ro} {mo}, expected {ro_cmp} {mo_cmp}')
        if args.v:
            print(f'      stock: {rv} {mv}')
        return diffs
    if rv != ro:
        diffs += [f'step {i} {a[0]}: stock {a[1:]} ours {b[1:]}' for i, (a, b) in enumerate(zip(rv, ro)) if a != b]
    if lv != lo:
        i = next((i for i, (a, b) in enumerate(zip(lv, lo)) if a != b), min(len(lv), len(lo)))
        diffs.append(f'writes differ from #{i}: stock {lv[i:i + 6]} ours {lo[i:i + 6]} (of {len(lv)} / {len(lo)})')
    if mv != mo:
        diffs.append(f'moves: stock {mv} ours {mo}')
    if nv != no:
        diffs.append(f'notes: stock {nv} ours {no}')
    return diffs


def scan(e, a):
    """The kernel's sscanf for msys's two conversions (%d, %u, %s with an optional width): the count converted."""
    text, n = e.cstr(a[0]), 0
    for width, kind in re.findall(r'%(\d*)([dus])', e.cstr(a[1]).decode())[:2]:
        text = text.lstrip(b' \t\n')
        m = re.match(rb'\S{1,%d}' % int(width or 4096) if kind == 's' else rb'[+-]?\d+', text)
        if not m:
            break
        word, text = m.group(), text[m.end():]
        e.write(a[2 + n], word + b'\0' if kind == 's' else struct.pack('<i', int(word)))
        n += 1
    return n


def any_order(log, group):
    """The log with each run of writes to the registers of GROUP ((bank, register) pairs) sorted."""
    keys = {(hex(b), hex(i)) for b, i in group}
    out, run = [], []
    for w in log + [None]:
        if w is not None and w[:2] in keys:
            run.append(w)
            continue
        out += sorted(run)
        run = []
        if w is not None:
            out.append(w)
    return out


def dmem_rec(name=b'', length=0, phys=0, tag=MAGIC, size=0x40):
    return struct.pack('<I32sIQQII', tag, name, length, phys, 0, 0, size)


def cases():
    c = {}
    good = {0x530F: dmem_rec(b'none'), 0x5310: dmem_rec(b'buf', 0x1800), 0x5311: dmem_rec(b'buf'),
            0x5312: struct.pack('<II', MAGIC, 8), 0x5313: struct.pack('<IQI', MAGIC, 0x23000000, 16),
            0x5314: struct.pack('<IQI', MAGIC, 0x03000000, 16), 0x5315: struct.pack('<IQII', MAGIC, 0, 0, 20),
            0x5316: dmem_rec(b'buf'), 0x5317: dmem_rec(b'buf'), 0x5332: struct.pack('<IQI', MAGIC, 0, 16)}
    for cmd, rec in good.items():
        n = len(rec)
        bad_tag = struct.pack('<I', 0x12340100) + rec[4:]
        bad_major = struct.pack('<I', 0x4D530001) + rec[4:]
        bad_size = rec[:-4] + struct.pack('<I', n + 4)
        c[f'ioctl-{cmd:x}'] = {'regs': UUID, 'steps': [('ioctl', cmd, rec, n), ('ioctl', cmd, bad_tag, n),
                                                       ('ioctl', cmd, bad_major, n), ('ioctl', cmd, bad_size, n),
                                                       ('ioctl', cmd, FAULT, 0)]}
    c['ioctl-user-page'] = {'steps': [('ioctl', 0x5319, struct.pack('<I', 0x23456789), 4),
                                      ('ioctl', 0x5319, struct.pack('<I', 0x10), 4), ('ioctl', 0x5319, FAULT, 0)]}
    c['ioctl-temperature'] = {'regs': TSENSOR, 'any_order': [TS_SETUP], 'steps': [('ioctl', 0x5378, bytes(4), 4), ('ioctl', 0x5378, FAULT, 0)]}
    c['ioctl-unknown'] = {'steps': [('ioctl', 0x5318, bytes(64), 0), ('ioctl', 0x4D10, bytes(64), 0),
                                    ('ioctl', 0xC0045310, dmem_rec(b'a', 16), 0), ('ioctl', 0xC0405310, 0xBEFFFFF0, 0),
                                    ('ioctl', 0x80045378, 0xFFFFFFFE, 0), ('ioctl', 0x40045318, 0xC0000000, 0),
                                    ('ioctl', 0x40045318, USER_END - 4, 0)]}
    c['dmem-ioctl'] = {'steps': [('ioctl', 0x5310, dmem_rec(b'one', 0x1800), 64),
                                 ('ioctl', 0x5310, dmem_rec(b'one', 0x10), 64),
                                 ('ioctl', 0x5310, dmem_rec(b'two', 0x10), 64),
                                 ('ioctl', 0x530F, dmem_rec(b'one'), 64), ('ioctl', 0x530F, dmem_rec(b'three'), 64),
                                 ('ioctl', 0x530F, dmem_rec(b''), 64), ('show', 'dmem'),
                                 ('ioctl', 0x5311, dmem_rec(b'one'), 0), ('ioctl', 0x5311, dmem_rec(b'one'), 0),
                                 ('show', 'dmem')]}
    c['dmem-bad-name'] = {'steps': [('ioctl', 0x5310, dmem_rec(b''), 64), ('ioctl', 0x5310, dmem_rec(b'x' * 32), 64),
                                    ('ioctl', 0x5310, dmem_rec(b'zero', 0), 64), ('show', 'dmem')]}
    c['dmem-calls'] = {'steps': [('request', 'a', 0x100), ('request', 'bb', 0x2000), ('request', 'a', 0x5000),
                                 ('by_name', 'a'), ('by_name', 'b'), ('by_name', 'bbb'), ('by_phys', 0x23800010),
                                 ('by_phys', 0x23801000), ('by_phys', 0x23803000), ('by_phys', 0),
                                 ('release', '', 0x23801000), ('release', 'a', 0), ('release', 'zz', 0x5),
                                 ('show', 'dmem')]}
    c['dmem-fix'] = {'steps': [('request', 'a', 0x100), ('fix', 'a'), ('fix', 'a'), ('fix', ''), ('unfix', 'a'),
                               ('unfix', 'nope'), ('fix', 'b'), ('release', 'a', 0), ('show', 'dmem')]}
    c['files-dmem'] = {'regs': {(0x1012, 0x69): 0x1234, (0x1012, 0x6F): 0x00FF}, 'any_order': [MIU_BIST],
                       'inlined': {(0x1012, 0x7F): ('client_switch', 0)}, 'steps': [
        ('store', 'dmem_alloc', 'test 4096'), ('store', 'dmem_alloc', 'MIU_TEST 65536'), ('store', 'dmem_alloc', ''),
        ('store', 'dmem_alloc', 'zero 0'), ('store', 'dmem_alloc', 'nosize'), ('show', 'dmem'),
        ('store', 'dmem_release', 'test'), ('store', 'dmem_release', 'gone'), ('store', 'dmem_release', ''),
        ('show', 'dmem')]}
    # a text that starts with a space is refused, by both files
    c['files-dmem-space'] = {'steps': [('store', 'dmem_alloc', ' lead 4096'), ('store', 'dmem_alloc', '\tlead 4096'),
                                       ('store', 'dmem_alloc', 'kept 4096'), ('store', 'dmem_release', ' kept'),
                                       ('show', 'dmem')]}
    # a name past the stack buffer: stock writes past it, ours reads the first 63 characters and refuses the rest
    c['files-dmem-long'] = {'steps': [('store', 'dmem_alloc', 'n' * 100 + ' 4096')],
                            'ours': {'returns': -22, 'moves': []}}
    c['files-bist'] = {'skip': ('writes', 'notes'), 'notes': [('bist', 1, 50), ('bist', 0, 0)], 'steps': [('store', 'bw_set_bist', '1 50'), ('store', 'bw_set_bist', '0 0'),
                                 ('store', 'bw_set_bist', '1 99'), ('store', 'bw_set_bist', '1'),
                                 ('store', 'bw_set_bist', 'x')]}
    for name, regs in (('cold', {}), ('watchdog', {(0x0030, 0x02): 1}), ('software', {(0x0006, 0x01): 1}),
                       ('ids', {(0x001E, 0x00): 0x00F2, (0x001E, 0x01): 0x0300, **UUID})):
        c['files-' + name] = {'regs': {**regs, **TSENSOR}, 'any_order': [TS_SETUP], 'steps': [
            ('show', 'REBOOT_TYPE'), ('show', 'CHIP_ID'), ('show', 'CHIP_VERSION'), ('show', 'TEMP_R'),
            ('call', 'msys_get_rebootType'), ('call', 'msys_get_chipVersion'), ('uuid',)]}
    c['reboot-set'] = {'steps': [('void', 'msys_set_rebootType', 1), ('void', 'msys_set_rebootType', 2),
                                 ('void', 'msys_set_rebootType', 3)]}
    c['tsensor-none-burnt'] = {'regs': {(0x0014, 0x46): 0x0150}, 'any_order': [TS_SETUP], 'steps': [('show', 'TEMP_R')]}
    c['class'] = {'steps': [('call', 'msys_get_sysfs_class')]}	# the same class twice
    # the DMA calls: copy (src, dst, len), fill (dst, len, pattern), blit (src, dst, pitches, widths, len)
    c['dma-copy'] = {'steps': [('copy', 0x03000000, 0x04000000, 0x1000), ('copy', 0x03000100, 0x04000010, 0x30)]}
    c['dma-fill'] = {'steps': [('fill', 0x03000000, 0x1000, 0x11223344), ('fill', 0x03000040, 0x40, 0xFF)]}
    # a fill leaves the source registers 0, whatever an earlier move left in them
    c['dma-fill-source'] = {'regs': {(BDMA, 0x20 * ch + i): 0x5A5A for ch in range(4) for i in (4, 5)},
                            'steps': [('fill', 0x03000000, 0x100, 0x11223344)]}
    c['dma-blit-plain'] = {'steps': [('blit', 0x03000000, 0x04000000, 0, 0x800, 0x400, 0x400, 0x2000),
                                     ('blit', 0x03000000, 0x04000000, 0, 0, 0x400, 0x400, 0x100)]}
    c['dma-blit-lines'] = {'steps': [('blit', 0x03000000, 0x04000000, 0x800, 0x1000, 0x400, 0x400, 0x4000),
                                     ('blit', 0x03000000, 0x04000000, 0x400, 0x400, 0x400, 0x400, 0x1000)]}
    c['dma-blit-widths'] = {'steps': [('blit', 0x03000000, 0x04000000, 0x800, 0x600, 0x300, 0x200, 0x1200),
                                      ('blit', 0x03000000, 0x04000000, 0x100, 0x100, 0xC0, 0x40, 0x300)]}
    c['dma-blit-part'] = {'steps': [('blit', 0x03000000, 0x04000000, 0x800, 0x1000, 0x400, 0x400, 0x4321),
                                    ('blit', 0x03000000, 0x04000000, 0x800, 0x600, 0x300, 0x200, 0x1234),
                                    ('blit', 0x03000000, 0x04000000, 0x800, 0x600, 0x700, 0x500, 0x80)]}
    c['dma-blit-bad'] = {'steps': [('blit', 0x03000000, 0x04000000, 0x100, 0x800, 0x400, 0x400, 0x1000)]}
    c['dma-second-miu-copy'] = {'steps': [('copy', 0xFFFFFFFF, 0x04000000, 0x100)],
                                'ours': {'returns': -1, 'moves': []}}
    # stock's copy looks at the low word only and copies from 0x03000000; ours refuses as the fill and the blit do
    c['dma-second-miu-copy-high'] = {'steps': [('copy', 0x1_03000000, 0x04000010, 0x30)],
                                     'ours': {'returns': -1, 'moves': []}}
    c['dma-second-miu-fill'] = {'steps': [('fill', 0xFFFFFFFF, 0x100, 0x5A)], 'ours': {'returns': -1, 'moves': []}}
    c['dma-second-miu-fill-high'] = {'steps': [('fill', 0x1_03000000, 0x40, 0xFF)], 'ours': {'returns': -1, 'moves': []}}
    c['dma-second-miu-blit'] = {'steps': [('blit', 0x03000000, 0xFFFFFFFF, 0x800, 0x800, 0x400, 0x400, 0x800)],
                                'ours': {'returns': -1, 'moves': []}}
    c['dma-blit-zero-width'] = {'steps': [('blit', 0x03000000, 0x04000000, 0x800, 0x800, 0, 0x400, 0x800)],
                                'ours': {'returns': -1, 'moves': []}}
    c['dma-blit-zero-widths'] = {'steps': [('blit', 0x03000000, 0x04000000, 0x800, 0x800, 0, 0, 0x100)],
                                'ours': {'returns': -1, 'moves': []}}
    return c


UUID = {(0x101F, 0x7C): 0x1111, (0x101F, 0x7D): 0x2222, (0x101F, 0x7E): 0x3333}
TS_SETUP = [(0x0014, 0x19), (0x0014, 0x10), (0x000E, 0x64), (0x000E, 0x2F)]
MIU_BIST = [(0x1012, 0x69), (0x1012, 0x6F), (0x1012, 0x71), (0x1012, 0x72), (0x1012, 0x73)]
TSENSOR = {(0x101F, 0x51): 0x0019, (0x101F, 0x50): 0x3000, (0x0014, 0x46): 0x0150}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--vendor-image', default=DEFAULT_IMAGE)
    ap.add_argument('--ksyms', default=DEFAULT_KSYMS)
    ap.add_argument('--ours', default=DEFAULT_OURS)
    ap.add_argument('-k', action='append', help='run only cases whose name holds this')
    ap.add_argument('-v', action='store_true')
    ap.add_argument('--coverage', action='store_true')
    args = ap.parse_args()
    args.cover = set() if args.coverage else None
    fails = 0
    all_ = cases()
    names = [n for n in all_ if not args.k or any(k in n for k in args.k)]
    no_dma = klayout.release(args.ours) == '4.9.227'
    for name in names:
        if no_dma and name.startswith('dma-'):
            print('skip ' + name + ' (4.9: no dmaengine)')
            continue
        diffs = run_case(args, name, all_[name])
        fails += bool(diffs)
        print(('FAIL ' if diffs else 'ok   ') + name)
        for d in diffs[:None if args.v else 4]:
            print('     ', d[:None if args.v else 600])
    ran = len([n for n in names if not (no_dma and n.startswith('dma-'))])
    print(f'{ran - fails} of {ran} cases match')
    if args.coverage:
        ks = [ln.split() for ln in open(args.ksyms)]
        fns = sorted({n for a, t, n in (k[:3] for k in ks)
                      if t in 'tT' and any(lo <= int(a, 16) < hi for lo, hi in STOCK)})
        missed = [n for n in fns if n not in args.cover]
        print(f'stock functions reached: {len(fns) - len(missed)} of {len(fns)}; not reached: {" ".join(missed)}')
    sys.exit(1 if fails else 0)


if __name__ == '__main__':
    main()
