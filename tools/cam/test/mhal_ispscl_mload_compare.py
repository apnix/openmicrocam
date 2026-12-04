#!/usr/bin/env python3
"""Compare our ISPSCL and MLOAD blocks against stock mhal.ko under ARM32 emulation.

Usage: mhal_ispscl_mload_compare.py [--vendor KO] [--ours KO]
"""

import argparse
import struct
from pathlib import Path

from isp_world import ISP_ABI_H, STOCK_MLOAD_SIZE, STOCK_MLOAD_TABLES, probe_struct
from mhal_emu import MhalEmu, riu_va, s32
import os  # noqa: E402
import sys  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

ROOT = Path(__file__).resolve().parents[3]
VENDOR_KO = Path(hostconf.get('MICROCAM_SYSROOT')) / 'miservice/modules/4.9.227/mhal.ko'
OURS_KO = ROOT / 'kmods/microcam-mhal/mhal.ko'
FOPS = {'read': 'FOPS_READ', 'write': 'FOPS_WRITE', 'ioctl': 'FOPS_IOCTL', 'open': 'FOPS_OPEN', 'release': 'FOPS_RELEASE'}


def words(*vals):
    return struct.pack(f'<{len(vals)}I', *(v & 0xffffffff for v in vals))


def make_cfg(in_w, in_h, cx=0, cy=0, cw=0, ch=0, ow=0, oh=0, bayer=0, swap_yc=0, swap_uv=0):
    return struct.pack('<9IBBBB', in_w, in_h, cx, cy, cw, ch, ow, oh, bayer, swap_yc, swap_uv, 0, 0)


class BlockWorld(MhalEmu):
    def __init__(self, ko_path):
        self.isrcb_events = []
        self.writes = []
        self.direct_allocs = {}
        self.next_pa = 0x24000000
        self.custom_allocs = {}
        self.next_miu = 0x05000000
        self.mload_loads = []
        self.mload_sram = {}

        handlers = {
            'ISRCB_Proc': self._isrcb_proc,
            'CamOsIrqSetAffinityHint': lambda m, a: 0,
            'irq_set_affinity_hint': lambda m, a: 0,
            'sysfs_create_link': lambda m, a: 0,
            'CamSysfsCreateLink': lambda m, a: 0,
            'CamOsGetTimeOfDay': lambda m, a: 0,
            'CamOsDirectMemAlloc': self._direct_alloc,
            'CamOsDirectMemRelease': self._direct_free,
            'CamOsDirectMemPhysToMiu': lambda m, a: a[0] - 0x20000000,
            'arm_copy_from_user': self._copy_user,
            '_copy_from_user': self._copy_user,
            'sscanf': self._sscanf,
            'cdev_init': lambda m, a: (m.write(a[0] + 0x28, words(a[1])), 0)[1],
        }
        super().__init__(ko_path, extra_handlers=handlers)
        for addr in range(0x00800000, 0x00800000 + 0x20000, 0x2000):
            try:
                self.ko.write(addr + 8, words(0xbfffffff))
            except Exception:
                pass
        self.on_mmio_write_range(riu_va(0x1302, 0), riu_va(0x1350, 0), self._on_riu_write)
        self.on_mmio_read(riu_va(0x130d, 9), lambda *args: self.riu_wr16(0x130d, 9, 0))

    def _cdev_add(self, m, a):
        ptr, devt, count = a[:3]
        self.cdevs[devt] = (ptr, m.u32(ptr + 0x28), count)
        return 0

    def _isrcb_proc(self, m, a):
        self.isrcb_events.append(a[0])
        return 0

    def _copy_user(self, m, a):
        dst, src, n = a[:3]
        m.write(dst, m.read(src, n))
        return 0

    def _sscanf(self, m, a):
        text = m.cstr(a[0]).decode('latin1')
        parts = text.split()
        if not parts:
            return 0
        m.write(a[2], parts[0].encode() + b'\0')
        out_ptrs = [a[3], m.stack_arg(0), m.stack_arg(1), m.stack_arg(2)]
        cnt = 1
        for tok, ptr in zip(parts[1:], out_ptrs):
            try:
                m.write(ptr, struct.pack('<i', int(tok, 0)))
                cnt += 1
            except ValueError:
                break
        return cnt

    def _direct_alloc(self, m, a):
        _, size, va_out, pa_out = a
        miu_out = m.stack_arg(0)
        va = m.alloc(bytes(size), align=64)
        pa = self.next_pa
        self.next_pa = (pa + size + 0xfff) & ~0xfff
        miu = pa - 0x20000000
        self.direct_allocs[miu] = (va, size)
        m.write(va_out, words(va))
        m.write(pa_out, words(pa))
        if miu_out:
            m.write(miu_out, words(miu))
        return 0

    def _direct_free(self, m, a):
        va = a[0]
        for miu, (v, _) in list(self.direct_allocs.items()):
            if v == va:
                del self.direct_allocs[miu]
                break
        return 0

    def make_mem_ops(self):
        def h_alloc(m, a):
            owner, tag, size, out = a
            miu = self.next_miu
            self.next_miu = (miu + size + 0xfff) & ~0xfff
            va = m.alloc(bytes(size), align=64)
            self.custom_allocs[miu] = {'owner': owner, 'va': va, 'size': size, 'mapped': False}
            m.write(out, struct.pack('<Q', miu))
            return 0

        def h_free(m, a):
            addr = a[2] | (a[3] << 32)
            del self.custom_allocs[addr]
            return 0

        def h_map(m, a):
            addr = a[0] | (a[1] << 32)
            self.custom_allocs[addr]['mapped'] = True
            return self.custom_allocs[addr]['va']

        def h_unmap(m, a):
            for b in self.custom_allocs.values():
                if b['va'] == a[0]:
                    b['mapped'] = False
            return 0

        def h_flush(m, a):
            return 0

        ptrs = []
        for name, fn in (('alloc', h_alloc), ('free', h_free), ('map', h_map),
                         ('unmap', h_unmap), ('flush', h_flush)):
            self.ko.h['cmp_' + name] = fn
            ptrs.append(self.ko.add_stub('cmp_' + name))
        return self.ko.alloc(words(*ptrs))

    def _on_riu_write(self, _emu, addr, size, val):
        off = addr - riu_va(0, 0)
        bank = off >> 9
        reg = (off & 0x1ff) >> 2
        self.writes.append((bank, reg, val & 0xffff))
        if bank == 0x130d and reg == 9:
            if val & 1:
                sram = self.riu_rd16(0x130d, 0) & 0x1f
                width = 2 << (self.riu_rd16(0x130d, 0x0b) & 3)
                nbytes = (self.riu_rd16(0x130d, 1) + 1) * width
                miu = (self.riu_rd16(0x130d, 3) << 4) | (self.riu_rd16(0x130d, 4) << 20)
                self.mload_loads.append((sram, miu, nbytes))
            if val & 2:
                for sram, miu, nbytes in self.mload_loads:
                    data = self._read_dma(miu, nbytes)
                    self.mload_sram[sram] = data
                self.mload_loads.clear()

    def _read_dma(self, miu, nbytes):
        for base, (va, size) in self.direct_allocs.items():
            if base <= miu and miu + nbytes <= base + size:
                return self.ko.read(va + (miu - base), nbytes)
        for base, info in self.custom_allocs.items():
            if base <= miu and miu + nbytes <= base + info['size']:
                return self.ko.read(info['va'] + (miu - base), nbytes)
        raise AssertionError(f'DMA read out of bounds at {miu:#x}+{nbytes:#x}')

    def sysfs_show(self, name):
        dev, attr = next((d, a) for d, a in self.dev_files
                         if self.ko.cstr(self.ko.u32(a)).decode() == name)
        fn = self.ko.u32(attr + self.layout['DEVATTR_SHOW'])
        buf = self.ko.alloc(bytes(4096))
        n = s32(self.call(fn, [dev, attr, buf]))
        return self.ko.read(buf, n).decode('latin1')

    def sysfs_store(self, name, text):
        dev, attr = next((d, a) for d, a in self.dev_files
                         if self.ko.cstr(self.ko.u32(a)).decode() == name)
        fn = self.ko.u32(attr + self.layout['DEVATTR_STORE'])
        buf = self.ko.alloc(text.encode() + b'\0')
        return s32(self.call(fn, [dev, attr, buf, len(text)]))

    def fops_table(self, name):
        if name in self.misc_devs:
            return self.misc_devs[name]['fops']
        return next(iter(self.cdevs.values()))[1]

    def call_fop(self, name, op, *args):
        fn = self.ko.u32(self.fops_table(name) + self.layout[FOPS[op]])
        if not fn and op in ('open', 'release'):
            return 0  # the VFS treats a missing open or release as success
        return s32(self.call(fn, list(args)))

    def snapshot_banks(self):
        snap = {}
        for bank in (0x1302, 0x1303, 0x1309, 0x130d, 0x1342, 0x134c, 0x134d, 0x134e, 0x134f):
            snap[bank] = [self.riu_rd16(bank, r) for r in range(0x80)]
        return snap


def run_ispscl_suite(w):
    res = {}
    if 'ISRCB_EarlyInit' in w.ko.syms:
        w.call('ISRCB_EarlyInit', [])
        w.ko.h['isrcb_cb'] = lambda m, a: (w.isrcb_events.append(a[0]), 0)[1]
        cb_addr = w.ko.add_stub('isrcb_cb')
        for ev_id in (*range(4), *range(0x28, 0x34)):
            w.call('ISRCB_RegisterCallback', [ev_id, cb_addr, ev_id])
    res['driver_init'] = s32(w.call('IspScl_Driver_Init', []))
    drv = w.platform_drivers[-1]
    pdev = w.make_dt_pdev('sstar,ispscl')
    res['probe'] = s32(w.call(w.ko.u32(drv), [pdev]))
    w.call('IspScl_RegisterIsr', [0x71])
    res['init_banks'] = w.snapshot_banks()

    # H_DN & status across all 8 pipes + invalid pipe; 1303.41 holds both bits, the swap one has no status
    hdn = []
    for p in range(8):
        r1 = s32(w.call('DrvIspScl_Yuv2B_H_DN', [0, p, p & 1, (p >> 1) & 1]))
        st = s32(w.call('DrvIspScl_Yuv2B_H_DN_Status', [0, p]))
        hdn.append((r1, st, w.riu_rd16(0x1303, 0x41)))
    hdn.append((s32(w.call('DrvIspScl_Yuv2B_H_DN', [0, 8, 1, 0])),
                s32(w.call('DrvIspScl_Yuv2B_H_DN_Status', [0, 8]))))
    res['hdn'] = hdn

    # Running mode across realtime, frame mode, invalid pipe
    rmode = []
    for p in range(8):
        rmode.append(s32(w.call('DrvIspScl_Yuv2B_SetRunningMode', [0, p, p & 1])))
    rmode.append(s32(w.call('DrvIspScl_Yuv2B_SetRunningMode', [0, 8, 1])))
    res['rmode'] = rmode

    # YUV2B units 0..7: Config + Enable + Settle (even, odd width, all bayer orders, disable, zero width)
    y2b_rets = []
    for u in range(8):
        cfg = w.ko.alloc(make_cfg(1920 + (u & 1), 1080, bayer=u & 3, swap_yc=u & 1, swap_uv=(u >> 1) & 1))
        y2b_rets.append(s32(w.call('DrvIspScl_Yuv2B_Config', [0, u, cfg])))
        y2b_rets.append(s32(w.call('DrvIspScl_Yuv2B_Enable', [0, u, 1])))
    zero_cfg = w.ko.alloc(make_cfg(0, 0))
    y2b_rets.append(s32(w.call('DrvIspScl_Yuv2B_Config', [0, 0, zero_cfg])))
    y2b_rets.append(s32(w.call('DrvIspScl_Yuv2B_Enable', [0, 0, 0])))
    y2b_rets.append(s32(w.call('DrvIspScl_Yuv2B_Settle', [0, 1, w.ko.alloc(make_cfg(640, 480)), 0])))
    y2b_rets.append(s32(w.call('DrvIspScl_Yuv2B_Settle', [0, 16, zero_cfg, 1])))
    res['y2b_rets'] = y2b_rets

    # IspScl units 8..15: crop + H/V downscale + 1:1 bypass
    scl_rets = []
    for i, u in enumerate(range(8, 16)):
        cw = 1920 if (i & 1) else 1280
        ch = 1080 if (i & 2) else 720
        ow = 960 if (i & 1) else cw
        oh = 540 if (i & 2) else ch
        cfg = w.ko.alloc(make_cfg(1920, 1080, 16, 8, cw, ch, ow, oh, bayer=i & 3, swap_yc=i & 1))
        scl_rets.append(s32(w.call('DrvIspScl_Yuv2B_Settle', [0, u, cfg, 1])))
    scl_rets.append(s32(w.call('DrvIspScl_Yuv2B_Settle', [0, 15, zero_cfg, 0])))
    res['scl_rets'] = scl_rets

    # YUV pipe settle: enable, height > 0x1fff clamp, disable
    yp_rets = [
        s32(w.call('DrvIspScl_YuvPipe_Settle', [0, 1920, 1080, 1])),
        s32(w.call('DrvIspScl_YuvPipe_Settle', [0, 3840, 9000, 1])),
        s32(w.call('DrvIspScl_YuvPipe_Settle', [0, 0, 0, 0])),
    ]
    res['yp_rets'] = yp_rets
    res['post_cfg_banks'] = w.snapshot_banks()

    # IRQ dispatch across all 16 WDMA done bits and 4 FIFO full bits
    w.riu_wr16(0x1342, 3, 0xffff)
    w.riu_wr16(0x1342, 19, 0x000f)
    res['irq_ret'] = w.fire_irq(0x71)
    res['isrcb_events'] = list(w.isrcb_events)
    res['ispscl_ints'] = w.sysfs_show('ispscl_ints')
    res['ispscl_func'] = w.sysfs_show('ispscl_func')
    res['ispscl_func_store'] = w.sysfs_store('ispscl_func', '42')

    # fops + PM
    filp = w.ko.alloc(bytes(0x100))
    res['fops'] = [
        w.call_fop('ispscl', 'open', 0, filp),
        w.call_fop('ispscl', 'read', filp, 0, 16, 0),
        w.call_fop('ispscl', 'write', filp, w.ko.alloc(b'test 1 2 3 4\0'), 12, 0),
        w.call_fop('ispscl', 'ioctl', filp, 0x4c01, 0),
        w.call_fop('ispscl', 'ioctl', filp, 0x4d01, 0),
        w.call_fop('ispscl', 'release', 0, filp),
    ]
    res['pm'] = [
        s32(w.call(w.ko.u32(drv + w.layout['PDRV_SUSPEND']), [pdev, 0])),
        s32(w.call(w.ko.u32(drv + w.layout['PDRV_RESUME']), [pdev])),
    ]
    return res


def mload_tables(stock):
    """{table: (offset, size)} of the module's MLOAD buffer, 'size' the whole one: stock's, or ours from isp_abi.h."""
    if stock:
        return {'size': (0, STOCK_MLOAD_SIZE), **STOCK_MLOAD_TABLES}
    return probe_struct(ISP_ABI_H, 'iq_mload_tables', STOCK_MLOAD_TABLES)


def mload_shadow(layout, tables, dirty):
    """An IQ image of the MLOAD buffer in the module's layout: the given tables' bytes, then the dirty bytes."""
    size = layout['size'][1]
    image = bytearray(size + 14)
    for name, data in tables.items():
        image[layout[name][0]:layout[name][0] + len(data)] = data
    for i in dirty:
        image[size + i] = 1
    return bytes(image)


def run_mload_suite(w, stock):
    layout = mload_tables(stock)
    res = {}
    res['mload_init'] = s32(w.call('mload_init', []))
    res['wdr_size'] = w.call('IspMLoadGetWdrSize', [])
    res['max_shd'] = w.call('IspMLoadGetMaxShdId', [])
    res['sizes'] = [w.call('IspMLoadGetSize', [i]) for i in range(20)]
    res['convert_ids'] = [s32(w.call('IspMLoadConvertIDs', [i])) for i in range(16)]
    place = {at: name for name, (at, _) in layout.items() if name != 'size'}
    res['convert_addr'] = [place.get(w.call('IspMLoadConvertBuffAddr', [i, 0x10000]) - 0x10000) for i in range(20)]
    res['convert_addr_null'] = w.call('IspMLoadConvertBuffAddr', [2, 0])

    # SetMemAllocator: reject NULL, accept valid, reject duplicate
    ops = w.make_mem_ops()
    res['set_alloc'] = [
        s32(w.call('IspMLoadSetMemAllocator', [0])),
        s32(w.call('IspMLoadSetMemAllocator', [ops])),
        s32(w.call('IspMLoadSetMemAllocator', [ops])),
    ]

    h = w.call('IspMLoadInit', [0x55])
    slots = [s32(w.call('IspMLoadNextFrame', [h])) for _ in range(9)]
    # Free 3 slots: 2 kept as available, 3rd freed; then allocate again (reuses available)
    frees = [s32(w.call('IspMLoadFreeFrame', [h, i])) for i in (0, 1, 2)]
    reuse = s32(w.call('IspMLoadNextFrame', [h]))
    res['pool'] = (slots, frees, reuse)

    # TableSet + TableGet + Apply (direct CPU writes)
    t3 = bytes((i * 7 + 3) & 0xff for i in range(0x800))
    t12 = bytes((i * 13 + 5) & 0xff for i in range(0x40))
    res['table_set'] = [
        s32(w.call('IspMLoadTableSet', [h, 3, w.ko.alloc(t3)])),
        s32(w.call('IspMLoadTableSet', [h, 12, w.ko.alloc(t12)])),
        s32(w.call('IspMLoadTableSet', [h, 5, w.ko.alloc(t12)])),
    ]
    va3 = w.call('IspMLoadTableGet', [h, 3])
    res['table_get_match'] = (w.ko.read(va3, 0x800) == t3)
    res['table_get_bad'] = w.call('IspMLoadTableGet', [h, 5])
    res['apply'] = s32(w.call('IspMLoadApply', [h]))
    res['scl_apply'] = s32(w.call('SclMLoadApply', [h]))
    res['sram_after_apply'] = {k: v.hex() for k, v in sorted(w.mload_sram.items())}

    # CombieSet with selective dirty tables (shadow 0/1 skipped in HW apply, 6 & 13 loaded)
    shd = mload_shadow(layout, {'wdr_nonlinear': bytes((0xa0 + i) & 0xff for i in range(0x44)),   # 6 -> sram 9
                                'gamma_rgb': bytes((i ^ 0x5a) & 0xff for i in range(0x800))}, (0, 6, 13))  # -> 17
    shd_addr = w.ko.alloc(shd)
    w.mload_sram.clear()
    res['combie_01'] = s32(w.call('IspMloadCombieSet', [h, shd_addr, 0, 0x01]))
    res['sram_after_combie'] = {k: v.hex() for k, v in sorted(w.mload_sram.items())}
    res['dirty_after_combie'] = list(w.ko.read(shd_addr + layout['size'][1], 14))

    # CombieSet with bNoWait (0x41) + force-all (0x81)
    w.mload_sram.clear()
    res['combie_c1'] = s32(w.call('IspMloadCombieSet', [h, shd_addr, 0, 0xc1]))
    res['combie_c1_srams'] = sorted(w.mload_sram.keys())
    res['combie_c1_nowait_bit'] = (w.riu_rd16(0x130d, 0x0b) >> 12) & 1

    # Writer adapter test via ChangeCmdqIF + MloadRegW
    adapter_calls = []
    def h_wm(m, a):
        adapter_calls.append(a[:4])
        return 0
    w.ko.h['cmp_wm'] = h_wm
    writer = w.ko.alloc(words(0, w.ko.add_stub('cmp_wm'), 0, 0, 0))
    old_w = w.call('IspMLoadChangeCmdqIF', [h, writer])
    w.call('MloadRegW', [writer, 0x130d, 0x0b, 0x0200, 0x0200])
    cur_w = w.call('IspMLoadChangeCmdqIF', [h, old_w])
    res['writer_swap'] = (old_w == 0, cur_w == writer, len(adapter_calls),
                          adapter_calls[0][1:] if adapter_calls else None)

    # Sysfs combie read side effect: 1st read captures records and disables logging
    combie1 = w.sysfs_show('combie')
    res['combie_has_work'] = combie1.splitlines()[1] if len(combie1.splitlines()) > 1 else ''
    # Do another CombieSet: Work index must NOT advance after combie was read!
    w.call('IspMloadCombieSet', [h, w.ko.alloc(mload_shadow(layout, {}, (6,))), 0, 0x01])
    combie2 = w.sysfs_show('combie')
    res['combie_stopped_after_read'] = (
        combie2.splitlines()[1] == res['combie_has_work']
        if len(combie2.splitlines()) > 1 else False
    )

    # /dev/mload fops + isp_read -> sysfs sram
    filp = w.ko.alloc(bytes(0x100))
    w.riu_wr16(0x130d, 6, 0x1122)
    w.riu_wr16(0x130d, 7, 0x3344)
    w.riu_wr16(0x130d, 8, 0x5566)
    res['mload_fops'] = [
        w.call_fop('mload', 'open', 0, filp),
        w.call_fop('mload', 'read', filp, 0, 16, 0),
        w.call_fop('mload', 'ioctl', filp, 0, 0),
        w.call_fop('mload', 'write', filp, w.ko.alloc(b'isp_read 4 2 6\0'), 14, 0),
        w.call_fop('mload', 'write', filp, w.ko.alloc(b'mload_isp_domain 0\0'), 18, 0),
    ]
    res['apply_domain_off'] = s32(w.call('IspMLoadApply', [h]))
    w.call_fop('mload', 'write', filp, w.ko.alloc(b'mload_isp_domain 1\0'), 18, 0)
    res['sram_sysfs'] = w.sysfs_show('sram').encode('latin1').hex()
    w.call_fop('mload', 'release', 0, filp)

    # Free all + DeInit
    res['free_all'] = s32(w.call('IspMLoadFreeFrame', [h, 8]))
    w.call('IspMLoadDeInit', [h])
    res['info_after_deinit'] = w.sysfs_show('info')
    return res


def compare_dict(label, a, b):
    checks = 0
    for k in a:
        checks += 1
        if a[k] != b[k]:
            raise AssertionError(f'{label}.{k} mismatch:\n  stock: {a[k]!r}\n  ours:  {b[k]!r}')
    return checks


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--vendor', type=Path, default=VENDOR_KO)
    p.add_argument('--ours', type=Path, default=OURS_KO, help='our full mhal.ko')
    args = p.parse_args()

    s_scl = run_ispscl_suite(BlockWorld(args.vendor))
    o_scl = run_ispscl_suite(BlockWorld(args.ours))
    n1 = compare_dict('ispscl', s_scl, o_scl)

    s_ml = run_mload_suite(BlockWorld(args.vendor), True)
    o_ml = run_mload_suite(BlockWorld(args.ours), False)
    n2 = compare_dict('mload', s_ml, o_ml)

    print(f'ISPSCL+MLOAD compare PASS: ISPSCL {n1} + MLOAD {n2} check groups identical to stock')


if __name__ == '__main__':
    main()
