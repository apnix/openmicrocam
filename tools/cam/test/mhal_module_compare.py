#!/usr/bin/env python3
"""Our full mhal.ko against the vendor's as a kernel module: what another module and the kernel see of it.

Static, from the two ELF files:
- exports: the same 988 names as the vendor's, __ksymtab in name order (the kernel looks an import up by bisection),
  each entry the definition of the same name in our module;
- parameters: the 33 __param entries alike in name, permissions, ops and default (mhal_module_version's text is ours);
- .modinfo: name and vermagic alike;
- imports: every undefined symbol exported by the camera's kernel (the dump's kallsyms.txt).
Running, the same on both modules and compared, the module reached as the kernel and its consumers reach it:
- isp: the module's init through this_module (the starts and stops of the parts other than ISRCB, VIF, ISP, ISPSCL,
  ISPMID and MLOAD skipped by name), the three ISP platform drivers probed at their registration, the ISP parameters,
  every ISP sysfs show and store, PM suspend / resume, the fops no ISP scenario reaches, the exit through this_module
  and each driver's remove when it unregisters;
- consumers: the stock mi_isp.ko and our microcam_isp.ko resolve their imports through the live __ksymtab, create
  their device, take the ISP IRQ through the handler they registered and destroy it, their calls into the module in
  order;
- vif: VIF's start in the module's init, the stock mi_vif.ko's init / deinit and mi_isp.ko's sensor-switch mask through
  the live __ksymtab, WDMA done through ISPSCL's IRQ to VIF's listener (one pending across a stop / start), mi_isp's
  IRQ through the ISP ISR to VIF's FIFO-full callback, VIF's IRQ, /dev/vif and sysfs files run at their registered
  addresses, the YUV path into ISPSCL, VIF's stop (ours in the module's exit, decided; stock's by DrvVif_Deinit), the
  sensor driver's and SNR's timers on VIF;
- jpe: the codec platform driver drv_venc_init registers probes and removes a JPE device (on to jpe_probe) and a JPD
  node;
- disp: disp_world.py's scenarios per step, the return and every write, CMDQ call and IRQ request; each mdisp sysfs
  file shown, written "0" and shown again (clk and turndrv refuse it, decided).
The blocks' own behaviour is their tests' (mhal_<block>_compare.py --ours).

usage: mhal_module_compare.py [--vendor KO] [--ours KO] [--ksyms TXT] [--microcam-isp KO] [--part NAME ...] [-v]
  needs: uv run --with-requirements tools/cam/test/requirements.txt.  Exits 1 on any difference."""
import argparse
import os
import struct
import sys

from elftools.elf.elffile import ELFFile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from mhal_emu import elf_section_bounds, read_elf_exports, read_elf_params  # noqa: E402
from mhal_hdmitx_compare import global_syms, sha256, this_module_hooks  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.normpath(os.path.join(HERE, '../../..'))
SYSROOT = hostconf.get('MICROCAM_SYSROOT')
DEF_VENDOR = os.path.join(SYSROOT, 'miservice/modules/4.9.227/mhal.ko')
DEF_OURS = os.path.join(REPO, 'kmods/microcam-mhal/mhal.ko')
DEF_KSYMS = os.path.join(hostconf.get('MICROCAM_SYSROOT'), 'kallsyms.txt')
DEF_MICROCAM_ISP = os.path.join(REPO, 'kmods/microcam-isp/microcam_isp.ko')
MODULES = os.path.dirname(DEF_VENDOR)
# The parts' starts and stops, by the names both modules' load and unload call (stock's camdriver_init / camdriver_exit,
# mhal-core.md §3.2-§3.3; ours also stops VIF and MIPITX, mhal_ipu_compare.py's decided case; PNL's under stock's names
# and ours), ISRCB first, then each part's start followed by its stop.
PARTS = ('ISRCB_EarlyInit', 'mstar_csi_init', 'mstar_csi_exit', 'DrvVif_Init', 'DrvVif_Deinit',
         'mstar_sensorif_init_driver', 'mstar_sensorif_exit_driver', 'drv_venc_init', 'drv_venc_exit',
         'DRV_LDC_Init_KernelModule', 'DRV_LDC_DeInit_KernelModule', '_DrvSclVpeModuleInit', '_DrvSclVpeModuleDeInit',
         'Isp_Driver_Init', 'Isp_Driver_Exit', 'IspScl_Driver_Init', 'IspScl_Driver_Exit', 'IspMid_Driver_Init',
         'IspMid_Driver_Exit', 'mload_init', 'mload_cleanup', '_DrvGeModuleInit', 'DrvGeModuleExit', 'DrvJPDModuleInit',
         'DrvJPDModuleExit', '_DrvHdmitxModuleInit', '_DrvHdmitxModuleDeInit', '_DrvPnlModuleInit',
         '_DrvPnlModuleDeInit', 'pnl_module_init', 'pnl_module_exit', '_DrvDispModuleInit', '_DrvDispModuleDeInit',
         '_DrvMipiTxCsiModuleInit', 'mipitx_module_exit', 'RgnSysfsInit', 'RgnSysfsDeInit', 'DRV_DIVP_PROC_Init', 'DRV_DIVP_PROC_DeInit')
ISP_PARTS = ('ISRCB_EarlyInit', 'DrvVif_Init', 'Isp_Driver_Init', 'Isp_Driver_Exit', 'IspScl_Driver_Init',
             'IspScl_Driver_Exit', 'IspMid_Driver_Init', 'IspMid_Driver_Exit', 'mload_init', 'mload_cleanup')
VIF_PARTS = ('ISRCB_EarlyInit', 'DrvVif_Init', 'DrvVif_Deinit', 'IspScl_Driver_Init', 'IspScl_Driver_Exit')
ISP_PLATFORM = {'isp': ('isp', 'isp'), 'sstar-ispscl': ('ispscl', 'sstar,ispscl'),  # driver -> the world's name, DT
                'sstar-ispmid': ('ispmid', 'sstar,ispmid')}
PLATFORM_SLOTS = {'probe': 0, 'remove': 4, 'shutdown': 8, 'suspend': 12, 'resume': 16}
ISP_PARAMS = ('drv_isp_module.g_s32PreSetClkIdx', 'drv_isp_module.g_u32PreSetClkRate', 'libcamera_module.ispsclttl')
PARAM_SIZE = 20                         # struct kernel_param on 4.9 ARM: name, mod, ops, perm/level/flags, arg
# The ISP sysfs shows of ours that differ from the vendor's on purpose: the check ours passes instead of equality.
DECIDED_SHOWS = {
    'combie': (lambda mine, stock: len(mine) <= 4096 and stock.startswith(mine) and len(stock) > 4096,
               'the vendor\'s overruns the one-page sysfs buffer (isp-2 «combie»); ours stops at the page'),
    'isp_reset': (lambda mine, stock: mine == 'isp_reset flags: 1 all, 2 channel 1, 4 3DNR, 8 rotation\n',
                  'the help text written again'),
}


def ksymtab_names(path):
    """The export names in __ksymtab order."""
    with open(path, 'rb') as f:
        e = ELFFile(f)
        strs = e.get_section_by_name('__ksymtab_strings').data()
        rel = e.get_section_by_name('.rel__ksymtab')
        syms = list(e.get_section_by_name('.symtab').iter_symbols())
        data = e.get_section_by_name('__ksymtab').data()
        names = []
        for r in sorted(rel.iter_relocations(), key=lambda r: r['r_offset']):
            if r['r_offset'] % 8 == 4:
                s = syms[r['r_info_sym']]['st_value'] + int.from_bytes(data[r['r_offset']:r['r_offset'] + 4], 'little')
                names.append(strs[s:strs.index(0, s)].decode())
        return names


def definitions(path):
    """{global name: (section, offset)} of the symbols the module defines."""
    with open(path, 'rb') as f:
        e = ELFFile(f)
        out = {}
        for s in e.get_section_by_name('.symtab').iter_symbols():
            if s['st_info']['bind'] == 'STB_GLOBAL' and isinstance(s['st_shndx'], int) and s.name:
                out[s.name] = (e.get_section(s['st_shndx']).name, s['st_value'] & ~1)
        return out


def undefined(path):
    with open(path, 'rb') as f:
        return {s.name for s in ELFFile(f).get_section_by_name('.symtab').iter_symbols()
                if s['st_shndx'] == 'SHN_UNDEF' and s.name}


def modinfo(path):
    with open(path, 'rb') as f:
        raw = ELFFile(f).get_section_by_name('.modinfo').data()
    return dict(x.decode().split('=', 1) for x in raw.split(b'\0') if b'=' in x)


class Checks:
    def __init__(self, verbose):
        self.ok, self.bad, self.verbose = 0, 0, verbose

    def eq(self, what, ours, stock):
        good = ours == stock
        self.ok += good
        self.bad += not good
        if not good or self.verbose:
            diff = '' if good else f'\n  ours  = {ours!r}\n  stock = {stock!r}'
            print(f'{"PASS" if good else "FAIL"} {what}{diff}', flush=True)
        return good


def static(c, a):
    v_names, o_names = ksymtab_names(a.vendor), ksymtab_names(a.ours)
    c.eq(f'export names ({len(v_names)})', sorted(set(o_names) ^ set(v_names)), [])
    c.eq('__ksymtab in name order', [n for n, m in zip(o_names, o_names[1:]) if n > m], [])
    o_exp, o_def = read_elf_exports(a.ours), definitions(a.ours)
    c.eq('each export entry is the definition of its name',
         sorted(n for n, t in o_exp.items() if o_def.get(n) != t), [])
    v_par, o_par = read_elf_params(a.vendor), read_elf_params(a.ours)
    for p in (v_par, o_par):
        p.get('mhal_module_version', {}).pop('default', None)
    c.eq(f'parameters ({len(v_par)}): name, permissions, ops, default',
         {k: o_par.get(k) for k in set(v_par) | set(o_par) if o_par.get(k) != v_par.get(k)},
         {k: v_par.get(k) for k in set(v_par) | set(o_par) if o_par.get(k) != v_par.get(k)})
    v_mi, o_mi = modinfo(a.vendor), modinfo(a.ours)
    c.eq('.modinfo name and vermagic', (o_mi.get('name'), o_mi.get('vermagic')),
         (v_mi.get('name'), v_mi.get('vermagic')))
    with open(a.ksyms) as f:
        ksyms = {ln.split()[-1] for ln in f if ln.strip()}
    und = undefined(a.ours)
    c.eq(f'imports ({len(und)}) the kernel exports', sorted(und - ksyms), [])


def s32(x):
    return x - (1 << 32) if x & 0x80000000 else x


def live_table(w):
    """name -> value of the module's __ksymtab as loaded."""
    ko = w.ko
    base, end, _ = elf_section_bounds(w.ko_path)['__ksymtab']
    return {ko.cstr(name).decode('latin1'): value
            for value, name in (struct.unpack('<II', ko.read(at, 8)) for at in range(base, end, 8))}


def isp_world(path, *, kernel_probe=False):
    """The ISP world on a whole module as the kernel loads it: with kernel_probe a platform driver's device is probed at
    its registration and removed when it unregisters; the starts and stops of the parts other than ISP_PARTS return 0
    at once."""
    from unicorn import UC_HOOK_CODE
    from unicorn.arm_const import UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R0
    import isp_world as iw
    from koload import STACK, STACK_SZ

    w = iw.IspWorld(path, iw.IQ_FILE.read_bytes())
    w.probed, w.removed = {}, {}

    def nested(fn, args):
        """A call from inside a running one (unicorn nests emu_start): the caller's registers and stack kept."""
        ctx, stack = w.u.context_save(), w.ko.read(STACK, STACK_SZ)
        try:
            return w.call(fn, args, limit=5_000_000)
        finally:
            w.ko.write(STACK, stack)
            w.u.context_restore(ctx)

    def registered(fn):
        def register(m, a):
            result = fn(m, a)
            name, compatible = ISP_PLATFORM.get(m.cstr(m.u32(a[0] + 20)).decode(), (None, None))
            if kernel_probe and name and name not in w.platform:
                pdev = w.make_dt_pdev(compatible)
                w.platform[name] = a[0], pdev
                w.probed[name] = nested(m.u32(a[0]), [pdev])
            return result
        return register

    def unregistered(fn):
        def unregister(m, a):
            name = ISP_PLATFORM.get(m.cstr(m.u32(a[0] + 20)).decode(), (None,))[0]
            if kernel_probe and name in w.platform:
                _, pdev = w.platform.pop(name)
                w.removed[name] = nested(m.u32(a[0] + PLATFORM_SLOTS['remove']), [pdev])
            return fn(m, a)
        return unregister

    for name in ('__platform_driver_register', 'CamPlatformDriverRegister'):
        w.ko.h[name] = registered(w.ko.h[name])
    for name in ('platform_driver_unregister', 'CamPlatformDriverUnregister'):
        w.ko.h[name] = unregistered(w.ko.h[name])
    w.ko.h.setdefault('find_symbol', lambda m, a: 0)          # the looked-up parts: skipped
    w.ko.h.setdefault('kallsyms_lookup_name', lambda m, a: 0)

    def ret0(u, x, n, d):
        u.reg_write(UC_ARM_REG_R0, 0)
        u.reg_write(UC_ARM_REG_PC, u.reg_read(UC_ARM_REG_LR))
    for name in set(PARTS) - set(ISP_PARTS):
        if name in w.ko.syms:
            w.u.hook_add(UC_HOOK_CODE, ret0, begin=w.ko.syms[name] & ~1, end=w.ko.syms[name] & ~1)
    return w


def params_in_memory(w):
    ko = w.ko
    base, end, _ = elf_section_bounds(w.ko_path)['__param']
    out = {}
    for at in range(base, end, PARAM_SIZE):
        name, _, _, _, arg = struct.unpack('<IIIII', ko.read(at, PARAM_SIZE))
        out[ko.cstr(name).decode('latin1')] = arg
    return out


def isp_frame(c, a):
    """The module's init and exit through this_module, the ISP drivers' probes and removes, their kernel tables."""
    import isp_world as iw
    recs = {}
    for side, path in (('ours', a.ours), ('stock', a.vendor)):
        w = isp_world(path, kernel_probe=True)
        hooks = {s: off for off, s in this_module_hooks(path).items()}
        base = elf_section_bounds(path)['.gnu.linkonce.this_module'][0]
        args = params_in_memory(w)
        w.ko.write(args['libcamera_module.ispsclttl'], iw.words(7))
        rec = {'init': w.call(w.ko.u32(base + hooks['init_module']))}
        rec['probed'] = dict(w.probed)
        w.call('IspScl_RegisterIsr', [0x71])
        rec['MHalVpeIspInit'] = w.call('MHalVpeIspInit')
        rec['parameters'] = {n: w.ko.u32(args[n]) for n in ISP_PARAMS}
        rec['sysfs'] = {}
        for _, attr in w.dev_files:
            name = w.ko.cstr(w.ko.u32(attr)).decode()
            if w.ko.u32(attr + 8) and not name.startswith('vif'):
                rec['sysfs'][name] = w.sysfs(name)
        for name, (drv, pdev) in w.platform.items():
            for kind in ('suspend', 'resume'):
                fn = w.ko.u32(drv + PLATFORM_SLOTS[kind])
                rec[f'{kind} {name}'] = fn and w.call(fn, [pdev, 0], limit=5_000_000)
        rec['fops'] = {}                # the slots no ISP scenario reaches: an empty read / write, poll, ioctl 0
        for dev in sorted(set(w.misc_devs) - {'vif'}) + ['mload']:
            table, file, buf = w.fops_table(dev), w.ko.alloc(bytes(0x100)), w.ko.alloc(bytes(64))
            rec['fops'][f'{dev} open'] = w.fops(dev, 'open', w.ko.alloc(bytes(0x40)), file)
            for op, fargs in (('read', (file, buf, 0, buf)), ('write', (file, buf, 0, buf)), ('poll', (file, 0)),
                              ('ioctl', (file, 0, 0))):
                if w.ko.u32(table + w.layout[iw.FOPS[op]]):
                    rec['fops'][f'{dev} {op}'] = iw.s32(w.fops(dev, op, *fargs))
            rec['fops'][f'{dev} release'] = w.fops(dev, 'release', 0, file)
        rec['stores'] = {}
        for _, attr in w.dev_files:
            name = w.ko.cstr(w.ko.u32(attr)).decode()
            # isp_reset's store waits for the ISP's idle, which runs the reset only with a realtime channel open (the
            # world's realtime scenario); here ISPSCL's fence 6 reads as frame mode
            if w.ko.u32(attr + 12) and not name.startswith('vif') and name != 'isp_reset':
                rec['stores'][name] = w.sysfs(name, '0')
        rec['MHalVpeIspDeInit'] = w.call('MHalVpeIspDeInit')
        w.call(w.ko.u32(base + hooks['cleanup_module']))
        rec['removed'] = dict(w.removed)
        rec['ISP misc devices left'] = sorted(set(w.misc_devs) - {'vif'})
        recs[side] = rec
    mine, stock = recs['ours'], recs['stock']
    c.eq('isp: the three ISP platform drivers probed at their registration and removed at the exit',
         (sorted(stock['probed']), sorted(stock['removed'])), (['isp', 'ispmid', 'ispscl'],) * 2)
    for key in stock:
        if key in ('fops', 'stores', 'sysfs'):
            for k in sorted(set(stock[key]) | set(mine[key])):
                if key == 'sysfs' and k in DECIDED_SHOWS:
                    test, why = DECIDED_SHOWS[k]
                    c.eq(f'isp: sysfs {k} show: {why}', test(mine[key][k], stock[key][k]), True)
                else:
                    c.eq(f'isp: {key} {k}', mine[key].get(k), stock[key].get(k))
        else:
            c.eq(f'isp: {key}', mine[key], stock[key])


def isp_consumers(c, a):
    """The stock mi_isp.ko and our microcam_isp.ko beside the module: create, the IRQ, destroy."""
    from unicorn import UC_HOOK_CODE
    from unicorn.arm_const import UC_ARM_REG_LR
    import isp_world as iw
    from koload import Ko
    for label, path, create, destroy in (
            ('mi_isp', os.path.join(MODULES, 'mi_isp.ko'), ('MI_ISP_IMPL_CreateDevice', [0, None]),
             ('MI_ISP_IMPL_DestoryDevice', [0])),
            ('microcam_isp', a.microcam_isp, ('dev_create', [0, 1]), ('dev_destroy', [0]))):
        runs = {}
        for side, ko in (('ours', a.ours), ('stock', a.vendor)):
            w = isp_world(ko)
            live = live_table(w)
            list(iw.bringup(w))
            entered = []
            for name in live:
                if name.startswith(('MHalVpe', 'MHalIsp')):
                    w.u.hook_add(UC_HOOK_CODE, lambda u, x, n, d, name=name: entered.append(
                        (name, u.reg_read(UC_ARM_REG_LR) & ~1)), begin=live[name] & ~1, end=live[name] & ~1)
            handle, platform = w.ko.alloc(bytes(0x400)), w.ko.alloc(b'Mercury6\0')
            consumer = Ko(path, w.ko.h, host=w.ko, image_base=0x00900000, externals=live)
            for name in set(consumer.imports.values()) - set(w.ko.h):
                w.ko.h[name] = (lambda m, a_: handle) if name in ('mi_sys_RegisterDev', 'proc_mkdir',
                                                                  'MI_COMMON_RealGetSelfDir') else \
                    (lambda m, a_: platform) if name == 'Chip_Get_Platform_Name' else (lambda m, a_: 0)
            lo, hi = 0x00900000, consumer.stubs
            rec = {'mhal imports bound to their live entries':
                   sorted(n for n in consumer.bindings if n in live and consumer.bindings[n] != live[n])}
            fn, args = create
            rec['create'] = w.call(consumer.syms[fn], [x if x is not None else w.ko.alloc(iw.words(1)) for x in args])
            irq = next((line for line in w.irq_lines.values() if any(lo <= i['handler'] & ~1 < hi for i in line)), None)
            rec['IRQ handler registered'] = irq is not None
            w.riu_wr16(iw.ISP, 0x2b, 0)
            w.irq_depth += 1
            try:
                for info in irq or ():
                    if lo <= info['handler'] & ~1 < hi:
                        w.call(info['handler'], [0, info['dev_id']])
            finally:
                w.irq_depth -= 1
            fn, args = destroy
            rec['destroy'] = w.call(consumer.syms[fn], args)
            rec['calls into the module, in order'] = [n for n, lr in entered if lo <= lr < hi]
            runs[side] = rec
        for key in runs['stock']:
            c.eq(f'{label}: {key}', runs['ours'][key], runs['stock'][key])
        c.eq(f'{label}: the IRQ taken, the calls into the module',
             (runs['stock']['IRQ handler registered'], [n for n in runs['stock']['calls into the module, in order']
                                                        if n != 'MHalVpeIspClearIrq']),
             (True, ['MHalVpeIspInit', 'MHalVpeIspGetIrqNum', 'MHalVpeIspEnableIrq', 'MHalVpeIspCheckIrq',
                     'MHalVpeIspEnableIrq', 'MHalVpeIspDeInit']))


def vif_world(path):
    """The VIF world on a whole module: the starts and stops of the parts other than ISRCB, VIF and ISPSCL return 0 at
    once, find_symbol answers from the live __ksymtab, and entries are counted with their callers."""
    from collections import Counter
    from unicorn import UC_HOOK_CODE
    from unicorn.arm_const import UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R0
    from isp_world import own_names
    from mhal_vif_core_compare import CoreWorld

    class VifModule(CoreWorld):
        def __init__(self):
            super().__init__(path, vendor=True, replay_ispscl=False)   # a whole module: kernel imports only
            own_names(self.ko)
            self.ko_path = path
            self.bounds = elf_section_bounds(path)
            self.entries, self.callers = Counter(), {}
            for name in set(PARTS) - set(VIF_PARTS):
                address = self.ko.syms.get(name)
                if address:
                    self.u.hook_add(UC_HOOK_CODE, self._ret0, begin=address & ~1, end=address & ~1)
            self.ko.h['find_symbol'] = self._find_symbol
            for name, fn in (('synchronize_sched', lambda m, a: 0), ('irq_dispose_mapping', lambda m, a: 0),
                             ('skip_spaces', lambda m, a: a[0] + len(m.cstr(a[0])) - len(m.cstr(a[0]).lstrip()))):
                self.ko.h.setdefault(name, fn)              # the kernel calls ours makes and the vendor's does not

        @staticmethod
        def _ret0(u, _address, _size, _):
            u.reg_write(UC_ARM_REG_R0, 0)
            u.reg_write(UC_ARM_REG_PC, u.reg_read(UC_ARM_REG_LR))

        def _find_symbol(self, m, a):
            name = m.cstr(a[0]).decode()
            base, end, _ = self.bounds['__ksymtab']
            return next((at for at in range(base, end, 8) if m.cstr(m.u32(at + 4)).decode() == name), 0)

        def raise_wdma_done(self, dma):
            """As the hardware: the WDMA-done bit in ISPSCL's status, then ISPSCL's IRQ."""
            self.riu_wr16(0x1342, 3, self.riu_rd16(0x1342, 3) | 1 << dma)
            return self.fire_irq(0x71)

        def watch(self, name, address):
            def observe(u, pc, _size, _):
                self.entries[pc] += 1
                self.callers.setdefault(name, set()).add(u.reg_read(UC_ARM_REG_LR) & ~1)
            self.u.hook_add(UC_HOOK_CODE, observe, begin=address & ~1, end=address & ~1)

        def module_entry(self, name):
            base = self.bounds['.gnu.linkonce.this_module'][0]
            offset, = (off for off, symbol in this_module_hooks(path).items() if symbol == name)
            return self.call(self.ko.u32(base + offset))

    return VifModule()


def vif_exports(stock):
    """The vendor's VIF exports: those inside its VIF code (VifIspSysGetRegBase .. HalVif_OTP_VENC_Fps_Capability)."""
    g, bounds = global_syms(stock), elf_section_bounds(stock)
    last, size = g['HalVif_OTP_VENC_Fps_Capability']
    lo, hi = g['VifIspSysGetRegBase'][0] & ~1, (last & ~1) + size
    return {n for n, (sec, off) in read_elf_exports(stock).items() if lo <= (bounds[sec][0] + off) & ~1 < hi}


def vif_consumers(c, side, w, exports):
    """The stock mi_vif.ko's init / deinit and mi_isp.ko's sensor-switch mask through the live __ksymtab."""
    from unicorn import UC_HOOK_CODE
    from unicorn.arm_const import UC_ARM_REG_PC
    from koload import Ko, RET
    vif = Ko(os.path.join(MODULES, 'mi_vif.ko'), w.ko.h, host=w.ko, image_base=0x00800000, externals=w.export_entries)
    isp = Ko(os.path.join(MODULES, 'mi_isp.ko'), w.ko.h, host=w.ko, image_base=0x00900000,
             externals=w.export_entries)
    for name in exports:
        w.watch(name, w.export_entries[name])
    c.eq(f'vif {side}: mi_vif\'s VIF imports bound to the live entries',
         (len(vif.bindings.keys() & exports), sorted(n for n in vif.bindings.keys() & exports
                                                     if vif.bindings[n] != w.export_entries[n])), (22, []))
    c.eq(f'vif {side}: mi_isp\'s VIF imports', isp.bindings.keys() & exports, {'MHal_VIF_InputMask'})
    platform = w.ko.alloc(b'Mercury6\0')
    w.ko.h.update({
        'Chip_Get_Platform_Name': lambda m, a: platform,
        'MI_COMMON_Print': lambda m, a: 0,
        'mi_sys_RecodeTimeStamp': lambda m, a: 0,
        'MI_SYS_LOG_IMPL_PrintLog': lambda m, a: 0,
        'strncasecmp': lambda m, a: int(m.cstr(a[0])[:a[2]].lower() != m.cstr(a[1])[:a[2]].lower()),
    })
    for caller, export in (('MI_VIF_IMPL_Init', 'MHal_VIF_Init'), ('MI_VIF_IMPL_DeInit', 'MHal_VIF_Deinit')):
        c.eq(f'vif {side}: {caller}, through the live {export}',
             (w.call(vif.syms[caller]), any(0x00800000 <= x < vif.stubs for x in w.callers.get(export, ()))), (0, True))
    # the two calls of mi_isp's sensor switch, with their channel and mask (offsets in the stock mi_isp.ko)
    switch = isp.syms['_MI_ISP_IMPL_CheckOutputTaskStatus'] & ~1
    for offset, mask in ((0xb3e, 1), (0xb5a, 0)):
        after = switch + offset + 4
        hook = w.u.hook_add(UC_HOOK_CODE, lambda u, *_: u.reg_write(UC_ARM_REG_PC, RET | 1), begin=after, end=after)
        try:
            got = w.call(switch + offset, [0, mask])
        finally:
            w.u.hook_del(hook)
        c.eq(f'vif {side}: mi_isp\'s sensor switch, mask {mask}, through the live MHal_VIF_InputMask',
             (got, after in w.callers['MHal_VIF_InputMask']), (0, True))
    return isp


def vif_wdma(c, side, w):
    """WDMA done through ISPSCL's IRQ and ISRCB to VIF's listener, a completion pending across a stop / start."""
    from vif_world import FRAME_US, WDMA_DONE, frame, port_config, setup
    list(setup(w, dma=True, pipe=1))
    w.call('IspScl_RegisterIsr', [0x71])
    c.eq(f'vif {side}: open the VIF input', w.call('MHal_VIF_InputMask', [0, 0]), 0)
    callback, = w.isrcb_targets[WDMA_DONE[1]]
    w.watch('WDMA1 done', callback)
    got = []
    for i in range(2):
        got.append(w.call('MHal_VIF_QueueFrameBuffer', [0, 0, w.ko.alloc(frame(0x200000 + i * 0x100000, i))]))
        w.irq(0, 2)
    w.fence_switch(1)
    w.irq(0, 1, FRAME_US)
    got += [w.complete(1), w.entries[callback & ~1], w.riu_rd16(0x1342, 3)]
    w.fence_switch(1)
    w.riu_wr16(0x1342, 3, 1 << 1)       # an old completion pending at the stop
    port_config(w, 1, 0, 0, True, 640, 480)
    port_config(w, 1, 0, 1, True, 640, 480)
    for i in range(2):
        got.append(w.call('MHal_VIF_QueueFrameBuffer', [0, 0, w.ko.alloc(frame(0x400000 + i * 0x100000, i))]))
        w.irq(0, 2)
    w.irq(0, 1, FRAME_US)
    got += [w.riu_rd16(0x1342, 3), w.complete(1), w.entries[callback & ~1], w.riu_rd16(0x1342, 3)]
    w.fire_irq(0x71)
    got.append(w.entries[callback & ~1])
    port_config(w, 1, 0, 0, True, 640, 480)
    c.eq(f'vif {side}: queue, WDMA done through ISPSCL\'s IRQ, acknowledge; the pending one after the new arm',
         got, [0, 0, 0x200000, 1, 0, 0, 0, 1 << 1, 0x300000, 2, 0, 2])


def vif_isp_irq(c, side, w, mi_isp):
    """mi_isp's IRQ handler -> the module's ISP ISR -> VIF's FIFO-full callback."""
    from vif_world import words
    fifo, = w.isrcb_targets[0x38]
    w.watch('FIFO0 full', fifo)
    before = w.entries[fifo & ~1]
    w.call('DrvIsp_Open')
    # FIFO0 full is ISP group 1 bit 6, dispatched while the word at gtIspFrameIntervalInfo +0x700 is set (isp-1-hal.md)
    w.ko.write(w.ko.syms['gtIspFrameIntervalInfo'] + 0x700, struct.pack('<H', 1))
    context = w.ko.alloc(bytes(0x200))
    for offset in (0x118, 0x138):
        w.ko.write(context + offset, words(context + offset, context + offset))
    w.ko.write(context + 0x174, words(1))
    w.ko.h['mi_sys_GetCurPts'] = w._mi_pts
    w.ko.h['mi_sys_NotifyWakeupISREvent'] = lambda m, a: 0
    w.riu_wr16(0x1302, 0x2b, 1 << 6)
    w.call_in_irq(mi_isp.syms['_MI_ISP_IMPL_Isr'], [0, context])
    c.eq(f'vif {side}: mi_isp\'s IRQ -> ISP ISR -> VIF FIFO0-full callback, acknowledged',
         (w.entries[fifo & ~1] - before, w.riu_rd16(0x1302, 0x2b)), (1, 0))


def vif_devices(c, side, w):
    """VIF's kernel tables: the IRQ, /dev/vif's fops, the sysfs shows, each run at its registered address."""
    from vif_world import FOPS, VIF_IRQ
    fops = w.misc_devs['vif']['fops']
    registered = {'VIF IRQ': w.irqs[VIF_IRQ]['handler']}
    registered.update((f'/dev/vif {name}', w.ko.u32(fops + w.layout[field])) for name, field in FOPS.items())
    for _, attr in w.dev_files:
        name = w.ko.cstr(w.ko.u32(attr)).decode()
        if name.startswith('vif_'):
            registered[name] = w.ko.u32(attr + 8)
    c.eq(f'vif {side}: VIF\'s tables in the kernel', sorted(registered),
         sorted({'VIF IRQ', 'vif_ints', 'vif_info', *(f'/dev/vif {name}' for name in FOPS)}))
    for name, address in registered.items():
        w.watch(name, address)
    w.irq(0, 2)
    for name in ('vif_ints', 'vif_info'):
        w.sysfs(name)
    w.fops('open', 0, 0)
    w.fops('read', 0, 0, 0, 0)
    w.debug_write('pdbg 1 0')
    c.eq(f'vif {side}: /dev/vif ioctl', w.fops('ioctl', 0, 0x80605642, w.ko.alloc(bytes(96))), 0)
    w.fops('release', 0, 0)
    c.eq(f'vif {side}: VIF\'s tables not run at their registered address',
         sorted(n for n, x in registered.items() if not w.entries[x & ~1]), [])


def vif_yuv(c, side, w):
    """VIF's YUV path into ISPSCL: each of the YUV ISPSCL functions called."""
    from vif_world import ISPSCL, port_config, setup, words
    list(setup(w, dma=False, pipe=2, pixel=0))
    port_config(w, 2, 0, 0, False, 3840, 2160, 0)
    c.eq(f'vif {side}: select H_DN', w.call('MHal_VIF_PipeSetConfig', [0, 2, w.ko.alloc(words(1, 1))]), 0)
    port_config(w, 2, 0, 1, True, 3840, 2160, 0)
    port_config(w, 2, 0, 0, True, 3840, 2160, 0)
    c.eq(f'vif {side}: the YUV ISPSCL functions VIF did not call', sorted(set(ISPSCL) - {n for n, _ in w.ispscl_calls}),
         [])


def vif_sensor_edges(c, side, path, w):
    """The SNR timers and the sensor driver's callbacks on the module's VIF."""
    import mhal_snr_compare as snr
    from unicorn import UC_HOOK_CODE
    from unicorn.arm_const import UC_ARM_REG_LR, UC_ARM_REG_R0, UC_ARM_REG_R1
    from vif_world import words
    r = snr.Run('full' if side == 'ours' else 'vendor', path)
    entries = {}
    for name in ('DrvVif_SetDev2SNRPadMap', 'DrvVif_SetIOPad', 'DrvVif_InputMask', 'DrvVif_InputMaskFrameSync',
                 'DrvVif_TriggerMaskChange', 'DrvVif_Dev2ChnID', 'DrvVif_IntGet'):
        entries[name] = []
        r.w.u.hook_add(UC_HOOK_CODE, lambda u, pc, _s, name: entries[name].append(
            (u.reg_read(UC_ARM_REG_LR) & ~1, u.reg_read(UC_ARM_REG_R0), u.reg_read(UC_ARM_REG_R1))),
            begin=w.export_entries[name] & ~1, end=w.export_entries[name] & ~1, user_data=name)
    snr.register(r, 2, scripts={0: [(0, 0x1c, (2, 1, 4))]})
    got = {}
    r.step('plane mode', 'MHal_SNR_SetPlaneMode', [2, 0])
    got['plane mode'] = r.obs[-1][1]['ret']
    got['unmask channel 4'] = r.w.call('MHal_VIF_InputMask', [4, 0])
    r.step('sensor on', 'MHal_SNR_SensorEnable', [2])
    got['sensor on'] = r.obs[-1][1]['ret']
    api = r.table(0, 2, 0x44)
    got['the pad callback handed out is the live DrvVif_SetIOPad'] = r.w.ko.u32(api + 0x1c) == w.export_entries[
        'DrvVif_SetIOPad']
    got['the sensor driver calls it'] = any(snr.FAKE_BASE <= lr < snr.FAKE_BASE + snr.FAKE_SIZE
                                            for lr, _, _ in entries['DrvVif_SetIOPad'])
    r.advance('monitor timer', 1501)
    got['monitor timer: counter, device, output pointer'] = (
        [x[1] for x in entries['DrvVif_IntGet']], [x[1] for x in entries['DrvVif_Dev2ChnID']],
        all(x[2] for x in entries['DrvVif_Dev2ChnID']))
    before = len(entries['DrvVif_InputMask'])
    skip = r.w.ko.u32(api + 0x3c)
    r.step('skip frames request', skip, [2, 30000, 2])
    got['skip request'] = r.obs[-1][1]['ret']
    r.advance('skip timer elapsed', 100)
    got['skip timer masks and unmasks'] = [x[1:3] for x in entries['DrvVif_InputMask'][before:]]
    got['pad map changed by plane mode'] = bool(entries['DrvVif_SetDev2SNRPadMap'])
    got['map a frame-synchronized pair'] = r.w.call('MHal_VIF_SetVIFDev2SensorPadMux',
                                                    [1, r.w.ko.alloc(words(2, 1, 0, 2, 3))])
    r.step('skip synchronized frames', skip, [2, 30000, 2])
    got['synchronized skip request'] = r.obs[-1][1]['ret']
    r.advance('synchronized skip timer elapsed', 100)
    got['synchronized skip masks both'] = [x[1:3] for x in entries['DrvVif_InputMaskFrameSync']]
    got['one mask change per edge'] = [x[1] for x in entries['DrvVif_TriggerMaskChange']]
    return got


def vif(c, a):
    """VIF reached through the module: its start in the module's init, its consumers, the IRQ paths of ISPSCL and ISP
    into it, its kernel tables, the YUV path into ISPSCL, its stop, the sensor driver's and SNR's timers on it."""
    from vif_world import VIF_IRQ
    import mhal_snr_compare as snr
    snr.FAKE = snr.FAKE or snr.build_fake()
    exports = vif_exports(a.vendor)
    c.eq('vif: the vendor\'s VIF exports', len(exports), 65)
    edges = {}
    for side, path in (('ours', a.ours), ('stock', a.vendor)):
        w = vif_world(path)
        c.eq(f'vif {side}: the module\'s init, VIF registered', (w.module_entry('init_module'), 'vif' in w.misc_devs),
             (0, True))
        mi_isp = vif_consumers(c, side, w, exports)
        vif_wdma(c, side, w)
        vif_isp_irq(c, side, w, mi_isp)
        vif_devices(c, side, w)
        vif_yuv(c, side, w)
        w.module_entry('cleanup_module')
        # decided (mhal_ipu_compare.py): our exit stops VIF, stock leaves it to mi_vif
        c.eq(f'vif {side}: VIF left registered by the module\'s exit', 'vif' in w.misc_devs, side == 'stock')
        if side == 'stock':
            w.call('DrvVif_Deinit')
        c.eq(f'vif {side}: VIF\'s misc device and IRQ removed', ('vif' in w.misc_devs, VIF_IRQ in w.irqs),
             (False, False))
        edges[side] = vif_sensor_edges(c, side, path, w)
    for k in edges['stock']:
        c.eq(f'vif: sensor edges: {k}', edges['ours'][k], edges['stock'][k])
    c.eq('vif: sensor edges on stock as recorded', [edges['stock'][k] for k in (
        'skip timer masks and unmasks', 'synchronized skip masks both', 'one mask change per edge')],
        [[(4, 1), (4, 0)], [(4, 1), (5, 1), (4, 0), (5, 0)], [4, 4]])


def jpe_devices(c, a):
    """The codec platform driver drv_venc_init registers, as the kernel calls it: probe and remove of a JPE device (on
    to jpe_probe) and of a JPD node, the driver's other compatible, in JPE's world."""
    from unicorn import UC_HOOK_CODE
    import mhal_jpe_compare as jpe
    runs = {}
    for side, path in (('ours', a.ours), ('stock', a.vendor)):
        env, reached = jpe.make_jpe_env(path), []
        at = env.ko.syms['jpe_probe'] & ~1
        env.u.hook_add(UC_HOOK_CODE, lambda u, x, sz, _: reached.append(x), begin=at, end=at)
        env.call('drv_venc_init', [])
        rets = []
        for compat, name in (('sstar,cedric-jpe', b'1f2c4000.jpe'), ('sstar,njpd', b'1f2c4400.jpd')):
            pdev = env.make_dt_pdev(compat)
            env.ko.write(pdev, struct.pack('<I', env.ko.alloc(name + b'\0')))
            rets.append(s32(env.call(env.ko.u32(env.platform_drivers[-1]), [pdev])))
            # remove runs, its answer is not compared: 4.9's driver core drops it, 7.3's remove returns none
            env.call(env.ko.u32(env.platform_drivers[-1] + 4), [pdev])
        runs[side] = rets, len(reached)
    c.eq('jpe: probe and remove of a JPE device and a JPD node; jpe_probe entered', runs['ours'], runs['stock'])
    c.eq('jpe: jpe_probe entered on stock', runs['stock'][1], 1)


def disp(c, a):
    """disp_world.py's scenarios (the camera's path, layer binds, the write-back DMA, dbgmg 0x200, the PQ bin, the way
    down) per step: the return and every write, CMDQ call and IRQ request; the mdisp sysfs files the module registered,
    each show and store."""
    from disp_world import DispWorld, scenarios, comparable, output_image
    from mhal_disp_core_compare import Side
    from mhal_disp_picture_compare import PQ_BIN

    def world(path):
        """A DISP world whose sysfs stores parse as core's test has it."""
        box = []
        w = DispWorld(path, extra_handlers={'strsep': lambda m, a_: Side._strsep(box[0], m, a_),
                                            'kstrtouint': lambda m, a_: Side._kstrtouint(box[0], m, a_),
                                            'mdrv_padmux_active': lambda m, a_: 0})
        w.w = w
        box.append(w)
        return w
    runs, files = {}, {}
    for side, path in (('ours', a.ours), ('stock', a.vendor)):
        runs[side] = [(n, r, output_image(comparable(ev))) for n, r, ev in scenarios(world(path), PQ_BIN)]
        w = world(path)
        w.call('_DrvDispModuleInit')
        files[side] = {}
        for _, attr in w.dev_files:
            name = w.ko.cstr(w.ko.u32(attr)).decode()
            files[side][name] = w.sysfs(name), w.sysfs(name, '0\n'), w.sysfs(name)     # as `echo 0 >` writes
    c.eq('disp: steps', [n for n, _, _ in runs['ours']], [n for n, _, _ in runs['stock']])
    for (n, ro, eo), (_, rs, es) in zip(runs['ours'], runs['stock']):
        c.eq(f'disp: step {n}: the return, every write, CMDQ call and IRQ request', (ro, eo), (rs, es))
    c.eq('disp: mdisp attributes', sorted(files['ours']), sorted(files['stock']))
    for name in sorted(files['stock']):
        (o1, o_store, o2), (s1, s_store, s2) = files['ours'].get(name, (None,) * 3), files['stock'][name]
        if name in ('clk', 'turndrv'):  # decided (mhal_disp_output_compare.py): a malformed command, ours refuses
            o_store, s_store = (o_store, s_store), (0xFFFFFFEA, 2)
        c.eq(f'disp: sysfs {name}: show, store "0", show', (o1, o_store, o2), (s1, s_store, s2))


PARTS_RUN = {'static': static, 'isp': isp_frame, 'consumers': isp_consumers, 'vif': vif, 'jpe': jpe_devices,
             'disp': disp}


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--vendor', default=DEF_VENDOR)
    ap.add_argument('--ours', default=DEF_OURS)
    ap.add_argument('--ksyms', default=DEF_KSYMS)
    ap.add_argument('--microcam-isp', default=DEF_MICROCAM_ISP)
    ap.add_argument('--part', nargs='+', choices=list(PARTS_RUN))
    ap.add_argument('-v', action='store_true')
    a = ap.parse_args()
    print('sha256:', *[f'{k} {sha256(v)}' for k, v in (('stock', a.vendor), ('ours', a.ours))], sep='\n  ')
    c = Checks(a.v)
    for name, part in PARTS_RUN.items():
        if not a.part or name in a.part:
            before = c.ok + c.bad
            part(c, a)
            print(f'{name}: {c.ok + c.bad - before} checks', flush=True)
    print(f'checks: {c.ok} passed, {c.bad} failed')
    return 1 if c.bad else 0


if __name__ == '__main__':
    sys.exit(main())
