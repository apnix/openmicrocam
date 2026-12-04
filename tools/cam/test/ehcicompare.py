#!/usr/bin/env python3
"""Compare our ehci-hcd.ko against the vendor's ehci-hcd.ko function by function under unicorn (koload.py).
Both modules receive identical inputs, initial MMIO register state, and simulated hardware responses;
return values, HCD/EHCI fields, kernel/usbcore interactions, final RIU register banks, and
hardware-dictated register write sequences are compared.

usage: ehcicompare.py [--vendor KO] [--ours KO] [-v]
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools).
  Exit 0 when all cases match, 1 on any mismatch."""
import argparse
import os
import struct
import sys

from elftools.elf.elffile import ELFFile
from elftools.elf.relocation import RelocationSection
from unicorn import UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE
from unicorn.arm_const import UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
from koload import Ko, IMAGE, _thm_mov  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

SYSROOT = hostconf.get('MICROCAM_SYSROOT')
DEFAULT_VENDOR = os.path.join(SYSROOT, 'miservice/modules/4.9.227/ehci-hcd.ko')
DEFAULT_OURS = os.path.join(REPO, 'kmods/microcam-ehci/ehci-hcd.ko')

# RIU MMIO region covering port 1 (0x1421..0x1424) and port 2 (0x1429..0x1432)
MMIO_BASE = 0xFD284000
MMIO_SIZE = 0x3000

P1_UTMI, P1_BC, P1_USBC, P1_UHC = 0xFD284200, 0xFD284400, 0xFD284600, 0xFD284800
P2_UTMI, P2_BC, P2_USBC, P2_UHC = 0xFD285200, 0xFD286000, 0xFD286200, 0xFD286400

# struct usb_hcd / ehci_hcd / platform_device ABI offsets (4.9.227 Mercury6)
SZ_USB_HCD = 0x1d8
SZ_EHCI_HCD = 0x278  # ours: 0x270 + m6_frame, m6_frame_sw; the stock's 0x270 fits in it
SZ_HC_DRIVER = 0xb0
SZ_PDEV = 0x200
SZ_URB = 0x100
SZ_USB_DEV = 0x340
SZ_EP = 0x40

OFF_PDEV_NAME = 0x00
OFF_PDEV_DEV = 0x10
OFF_PDEV_PLATDATA = 0x70
OFF_PDEV_DRVDATA = 0x74
OFF_PDEV_DMA_MASK = 0x140
OFF_PDEV_COH_MASK = 0x148
OFF_PDEV_DMA_OPS = 0x168
OFF_PDEV_OF_NODE = 0x170

OFF_HCD_CTRL = 0x00
OFF_HCD_ROOTHUB = 0x4c
OFF_HCD_DRIVER = 0xb4
OFF_HCD_FLAGS = 0xc0
OFF_HCD_BITS = 0xc4
OFF_HCD_IRQ = 0xc8
OFF_HCD_REGS = 0xcc
OFF_HCD_RSRC_START = 0xd0
OFF_HCD_RSRC_LEN = 0xd8
OFF_HCD_PORT_IDX = 0x170
OFF_HCD_UTMI = 0x174
OFF_HCD_EHC = 0x178
OFF_HCD_USBC = 0x17c
OFF_HCD_BC = 0x180
OFF_HCD_MS_FLAG = 0x1a0
OFF_HCD_ROOT_DEVNUM = 0x1a4
OFF_HCD_ENUM_PORT = 0x1a8
OFF_HCD_ENUM_DB = 0x1a9
OFF_HCD_LOCK_RESET = 0x1c0
OFF_HCD_PRIV = 0x1d8
OFF_EHCI_M6_FRAME = 0x270  # ours: FRINDEX counted in software (u32), then whether it is (bool)
OFF_PDEV_DEV_DRIVER = 0x6c  # pdev->dev.driver, set by the platform bus before probe

OFF_EHCI_CAPS = 0xac
OFF_EHCI_REGS = 0xb0
OFF_EHCI_HCS = 0xb8
OFF_EHCI_LOCK = 0xbc
OFF_EHCI_RH_STATE = 0xcc
OFF_EHCI_ASYNC = 0xd8
OFF_EHCI_PERIODIC_SZ = 0x100
OFF_EHCI_PERIODIC = 0x104
OFF_EHCI_PERIODIC_DMA = 0x108
OFF_EHCI_I_THRESH = 0x114
OFF_EHCI_ISOC_CNT = 0x140
OFF_EHCI_PERIODIC_CNT = 0x144
OFF_EHCI_UFRAME_MAX = 0x148
OFF_EHCI_SUSP_PORTS = 0x1a0
OFF_EHCI_RESUM_PORTS = 0x1a4
OFF_EHCI_NEXT_SC = 0x1cc
OFF_EHCI_CMD = 0x1d8
OFF_EHCI_FLAGS = 0x1dc

# UHC register offsets (pre-RIU-stride, relative to UHC base + CAPLENGTH=0x10)
UHC_CAPLEN = 0x10


def s32(v):
    return v - (1 << 32) if v & 0x80000000 else v


def riu_off(reg8):
    return ((reg8 & ~1) << 1) | (reg8 & 1)


def uhc_riu_addr(uhc_base, reg_off):
    a = uhc_base + reg_off
    return (a & ~0xff) | ((a & 0xff) << 1)


class EhciEnv:
    """Isolated unicorn instance loading one ehci-hcd.ko with RIU register simulation and kernel stubs."""

    DATA_IMPORTS = (
        'arm_delay_ops', 'arm_dma_ops', 'jiffies', 'usb_hcds_loaded',
        'kmalloc_caches', 'ehci_cf_port_reset_rwsem',
    )

    def __init__(self, ko_path, is_vendor):
        self.ko_path = ko_path
        self.is_vendor = is_vendor
        self.events = []
        self.writes = []
        self.reset_state()

        handlers = {
            'printk': self._h_printk,
            'dev_err': self._h_dev_log('dev_err'),
            'dev_warn': self._h_dev_log('dev_warn'),
            '_dev_info': self._h_dev_log('_dev_info'),
            'usb_disabled': lambda m, a: self.cfg['usb_disabled'],
            'strncmp': self._h_strncmp,
            'memcpy': self._h_memcpy,
            'memset': self._h_memset,
            '__memzero': self._h_memzero,
            'scnprintf': self._h_scnprintf,
            'kstrtouint': lambda m, a: 0,
            'sscanf': lambda m, a: 0,
            'of_property_read_variable_u32_array': self._h_of_read_u32,
            'Enable_USB_VBUS': self._h_enable_vbus,
            'Get_USB_VBUS_Pin': self._h_get_vbus_pin,
            'gpio_to_desc': self._h_gpio_to_desc,
            'gpiod_direction_output_raw': self._h_gpiod_dir_out,
            'gpiod_cansleep': lambda m, a: self.cfg['gpio_cansleep'],
            'get_device': self._h_get_device,
            'put_device': self._h_put_device,
            'mutex_trylock': lambda m, a: int(not self.cfg['device_locked']),
            'mutex_unlock': lambda m, a: 0,
            'dma_supported': lambda m, a: self.cfg['dma_supported'],
            'dma_alloc_from_coherent': lambda m, a: 0,
            'dma_release_from_coherent': lambda m, a: 0,
            'dma_pool_create': self._h_dma_pool_create,
            'dma_pool_alloc': self._h_dma_pool_alloc,
            'dma_pool_free': self._h_dma_pool_free,
            'dma_pool_destroy': self._h_dma_pool_destroy,
            '__kmalloc': self._h_kmalloc,
            'kmem_cache_alloc': self._h_kmem_cache_alloc,
            'kfree': lambda m, a: 0,
            'irq_of_parse_and_map': self._h_irq_of_parse,
            'usb_create_hcd': self._h_usb_create_hcd,
            'usb_add_hcd': self._h_usb_add_hcd,
            'usb_remove_hcd': self._h_usb_remove_hcd,
            'usb_put_hcd': self._h_usb_put_hcd,
            'usb_bc_enable': self._h_usb_bc_enable,
            'usb_hc_died': self._h_simple('usb_hc_died'),
            'usb_hcd_poll_rh_status': self._h_simple('usb_hcd_poll_rh_status'),
            'usb_hcd_resume_root_hub': self._h_simple('usb_hcd_resume_root_hub'),
            'usb_hcd_start_port_resume': self._h_usb_port_event('usb_hcd_start_port_resume'),
            'usb_hcd_end_port_resume': self._h_usb_port_event('usb_hcd_end_port_resume'),
            'usb_hcd_check_unlink_urb': lambda m, a: 0,
            'usb_hcd_link_urb_to_ep': lambda m, a: 0,
            'usb_hcd_unlink_urb_from_ep': lambda m, a: 0,
            'usb_hcd_giveback_urb': self._h_simple('usb_hcd_giveback_urb'),
            'usb_root_hub_lost_power': self._h_simple('usb_root_hub_lost_power'),
            'usb_for_each_dev': lambda m, a: 0,
            'usb_hub_clear_tt_buffer': lambda m, a: 0,
            'usb_calc_bus_time': lambda m, a: 1000,
            'Chip_Flush_MIU_Pipe': self._h_flush_miu,
            'disable_irq': self._h_irq_ctl('disable_irq'),
            'enable_irq': self._h_irq_ctl('enable_irq'),
            'synchronize_irq': self._h_irq_ctl('synchronize_irq'),
            'device_create_file': self._h_sysfs_file('device_create_file'),
            'device_remove_file': self._h_sysfs_file('device_remove_file'),
            'hrtimer_init': lambda m, a: 0,
            'hrtimer_start_range_ns': self._h_hrtimer_start,
            'hrtimer_cancel': self._h_simple('hrtimer_cancel'),
            'ktime_get': self._h_ktime_get,
            'ktime_get_with_offset': self._h_ktime_get,
            'mod_timer': self._h_simple('mod_timer'),
            'msleep': self._h_msleep,
            'usleep_range': self._h_usleep_range,
            'schedule_timeout_uninterruptible': self._h_sched_timeout,
            'down_write': lambda m, a: 0,
            'up_write': lambda m, a: 0,
            '__raw_spin_lock_init': lambda m, a: 0,
            '_raw_spin_lock_irq': lambda m, a: 0,
            '_raw_spin_unlock_irq': lambda m, a: 0,
            '_raw_spin_lock_irqsave': lambda m, a: 0,
            '_raw_spin_unlock_irqrestore': lambda m, a: 0,
            '_set_bit': self._h_set_bit,
            '_clear_bit': self._h_clear_bit,
            '_find_first_bit_le': self._h_find_first_bit,
            '_find_next_bit_le': self._h_find_next_bit,
            'kthread_create_on_node': self._h_kthread_create,
            'wake_up_process': self._h_wake_up,
            'kthread_should_stop': self._h_kthread_should_stop,
            'kthread_stop': self._h_kthread_stop,
            '__platform_driver_register': self._h_pdrv_reg,
            'platform_driver_unregister': self._h_pdrv_unreg,
            'sg_next': lambda m, a: 0,
            'warn_slowpath_fmt': lambda m, a: 0,
            'warn_slowpath_null': lambda m, a: 0,
            '__aeabi_idiv': self._h_idiv,
            '__aeabi_idivmod': self._h_idiv,
            '__aeabi_uidiv': self._h_uidiv,
            '__aeabi_uidivmod': self._h_uidiv,
            # Synthetic indirect callbacks wired into arm_delay_ops / arm_dma_ops
            '__const_udelay': self._h_const_udelay,
            '__udelay': self._h_udelay,
            '__dma_alloc': self._h_dma_alloc,
            '__dma_free': self._h_dma_free,
        }

        self.m = Ko(ko_path, handlers)
        self._wire_data_imports()
        self.m.u.mem_map(MMIO_BASE, MMIO_SIZE)
        self.m.u.hook_add(UC_HOOK_MEM_READ, self._on_mmio_read, begin=MMIO_BASE, end=MMIO_BASE + MMIO_SIZE - 1)
        self.m.u.hook_add(UC_HOOK_MEM_WRITE, self._on_mmio_write, begin=MMIO_BASE, end=MMIO_BASE + MMIO_SIZE - 1)
        self.heap_mark = self.m.hp

    def _wire_data_imports(self):
        """Give imported kernel global variables dedicated heap storage and patch their relocations."""
        m = self.m
        synth_base = m.stubs + 0x8000
        synth_names = ['__const_udelay', '__udelay', '__dma_alloc', '__dma_free']
        synth = {}
        for idx, name in enumerate(synth_names):
            va = synth_base + 4 * idx
            m.imports[va] = name
            synth[name] = va | 1

        self.data_addrs = {}
        # arm_delay_ops: [0]=delay, [4]=const_udelay, [8]=udelay
        a_delay = m.alloc(struct.pack('<III', synth['__udelay'], synth['__const_udelay'], synth['__udelay']))
        self.data_addrs['arm_delay_ops'] = a_delay
        # arm_dma_ops: [0]=alloc, [4]=free, [0x40]=set_dma_mask (NULL -> uses dma_supported)
        dma_buf = bytearray(0x60)
        struct.pack_into('<II', dma_buf, 0, synth['__dma_alloc'], synth['__dma_free'])
        self.data_addrs['arm_dma_ops'] = m.alloc(dma_buf)
        self.data_addrs['jiffies'] = m.alloc(struct.pack('<I', 1000))
        self.data_addrs['usb_hcds_loaded'] = m.alloc(struct.pack('<I', 0))
        # kmalloc_caches: array of cache pointers (nonzero token = size)
        caches = struct.pack('<16I', *(0x100 + (1 << i) for i in range(16)))
        self.data_addrs['kmalloc_caches'] = m.alloc(caches)
        self.data_addrs['ehci_cf_port_reset_rwsem'] = m.alloc(bytes(0x20))

        # Re-apply relocations targeting DATA_IMPORTS using exact section bases from koload.Ko
        with open(self.ko_path, 'rb') as f:
            elf = ELFFile(f)
            base, at = {}, IMAGE
            for i, s in enumerate(elf.iter_sections()):
                if s['sh_flags'] & 2 and s['sh_size']:
                    a = max(s['sh_addralign'], 4)
                    at = (at + a - 1) & ~(a - 1)
                    base[i] = at
                    at += s['sh_size']
            symtab = elf.get_section_by_name('.symtab')
            syms = list(symtab.iter_symbols())
            old_addr = {}
            for va, name in list(m.imports.items()):
                if name in self.data_addrs:
                    old_addr[name] = va
            for s in elf.iter_sections():
                if not isinstance(s, RelocationSection) or s['sh_info'] not in base:
                    continue
                sec = elf.get_section(s['sh_info'])
                raw = sec.data()
                tgt = base[s['sh_info']]
                for r in s.iter_relocations():
                    sym = syms[r['r_info_sym']]
                    if sym.name not in self.data_addrs:
                        continue
                    p = tgt + r['r_offset']
                    sv = self.data_addrs[sym.name]
                    t = r['r_info_type']
                    if t in (2, 38):
                        add = struct.unpack_from('<I', raw, r['r_offset'])[0]
                        m.write(p, struct.pack('<I', (add + sv) & 0xFFFFFFFF))
                    elif t in (47, 48):
                        w = raw[r['r_offset']:r['r_offset'] + 4]
                        hi, lo = struct.unpack('<HH', w)
                        add = ((hi & 0xF) << 12) | (((hi >> 10) & 1) << 11) | (((lo >> 12) & 7) << 8) | (lo & 0xFF)
                        if add & 0x8000:
                            add -= 0x10000
                        v = (sv + add) & 0xFFFFFFFF
                        m.write(p, _thm_mov(w, v & 0xFFFF if t == 47 else v >> 16))
            self.initial_data = [(base[i], m.read(base[i], sec['sh_size']))
                                 for i, sec in enumerate(elf.iter_sections())
                                 if i in base and sec['sh_flags'] & 1]

    def reset_state(self):
        self.cfg = {
            'usb_disabled': 0,
            'dpdm_swap': None,
            'dma_supported': 1,
            'irq': 63,
            'usb_add_hcd_rc': 0,
            'usb_create_hcd_fail': False,
            'vbus_pin': -1,
            'gpio_cansleep': 0,
            'device_locked': False,
            'kthread_fail': False,
            'pdrv_fail_at': 0,
            'ca_polls': 3,
            'ca_stuck': False,
            'ca_result': 0x1230,
            'reset_polls': 2,
            'reset_stuck': False,
            'monitor_loops': 1,
            'dequeue_urb_addr': 0,
            'dequeue_clear_after': 3,
            'dma_alloc_base': 0x24000000,
        }
        self.state = {
            'ca_armed': {},
            'ca_reads': {},
            'time_ns': 1_000_000_000,
            'reset_reads': {},
            'pdrv_calls': 0,
            'monitor_iter': 0,
            'sched_ticks': 0,
            'dma_cursor': 0x24000000,
            'pools': {},
            'next_pool_id': 1,
            'last_hcd': 0,
            'irq_queries': 0,
            'removed_hcds': [],
            'device_refs': set(),
            'kthread_ptr': 0x55000000,
        }
        self.events = []
        self.writes = []

    def prepare(self, fill_byte=0x00, **overrides):
        self.reset_state()
        self.cfg.update(overrides)
        self.pdrv_ops = {}
        for addr, data in self.initial_data:
            self.m.write(addr, data)
        self.state['dma_cursor'] = self.cfg['dma_alloc_base']
        self.m.hp = self.heap_mark
        self.m.write(MMIO_BASE, bytes([fill_byte]) * MMIO_SIZE)
        self.m.write(self.data_addrs['jiffies'], struct.pack('<I', 1000))
        self.m.write(self.data_addrs['usb_hcds_loaded'], struct.pack('<I', 0))

    def write_uhc32(self, uhc_base, reg_off, val):
        lo = uhc_riu_addr(uhc_base, reg_off)
        self.m.write(lo, struct.pack('<II', val & 0xffff, (val >> 16) & 0xffff))

    def read_uhc32(self, uhc_base, reg_off):
        lo = uhc_riu_addr(uhc_base, reg_off)
        w0, w1 = struct.unpack('<II', self.m.read(lo, 8))
        return (w0 & 0xffff) | ((w1 & 0xffff) << 16)

    def init_uhc_caps(self, uhc_base, caplen=0x10, hcsparams=0x00000011, hccparams=0x00000006, bmcs=0x0400):
        # CAPLENGTH (byte 0) + HCIVERSION (0x0100)
        self.write_uhc32(uhc_base, 0x00, (0x0100 << 16) | caplen)
        self.write_uhc32(uhc_base, 0x04, hcsparams)
        self.write_uhc32(uhc_base, 0x08, hccparams)
        self.write_uhc32(uhc_base, caplen + 0x04, 0x1000)  # USBSTS: STS_HALT
        self.write_uhc32(uhc_base, caplen + 0x30, bmcs)    # BMCS: speed bits 10:9

    def bank_bytes(self, base, size=0x200):
        return self.m.read(base, size)

    # ---- MMIO hooks ----
    def _on_mmio_write(self, u, access, addr, size, value, _):
        self.writes.append((addr, size, value & ((1 << (8 * size)) - 1)))
        # Detect UTMI CA_START pulse at offset +0x78 in either port's UTMI bank.
        # Real UTMI hardware clears CA_DONE (bit 1) when CA_START (bit 0) rises,
        # then raises CA_DONE with the calibration word once polling finishes.
        for utmi in (P1_UTMI, P2_UTMI):
            if addr == utmi + 0x78:
                if value & 1:
                    self.state['ca_armed'][utmi] = 'high'
                elif self.state['ca_armed'].get(utmi) == 'high':
                    self.state['ca_armed'][utmi] = 'polling'
                    self.state['ca_reads'][utmi] = 0
                    self.state['ca_clear_done'] = utmi
        # Detect UHC USBCMD reset / run-stop transitions
        for uhc in (P1_UHC, P2_UHC):
            cmd_lo = uhc_riu_addr(uhc, UHC_CAPLEN + 0x00)
            if addr == cmd_lo:
                if value & 0x02:  # CMD_RESET
                    self.state['reset_reads'][uhc] = 0
                if not (value & 0x01):  # !CMD_RUN -> assert STS_HALT
                    sts_lo = uhc_riu_addr(uhc, UHC_CAPLEN + 0x04)
                    cur = struct.unpack('<I', self.m.read(sts_lo, 4))[0]
                    self.m.write(sts_lo, struct.pack('<I', cur | 0x1000))

    def _on_mmio_read(self, u, access, addr, size, value, _):
        for utmi in (P1_UTMI, P2_UTMI):
            if addr == utmi + 0x78 and self.state['ca_armed'].get(utmi) == 'polling':
                cnt = self.state['ca_reads'].get(utmi, 0) + 1
                self.state['ca_reads'][utmi] = cnt
                if not self.cfg['ca_stuck'] and cnt >= self.cfg['ca_polls']:
                    self.state['ca_armed'][utmi] = 'done'
                    val = (self.cfg['ca_result'] & 0xfff0) | 0x02
                    self.m.write(utmi + 0x78, struct.pack('<H', val))
                elif cnt == 1:
                    cur = self.m.read(utmi + 0x78, 1)[0]
                    self.m.write(utmi + 0x78, bytes([cur & ~0x02]))
        for uhc in (P1_UHC, P2_UHC):
            cmd_lo = uhc_riu_addr(uhc, UHC_CAPLEN + 0x00)
            if addr == cmd_lo and uhc in self.state['reset_reads'] and not self.cfg['reset_stuck']:
                cnt = self.state['reset_reads'][uhc] + 1
                self.state['reset_reads'][uhc] = cnt
                if cnt >= self.cfg['reset_polls']:
                    cur = struct.unpack('<I', self.m.read(cmd_lo, 4))[0]
                    self.m.write(cmd_lo, struct.pack('<I', cur & ~0x02))
                    del self.state['reset_reads'][uhc]

    # ---- Kernel / usbcore stub handlers ----
    def _h_printk(self, m, a):
        s = m.cstr(a[0], 256).decode('latin1', 'replace')
        if 'CA Fail' in s or 'UTMI calibration failed' in s:
            self.events.append(('warn', 'CA_FAIL'))
        elif 'device has gone before bus reset' in s or 'gone before its bus reset' in s:
            self.events.append(('warn', 'GONE_BEFORE_RESET'))
        elif 'unknow port1 usb device speed' in s or 'speed code 3' in s:
            self.events.append(('warn', 'UNKNOWN_SPEED'))
        elif 'ERR_INT_SOF_RXACTIVE occur' in s or 'lock-up: the HCD restarts' in s:
            self.events.append(('warn', 'RXACTIVE_OCCUR'))
        elif 'EHCI SW frame index start' in s or 'frame index stopped' in s:
            self.events.append(('warn', 'SW_FRM_START'))
        elif 'Warning! ehci_hcd should always be loaded' in s:
            self.events.append(('warn', 'LOAD_ORDER'))
        return 0

    def _h_dev_log(self, tag):
        def fn(m, a):
            s = m.cstr(a[1], 128).decode('latin1', 'replace').strip()
            if 'SOF / RXACTIVE lock-up, restarting' in s:
                self.events.append(('warn', 'RXACTIVE_OCCUR'))
            else:
                self.events.append((tag, s))
            return 0
        return fn

    def _h_simple(self, name):
        def fn(m, a):
            self.events.append((name,))
            return 0
        return fn

    def _h_usb_port_event(self, name):
        def fn(m, a):
            self.events.append((name, a[1]))
            return 0
        return fn

    def _h_irq_ctl(self, name):
        def fn(m, a):
            self.events.append((name, a[0]))
            return 0
        return fn

    def _h_sysfs_file(self, name):
        def fn(m, a):
            attr_name = m.cstr(m.u32(a[1]), 64).decode('latin1', 'replace')
            self.events.append((name, attr_name))
            return 0
        return fn

    def _h_strncmp(self, m, a):
        x = m.cstr(a[0], a[2])[:a[2]]
        y = m.cstr(a[1], a[2])[:a[2]]
        return 0 if x == y else (1 if x > y else -1)

    def _h_memcpy(self, m, a):
        m.write(a[0], m.read(a[1], a[2]))
        return a[0]

    def _h_memset(self, m, a):
        m.write(a[0], bytes([a[1] & 0xff]) * a[2])
        return a[0]

    def _h_memzero(self, m, a):
        m.write(a[0], bytes(a[1]))
        return a[0]

    def _h_scnprintf(self, m, a):
        m.write(a[0], b'\0')
        return 0

    def _h_of_read_u32(self, m, a):
        prop = m.cstr(a[1], 64).decode('latin1', 'replace')
        if prop == 'dpdm_swap' and self.cfg['dpdm_swap'] is not None:
            m.write(a[2], struct.pack('<I', self.cfg['dpdm_swap']))
            return 1
        return -22

    def _h_enable_vbus(self, m, a):
        return 0  # the camera kernel's Enable_USB_VBUS does nothing (kernel-drivers.md §4.2.3); ours does not call it

    def _h_get_vbus_pin(self, m, a):
        self.events.append(('Get_USB_VBUS_Pin', a[0] != 0))
        return self.cfg['vbus_pin']

    def _h_get_device(self, m, a):
        assert a[0] not in self.state['device_refs']
        self.state['device_refs'].add(a[0])
        return a[0]

    def _h_put_device(self, m, a):
        self.state['device_refs'].remove(a[0])
        return 0

    def _h_gpio_to_desc(self, m, a):
        pin = s32(a[0])
        return 0 if pin < 0 else (0x66000000 + pin)

    def _h_gpiod_dir_out(self, m, a):
        pin = -1 if a[0] == 0 else (a[0] - 0x66000000)
        self.events.append(('gpio_dir_out', pin, a[1]))
        return 0 if pin >= 0 else -22

    def _h_dma_pool_create(self, m, a):
        name = m.cstr(a[0], 64).decode('latin1', 'replace')
        size = a[2]
        align = a[3]
        boundary = m.stack_arg(0)
        pid = self.state['next_pool_id']
        self.state['next_pool_id'] += 1
        self.state['pools'][pid] = (name, size, align, boundary)
        self.events.append(('dma_pool_create', name, size, align, boundary))
        return pid

    def _h_dma_pool_alloc(self, m, a):
        pid, _, dma_ptr = a[0], a[1], a[2]
        name, size, align, _ = self.state['pools'][pid]
        cur = (self.state['dma_cursor'] + align - 1) & ~(align - 1)
        self.state['dma_cursor'] = cur + max(size, align)
        va = m.alloc(bytes(size), align=max(align, 8))
        m.write(dma_ptr, struct.pack('<I', cur))
        self.events.append(('dma_pool_alloc', name, cur))
        return va

    def _h_dma_pool_free(self, m, a):
        pid, _, dma = a[0], a[1], a[2]
        name = self.state['pools'].get(pid, ('?',))[0]
        self.events.append(('dma_pool_free', name, dma))
        return 0

    def _h_dma_pool_destroy(self, m, a):
        if a[0]:
            name = self.state['pools'].get(a[0], ('?',))[0]
            self.events.append(('dma_pool_destroy', name))
        return 0

    def _h_dma_alloc(self, m, a):
        size, dma_ptr = a[1], a[2]
        cur = (self.state['dma_cursor'] + 4095) & ~4095
        self.state['dma_cursor'] = cur + ((size + 4095) & ~4095)
        va = m.alloc(bytes(size), align=64)
        m.write(dma_ptr, struct.pack('<I', cur))
        self.events.append(('dma_alloc_coherent', size, cur))
        return va

    def _h_dma_free(self, m, a):
        size, dma = a[1], a[3]
        self.events.append(('dma_free_coherent', size, dma))
        return 0

    def _h_kmalloc(self, m, a):
        return m.alloc(bytes(max(a[0], 16)), align=16)

    def _h_kmem_cache_alloc(self, m, a):
        sz = max(a[0] - 0x100, 64) if a[0] >= 0x100 else 128
        return m.alloc(bytes(sz), align=16)

    def _h_irq_of_parse(self, m, a):
        self.state['irq_queries'] += 1
        return self.cfg['irq']

    def _h_usb_create_hcd(self, m, a):
        drv, dev, bus_name = a[0], a[1], m.cstr(a[2], 64).decode('latin1', 'replace')
        self.events.append(('usb_create_hcd', bus_name, self.stock_priv_size(m.u32(drv + 8)), m.u32(drv + 16)))
        if self.cfg['usb_create_hcd_fail']:
            return 0
        priv_sz = m.u32(drv + 8)
        hcd = m.alloc(bytes(SZ_USB_HCD + priv_sz), align=16)
        m.write(hcd + OFF_HCD_CTRL, struct.pack('<I', dev))
        m.write(hcd + OFF_HCD_DRIVER, struct.pack('<I', drv))
        rh = m.alloc(bytes(SZ_USB_DEV), align=16)
        m.write(hcd + OFF_HCD_ROOTHUB, struct.pack('<I', rh))
        # dev_set_drvdata(dev, hcd): dev = pdev + 0x10, pdev + 0x74 = dev + 0x64
        m.write(dev + 0x64, struct.pack('<I', hcd))
        self.state['last_hcd'] = hcd
        return hcd

    def _h_usb_add_hcd(self, m, a):
        hcd, irq, flags = a[0], a[1], a[2]
        m.write(hcd + OFF_HCD_IRQ, struct.pack('<I', irq))
        m.write(hcd + OFF_HCD_FLAGS, struct.pack('<I', m.u32(hcd + OFF_HCD_FLAGS) | 1))
        self.events.append(('usb_add_hcd', irq, flags))
        return self.cfg['usb_add_hcd_rc']

    def _h_usb_remove_hcd(self, m, a):
        self.state['removed_hcds'].append(a[0])
        self.events.append(('usb_remove_hcd', a[0] != 0))
        return 0

    def _h_usb_put_hcd(self, m, a):
        self.events.append(('usb_put_hcd', a[0] != 0))
        return 0

    def _h_usb_bc_enable(self, m, a):
        self.events.append(('usb_bc_enable', a[1]))
        return 0

    def _h_flush_miu(self, m, a):
        self.events.append(('Chip_Flush_MIU_Pipe',))
        return 0

    def _h_hrtimer_start(self, m, a):
        self.events.append(('hrtimer_start',))
        return 0

    def _h_ktime_get(self, m, a):
        if a[0]:
            m.write(a[0], struct.pack('<Q', self.state['time_ns']))
        if self.cfg['ca_stuck']:
            self.state['time_ns'] += 1_000_000
        return 0

    def _h_const_udelay(self, m, a):
        # 214748 = 1 us, 214748000 = 1 ms
        us = round(a[0] / 214748.0)
        self.events.append(('udelay', us))
        return 0

    def _h_udelay(self, m, a):
        self.events.append(('udelay', a[0]))
        return 0

    def _h_msleep(self, m, a):
        self.events.append(('msleep', a[0]))
        return 0

    def _h_usleep_range(self, m, a):
        self.events.append(('usleep_range', a[0], a[1]))
        return 0

    def _h_sched_timeout(self, m, a):
        self.state['sched_ticks'] += 1
        self.events.append(('sched_timeout', a[0]))
        urb = self.cfg['dequeue_urb_addr']
        if urb and self.state['sched_ticks'] >= self.cfg['dequeue_clear_after']:
            # Clear urb->use_count (offset +8) so dequeue loop terminates
            m.write(urb + 8, struct.pack('<I', 0))
        return 0

    def _h_set_bit(self, m, a):
        nr, addr = a[0], a[1]
        v = m.u32(addr + 4 * (nr // 32)) | (1 << (nr % 32))
        m.write(addr + 4 * (nr // 32), struct.pack('<I', v))
        return 0

    def _h_clear_bit(self, m, a):
        nr, addr = a[0], a[1]
        v = m.u32(addr + 4 * (nr // 32)) & ~(1 << (nr % 32))
        m.write(addr + 4 * (nr // 32), struct.pack('<I', v))
        return 0

    def _h_find_first_bit(self, m, a):
        addr, sz = a[0], a[1]
        for i in range(sz):
            if m.u32(addr + 4 * (i // 32)) & (1 << (i % 32)):
                return i
        return sz

    def _h_find_next_bit(self, m, a):
        addr, sz, off = a[0], a[1], a[2]
        for i in range(off, sz):
            if m.u32(addr + 4 * (i // 32)) & (1 << (i % 32)):
                return i
        return sz

    def _h_kthread_create(self, m, a):
        name = m.cstr(a[3], 64).decode('latin1', 'replace')
        self.events.append(('kthread_create', name))
        self.state['thread_fn'] = a[0]
        if self.cfg['kthread_fail']:
            return (-12) & 0xFFFFFFFF
        return self.state['kthread_ptr']

    def _h_wake_up(self, m, a):
        self.events.append(('wake_up_process', a[0] == self.state['kthread_ptr']))
        return 1

    def _h_kthread_should_stop(self, m, a):
        self.state['monitor_iter'] += 1
        return 1 if self.state['monitor_iter'] > self.cfg['monitor_loops'] else 0

    def _h_kthread_stop(self, m, a):
        self.events.append(('kthread_stop', a[0] == self.state['kthread_ptr']))
        return 0

    def _h_pdrv_reg(self, m, a):
        self.state['pdrv_calls'] += 1
        drv = a[0]
        # struct platform_driver: +0x14 = device_driver.name, +0x2c = of_match_table
        name = m.cstr(m.u32(drv + 0x14), 64).decode('latin1', 'replace')
        of_tbl = m.u32(drv + 0x2c)
        compat = m.cstr(of_tbl + 0x40, 64).decode('latin1', 'replace') if of_tbl else ''
        self.events.append(('pdrv_register', name, compat))
        # the ops as registered, kept over the cases' state resets
        self.pdrv_ops = getattr(self, 'pdrv_ops', {})
        self.pdrv_ops[name] = {o: m.u32(drv + o) for o in (0, 4, 0xc, 0x10)}
        self.pdrv_addr = getattr(self, 'pdrv_addr', {})
        self.pdrv_addr[name] = drv
        if self.cfg['pdrv_fail_at'] == self.state['pdrv_calls']:
            return (-19) & 0xFFFFFFFF
        return 0

    def _h_pdrv_unreg(self, m, a):
        drv = a[0]
        name = m.cstr(m.u32(drv + 0x14), 64).decode('latin1', 'replace')
        self.events.append(('pdrv_unregister', name))
        return 0

    @staticmethod
    def _h_idiv(m, a):
        x, y = s32(a[0]), s32(a[1])
        if y == 0:
            return (0, 0)
        q = abs(x) // abs(y)
        q = q if (x < 0) == (y < 0) else -q
        return (q & 0xffffffff, (x - q * y) & 0xffffffff)

    @staticmethod
    def _h_uidiv(m, a):
        return (a[0] // a[1], a[0] % a[1]) if a[1] else (0, 0)

    # ---- Helpers to build kernel objects in emulator memory ----
    def make_pdev(self, name, has_platdata=False):
        pdev = self.m.alloc(bytes(SZ_PDEV), align=16)
        naddr = self.m.alloc(name.encode() + b'\0')
        node = self.m.alloc(bytes(0x20), align=8)
        self.m.write(pdev + OFF_PDEV_NAME, struct.pack('<I', naddr))
        if has_platdata:
            self.m.write(pdev + OFF_PDEV_PLATDATA, struct.pack('<I', 0x12345678))
        self.m.write(pdev + OFF_PDEV_OF_NODE, struct.pack('<I', node))
        # bound to its driver as the platform bus binds it, when that driver is registered
        drv = getattr(self, 'pdrv_addr', {}).get(name.split(':')[-1])
        if drv:
            self.m.write(pdev + OFF_PDEV_DEV_DRIVER, struct.pack('<I', drv + 0x14))
        return pdev

    def stock_priv_size(self, size):
        """hcd_priv_size as the stock's: ours carries the software FRINDEX in struct ehci_hcd too."""
        return size if self.is_vendor else size - (SZ_EHCI_HCD - 0x270)

    def sw_frame(self, hcd):
        """The FRINDEX counted in software: (counting, index). The stock keeps it in usb_hcd.ms_flag (bit 2, bits 31:16),
        ours in struct ehci_hcd."""
        if self.is_vendor:
            f = self.m.u32(hcd + OFF_HCD_MS_FLAG)
            return (bool(f & 4), f >> 16)
        e = hcd + OFF_HCD_PRIV + OFF_EHCI_M6_FRAME
        return (bool(self.m.u32(e + 4) & 0xff), self.m.u32(e))

    def set_sw_frame(self, hcd, on, idx):
        if self.is_vendor:
            f = self.m.u32(hcd + OFF_HCD_MS_FLAG) & 0xfffb
            self.m.write(hcd + OFF_HCD_MS_FLAG, struct.pack('<I', f | (idx << 16) | (4 if on else 0)))
        else:
            self.m.write(hcd + OFF_HCD_PRIV + OFF_EHCI_M6_FRAME, struct.pack('<IB', idx, int(on)))

    def make_hcd_ehci(self, uhc_base=P1_UHC, port_no=1, irq=63):
        pdev = self.make_pdev(f'soc:Sstar-ehci-{port_no}')
        drv = self.m.alloc(bytes(SZ_HC_DRIVER), align=16)
        self.m.call('ehci_init_driver', [drv, 0])
        hcd = self.m.alloc(bytes(SZ_USB_HCD + SZ_EHCI_HCD), align=16)
        rh = self.m.alloc(bytes(SZ_USB_DEV), align=16)
        self.m.write(hcd + OFF_HCD_CTRL, struct.pack('<I', pdev + OFF_PDEV_DEV))
        self.m.write(hcd + OFF_HCD_ROOTHUB, struct.pack('<I', rh))
        self.m.write(hcd + OFF_HCD_DRIVER, struct.pack('<I', drv))
        self.m.write(hcd + OFF_HCD_FLAGS, struct.pack('<I', 1))  # HCD_FLAG_HW_ACCESSIBLE
        self.m.write(hcd + OFF_HCD_BITS, struct.pack('<B', 0x40))  # has_tt = 1
        self.m.write(hcd + OFF_HCD_IRQ, struct.pack('<I', irq))
        self.m.write(hcd + OFF_HCD_REGS, struct.pack('<I', uhc_base))
        self.m.write(hcd + OFF_HCD_PORT_IDX, struct.pack('<I', port_no))
        utmi, bc, usbc = (P1_UTMI, P1_BC, P1_USBC) if port_no == 1 else (P2_UTMI, P2_BC, P2_USBC)
        self.m.write(hcd + OFF_HCD_UTMI, struct.pack('<IIII', utmi, uhc_base, usbc, bc))
        ehci = hcd + OFF_HCD_PRIV
        self.m.write(ehci + OFF_EHCI_CAPS, struct.pack('<I', uhc_base))
        self.m.write(ehci + OFF_EHCI_REGS, struct.pack('<I', uhc_base + UHC_CAPLEN))
        self.m.write(ehci + OFF_EHCI_HCS, struct.pack('<I', self.read_uhc32(uhc_base, 0x04)))
        self.m.write(pdev + OFF_PDEV_DRVDATA, struct.pack('<I', hcd))
        return pdev, hcd, ehci, drv

    def hcd_snapshot(self, hcd):
        m = self.m
        ehci = hcd + OFF_HCD_PRIV
        return {
            'port_index': m.u32(hcd + OFF_HCD_PORT_IDX),
            'utmi_base': m.u32(hcd + OFF_HCD_UTMI),
            'ehc_base': m.u32(hcd + OFF_HCD_EHC),
            'usbc_base': m.u32(hcd + OFF_HCD_USBC),
            'bc_base': m.u32(hcd + OFF_HCD_BC),
            'rsrc_start': m.u32(hcd + OFF_HCD_RSRC_START),
            'rsrc_len': m.u32(hcd + OFF_HCD_RSRC_LEN),
            'has_tt': (m.read(hcd + OFF_HCD_BITS, 1)[0] >> 6) & 1,
            'regs': m.u32(hcd + OFF_HCD_REGS),
            'root_port_devnum': m.u32(hcd + OFF_HCD_ROOT_DEVNUM),
            'enum_port_flag': m.read(hcd + OFF_HCD_ENUM_PORT, 1)[0],
            'enum_dbreset_flag': m.read(hcd + OFF_HCD_ENUM_DB, 1)[0],
            'caps': m.u32(ehci + OFF_EHCI_CAPS),
            # ehci->regs and hcs_params: ehci_setup's, which usb_add_hcd runs; the stock's probe writes them before
        }

    def pdrv_op(self, port, off):
        """An op of a registered platform driver (Sstar-ehci-<port>): +0 probe, +4 remove,
        +0xc suspend, +0x10 resume. The module's init registers them."""
        name = f'Sstar-ehci-{port}'
        if name not in getattr(self, 'pdrv_ops', {}):
            # init refuses with USB disabled; the probe's own check is reached with it set after
            was = self.cfg['usb_disabled']
            self.cfg['usb_disabled'] = 0
            self.m.call('init_module', [])
            self.cfg['usb_disabled'] = was
        return self.pdrv_ops[name][off]


def phy_trigger_order(writes, utmi, usbc, uhc):
    """Extract hardware-dictated ordered milestones from an MMIO write trace."""
    milestones = []
    seen_ca_hi = False
    for addr, size, val in writes:
        if addr == utmi + riu_off(0x00) and size == 2 and val == 0x0001:
            milestones.append('utmi_override_on')
        elif addr == usbc + riu_off(0x00) and val == 0x0a:
            milestones.append('uhc_reset_assert')
        elif addr == usbc + riu_off(0x00) and val == 0x28:
            milestones.append('uhc_xiu_enable')
        elif addr == utmi + riu_off(0x2a) and val == 0x02:
            milestones.append('squelch_init')
        elif addr == utmi + riu_off(0x3c) and (val & 1) and not seen_ca_hi:
            seen_ca_hi = True
            milestones.append('ca_start_hi')
        elif addr == utmi + riu_off(0x3c) and not (val & 1) and seen_ca_hi:
            seen_ca_hi = False
            milestones.append('ca_start_lo')
        elif addr == usbc + riu_off(0x02) and (val & 3) == 1 and 'uhc_select' not in milestones:
            milestones.append('uhc_select')
        elif addr == uhc + riu_off(0x40) and not (val & 0x10) and 'vbus_clr_b4' not in milestones:
            milestones.append('vbus_clr_b4')
        elif addr == uhc + riu_off(0x40) and (val & 0x08) and 'vbus_set_b3' not in milestones:
            milestones.append('vbus_set_b3')
        elif addr == utmi + riu_off(0x00) and size == 1 and (val & 0xc2) == 0 and 'vbus_set_b3' in milestones and 'utmi_override_off' not in milestones:
            milestones.append('utmi_override_off')
        elif addr == utmi + riu_off(0x2a) and val == 0x62:
            milestones.append('disconnect_level')
    return milestones


def run_all(vendor_ko, ours_ko, verbose=False):
    v = EhciEnv(vendor_ko, is_vendor=True)
    o = EhciEnv(ours_ko, is_vendor=False)
    passed = 0
    failed = 0

    def check(name, fn, decided=None):
        nonlocal passed, failed
        rv = fn(v)
        ro = fn(o)
        matches = rv == ro if decided is None else decided(rv, ro)
        if matches:
            passed += 1
            if verbose:
                print(f'PASS  {name}')
        else:
            failed += 1
            print(f'FAIL  {name}')
            print(f'  vendor: {rv!r}')
            print(f'  ours:   {ro!r}')

    def decided_fields(stock, ours, field, expected_stock, expected_ours):
        return (stock[field] == expected_stock and ours[field] == expected_ours
                and stock[:field] + stock[field + 1:] == ours[:field] + ours[field + 1:])

    def probe_events(events):
        return [e for e in events if e[0] != 'Get_USB_VBUS_Pin']

    def start_port(e, port, base):
        e.init_uhc_caps(base)
        pdev = e.make_pdev(f'soc:Sstar-ehci-{port}')
        assert e.m.call(e.pdrv_op(port, 0), [pdev]) == 0
        hcd = e.state['last_hcd']
        drv = e.m.u32(hcd + OFF_HCD_DRIVER)
        e.m.call('ehci_setup', [hcd])
        e.m.call(e.m.u32(drv + 24), [hcd])
        return pdev, hcd, drv

    def rxactive(e, hcd, drv, base):
        e.write_uhc32(base, UHC_CAPLEN + 0x04, 0x40)
        return s32(e.m.call(e.m.u32(drv + 12), [hcd]))

    # 1. init_module & cleanup_module
    for label, cfg, pre_loaded in [
        ('init_module normal', {}, 0),
        ('init_module usb_disabled', {'usb_disabled': 1}, 0),
        ('init_module uhci_already_loaded', {}, 1),
        ('init_module kthread_fail', {'kthread_fail': True}, 0),
        ('init_module pdrv1_fail', {'pdrv_fail_at': 1}, 0),
        ('init_module pdrv2_fail', {'pdrv_fail_at': 2}, 0),
    ]:
        def case_init(e, cfg=cfg, pre_loaded=pre_loaded):
            e.prepare(**cfg)
            e.m.write(e.data_addrs['usb_hcds_loaded'], struct.pack('<I', pre_loaded))
            rc = s32(e.m.call('init_module', []))
            loaded = e.m.u32(e.data_addrs['usb_hcds_loaded'])
            ev_init = list(e.events)
            e.events.clear()
            if rc == 0:
                e.m.call('cleanup_module', [])
            loaded_after = e.m.u32(e.data_addrs['usb_hcds_loaded'])
            return (rc, loaded, ev_init, list(e.events), loaded_after)
        if cfg.get('pdrv_fail_at'):
            undo = [('pdrv_unregister', 'Sstar-ehci-1')] if cfg['pdrv_fail_at'] == 2 else []
            undo.append(('kthread_stop', True))
            check(label, case_init,
                  lambda v, o: v[0] == -19 and v[1] == 0 and not v[3] and v[4] == 0
                  and decided_fields(v, o, 2, v[2], v[2] + undo)
                  and not any(ev[0] in ('pdrv_unregister', 'kthread_stop') for ev in v[2]))
        elif cfg.get('kthread_fail'):
            check(label, case_init,
                  lambda v, o: v[0] == 0 and v[1] == 4
                  and v[3] == [('pdrv_unregister', 'Sstar-ehci-1'), ('pdrv_unregister', 'Sstar-ehci-2')]
                  and o == (-12, 0, [v[2][0]], [], 0))
        else:
            check(label, case_init)

    # 3-4. The PHY start (MIU windows, calibration, host routing, tuning), through probe: its only
    # caller in either module passes the DT dpdm_swap; the stock function's test-package and DDR
    # flags are never set by any caller
    for label, port, dpdm, fill, ca_res in [
        ('phy port1 dpdm=0 fill=0', 1, 0, 0x00, 0x1230),
        ('phy port1 dpdm=0 fill=0x55', 1, 0, 0x55, 0x4560),
        ('phy port1 dpdm=1', 1, 1, 0x00, 0x1230),
        ('phy port1 ca_fail_zero', 1, 0, 0x00, 0x0000),
        ('phy port1 ca_fail_ones', 1, 0, 0x00, 0xfff0),
        ('phy port2 dpdm=0', 2, 0, 0x12, 0x3450),
        ('phy port2 dpdm=1', 2, 1, 0x80, 0x3450),
        ('phy miu fill=0xaa', 1, 0, 0xaa, 0x1230),
    ]:
        def case_phy(e, port=port, dpdm=dpdm, fill=fill, ca_res=ca_res):
            utmi, usbc, uhc = (P1_UTMI, P1_USBC, P1_UHC) if port == 1 else (P2_UTMI, P2_USBC, P2_UHC)
            e.prepare(fill_byte=fill, ca_result=ca_res, dpdm_swap=dpdm, irq=63)
            probe = e.pdrv_op(port, 0)
            e.events.clear()
            e.writes.clear()
            e.init_uhc_caps(uhc)
            e.m.call(probe, [e.make_pdev(f'soc:Sstar-ehci-{port}')])
            return (
                e.bank_bytes(utmi),
                e.bank_bytes(usbc),
                e.bank_bytes(uhc),
                phy_trigger_order(e.writes, utmi, usbc, uhc),
                [ev for ev in e.events if ev[0] == 'warn'],
            )
        check(label, case_phy)

    # 5. Platform probe / remove / suspend / resume
    for label, dev_name, cfg in [
        ('probe ehci-1 dpdm=0', 'soc:Sstar-ehci-1', {'dpdm_swap': 0, 'irq': 63}),
        ('probe ehci-1 dpdm=1', 'soc:Sstar-ehci-1', {'dpdm_swap': 1, 'irq': 63}),
        ('probe ehci-1 no_dpdm_prop', 'soc:Sstar-ehci-1', {'dpdm_swap': None, 'irq': 63}),
        ('probe ehci-2 dpdm=0', 'soc:Sstar-ehci-2', {'dpdm_swap': 0, 'irq': 97}),
        ('probe ehci-2 dpdm=1', 'soc:Sstar-ehci-2', {'dpdm_swap': 1, 'irq': 97}),
        ('probe usb_disabled', 'soc:Sstar-ehci-1', {'usb_disabled': 1}),
        ('probe dma_unsupported', 'soc:Sstar-ehci-1', {'dma_supported': 0}),
        ('probe no_irq', 'soc:Sstar-ehci-1', {'irq': 0}),
        ('probe create_hcd_fail', 'soc:Sstar-ehci-1', {'usb_create_hcd_fail': True}),
        ('probe add_hcd_fail', 'soc:Sstar-ehci-1', {'usb_add_hcd_rc': -5}),
    ]:
        def case_probe(e, dev_name=dev_name, cfg=cfg):
            e.prepare(**cfg)
            # Initialize m6_ehci_hc_driver via init_module first (as kernel does before probe)
            e.m.call('init_module', [])
            e.events.clear()
            e.writes.clear()
            e.init_uhc_caps(P1_UHC)
            e.init_uhc_caps(P2_UHC)
            pdev = e.make_pdev(dev_name)
            port = 2 if dev_name.endswith('2') else 1
            rc = s32(e.m.call(e.pdrv_op(port, 0), [pdev]))
            hcd = e.state['last_hcd']
            snap = e.hcd_snapshot(hcd) if hcd else None
            return (
                rc,
                snap,
                probe_events(e.events),
                e.bank_bytes(P1_UTMI),
                e.bank_bytes(P1_USBC),
                e.bank_bytes(P2_UTMI),
                e.bank_bytes(P2_USBC),
                (e.m.u32(pdev + OFF_PDEV_DMA_MASK) != 0, e.state['irq_queries']),
            )
        check(label, case_probe)

    def case_remove(e):
        e.prepare()
        e.init_uhc_caps(P1_UHC)
        pdev, hcd, _, _ = e.make_hcd_ehci(P1_UHC, 1)
        remove = e.pdrv_op(1, 4)
        e.events.clear()
        rc = s32(e.m.call(remove, [pdev]))
        return (rc, e.events)
    check('platform remove', case_remove)

    def case_plat_suspend(e):
        e.prepare()
        e.init_uhc_caps(P1_UHC)
        pdev, hcd, ehci, _ = e.make_hcd_ehci(P1_UHC, 1, irq=63)
        e.write_uhc32(P1_UHC, UHC_CAPLEN + 0x08, 0x77)
        suspend = e.pdrv_op(1, 0xc)
        e.events.clear()
        rc = s32(e.m.call(suspend, [pdev, 0]))
        return (rc, e.read_uhc32(P1_UHC, UHC_CAPLEN + 0x08), e.m.u32(hcd + OFF_HCD_FLAGS), e.events)
    check('platform suspend', case_plat_suspend)

    for cf_val, swap in ((1, 0), (0, 0), (1, 1)):
        def case_plat_resume(e, cf_val=cf_val, swap=swap):
            e.prepare(dpdm_swap=swap)
            e.init_uhc_caps(P1_UHC)
            pdev, hcd, ehci, _ = e.make_hcd_ehci(P1_UHC, 1, irq=63)
            e.write_uhc32(P1_UHC, UHC_CAPLEN + 0x3c, cf_val)  # CONFIGFLAG
            e.m.write(ehci + OFF_EHCI_CMD, struct.pack('<I', 0x00010b00))
            resume = e.pdrv_op(1, 0x10)
            e.events.clear()
            rc = s32(e.m.call(resume, [pdev]))
            return (
                rc,
                e.read_uhc32(P1_UHC, UHC_CAPLEN + 0x08),
                e.read_uhc32(P1_UHC, UHC_CAPLEN + 0x3c),
                e.read_uhc32(P1_UHC, UHC_CAPLEN + 0x24),
                e.m.u32(hcd + OFF_HCD_FLAGS),
                e.bank_bytes(P1_UTMI),
                e.bank_bytes(P1_USBC),
                e.events,
            )
        name = f'platform resume cf={cf_val} dpdm_swap={swap}'
        if swap:
            off = riu_off(0x0b)

            def preserve_swap(v, o):
                expected = bytearray(v[5])
                if expected[off] & 0x20:
                    return False
                expected[off] |= 0x20
                return decided_fields(v, o, 5, v[5], bytes(expected))

            check(name, case_plat_resume, preserve_swap)
        else:
            check(name, case_plat_resume)

    for resume in (False, True):
        def case_calibration_timeout(e, resume=resume):
            e.prepare(ca_stuck=True)
            e.init_uhc_caps(P1_UHC)
            if resume:
                pdev, _, _, _ = e.make_hcd_ehci(P1_UHC, 1)
            else:
                pdev = e.make_pdev('soc:Sstar-ehci-1')
            fn = e.pdrv_op(1, 0x10 if resume else 0)
            e.events.clear()
            e.writes.clear()
            try:
                rc = s32(e.m.call(fn, [pdev], limit=50_000))
            except RuntimeError as exc:
                if not e.is_vendor or not str(exc).endswith(': None'):
                    raise
                rc = 'still polling'
            handoff = any(addr == P1_USBC + riu_off(0x02) for addr, _, _ in e.writes)
            touched_hcd = any(ev[0] in ('usb_create_hcd', 'usb_add_hcd', 'usb_bc_enable')
                              for ev in e.events)
            released_override = not (e.m.read(P1_UTMI, 1)[0] & 0xc2
                                     or e.m.read(P1_UTMI + riu_off(0x52), 1)[0] & 0x3f)
            return (rc, handoff, touched_hcd, released_override, e.state['ca_reads'][P1_UTMI])
        check(f'UTMI never signals CA_END through {"resume" if resume else "probe"}',
              case_calibration_timeout,
              lambda v, o: v[:4] == ('still polling', False, False, False) and v[4] > o[4]
              and o[:4] == (-110, False, False, True) and 1 < o[4] < 20)

    # 6. Exported ehci_init_driver
    for has_ov in (False, True):
        def case_init_drv(e, has_ov=has_ov):
            e.prepare()
            drv = e.m.alloc(bytes(SZ_HC_DRIVER), align=16)
            ov = e.m.alloc(struct.pack('<III', 0x40, 0x12345679, 0x23456789)) if has_ov else 0
            e.m.call('ehci_init_driver', [drv, ov])
            words = struct.unpack(f'<{SZ_HC_DRIVER // 4}I', e.m.read(drv, SZ_HC_DRIVER))
            # Normalize code pointers to presence booleans; keep exact sizes/flags/strings/override ptrs
            desc = e.m.cstr(words[0], 64) if words[0] else b''
            prod = e.m.cstr(words[1], 64) if words[1] else b''
            slots = [w != 0 for w in words]
            return (desc, prod, e.stock_priv_size(words[2]), words[4], words[5] if has_ov else bool(words[5]),
                    words[0x2b] if has_ov else bool(words[0x2b]), slots)
        check(f'ehci_init_driver overrides={has_ov}', case_init_drv)

    # 7. Exported ehci_handshake
    for label, init_val, mask, done, usec, stuck in [
        ('ehci_handshake immediate', 0x00001000, 0x1000, 0x1000, 100, False),
        ('ehci_handshake poll_clear', 0x00000002, 0x0002, 0x0000, 20, False),
        ('ehci_handshake timeout', 0x00000002, 0x0002, 0x0000, 5, True),
        ('ehci_handshake card_removed', 0xFFFFFFFF, 0x0002, 0x0000, 10, True),
    ]:
        def case_hs(e, init_val=init_val, mask=mask, done=done, usec=usec, stuck=stuck):
            e.prepare(reset_polls=3, reset_stuck=stuck)
            e.init_uhc_caps(P1_UHC)
            _, _, ehci, _ = e.make_hcd_ehci(P1_UHC, 1)
            reg_off = UHC_CAPLEN + (0x04 if mask == 0x1000 else 0x00)
            e.write_uhc32(P1_UHC, reg_off, init_val)
            if mask == 0x0002 and not stuck:
                e.state['reset_reads'][P1_UHC] = 0
            rc = s32(e.m.call('ehci_handshake', [ehci, P1_UHC + reg_off, mask, done, usec]))
            return (rc, e.events)
        check(label, case_hs)

    # 8. Exported ehci_reset (verifies CMD_RESET + hcmisc BIT7 M6 ECO + has_hostpc)
    for label, hostpc, stuck in [
        ('ehci_reset normal', 0, False),
        ('ehci_reset hostpc=1', 1, False),
        ('ehci_reset timeout', 0, True),
    ]:
        def case_reset(e, hostpc=hostpc, stuck=stuck):
            e.prepare(reset_polls=2, reset_stuck=stuck)
            e.init_uhc_caps(P1_UHC)
            _, _, ehci, _ = e.make_hcd_ehci(P1_UHC, 1)
            if hostpc:
                # ehci->has_hostpc is bit 0 of byte at ehci + 0x1e4
                e.m.write(ehci + 0x1e4, struct.pack('<B', 1))
            rc = s32(e.m.call('ehci_reset', [ehci]))
            return (
                rc,
                e.read_uhc32(P1_UHC, UHC_CAPLEN + 0x24),  # hcmisc (BIT7 set)
                e.read_uhc32(P1_UHC, UHC_CAPLEN + 0x4c),  # usbmode_ex
                e.read_uhc32(P1_UHC, UHC_CAPLEN + 0x1c),  # txfill_tuning
                e.m.u32(ehci + OFF_EHCI_RH_STATE),
            )
        check(label, case_reset)

    # 9. Exported ehci_setup + ehci_run + ehci_stop
    def case_setup_run_stop(e):
        e.prepare()
        e.init_uhc_caps(P1_UHC, caplen=0x10, hcsparams=0x00000011, hccparams=0x00000006)
        _, hcd, ehci, drv = e.make_hcd_ehci(P1_UHC, 1, irq=63)
        rc_setup = s32(e.m.call('ehci_setup', [hcd]))
        setup_state = (
            e.m.u32(ehci + OFF_EHCI_PERIODIC_SZ),
            e.m.u32(ehci + OFF_EHCI_PERIODIC_DMA),   # BUS2PA applied!
            e.m.u32(ehci + OFF_EHCI_I_THRESH),       # M6: 8
            e.m.u32(ehci + OFF_EHCI_PERIODIC_CNT),   # M6: 0
            e.m.u32(ehci + OFF_EHCI_CMD),            # park=3, FLS=0
        )
        # Call hc_driver->start (ehci_run)
        fn_start = e.m.u32(drv + 24)
        e.m.syms['_ehci_run'] = fn_start & ~1
        rc_run = s32(e.m.call('_ehci_run', [hcd]))
        run_regs = (
            e.read_uhc32(P1_UHC, UHC_CAPLEN + 0x00),  # command (CMD_RUN)
            e.read_uhc32(P1_UHC, UHC_CAPLEN + 0x08),  # intr_enable == 0x77 (M6!)
            e.read_uhc32(P1_UHC, UHC_CAPLEN + 0x14),  # frame_list (PA)
            e.read_uhc32(P1_UHC, UHC_CAPLEN + 0x18),  # async_next (PA)
            e.read_uhc32(P1_UHC, UHC_CAPLEN + 0x3c),  # configured_flag == 1
        )
        # Call hc_driver->stop (ehci_stop) -> verifies PA2BUS on frees
        fn_stop = e.m.u32(drv + 36)
        e.m.syms['_ehci_stop'] = fn_stop & ~1
        e.m.call('_ehci_stop', [hcd])
        return (rc_setup, setup_state, rc_run, run_regs, e.events)
    check('ehci_setup + ehci_run + ehci_stop (128B pools, BUS2PA/PA2BUS, intr=0x77)', case_setup_run_stop)

    # 10. Exported ehci_hub_control (BMCS speeds + device gone before reset + descriptors)
    for speed_bits in (0, 1, 2, 3):
        def case_hub_speed(e, sb=speed_bits):
            e.prepare()
            e.init_uhc_caps(P1_UHC, bmcs=(sb << 9))
            _, hcd, ehci, _ = e.make_hcd_ehci(P1_UHC, 1)
            e.write_uhc32(P1_UHC, UHC_CAPLEN + 0x20, 0x00001005)  # POWER | PE | CONNECT
            buf = e.m.alloc(bytes(16))
            # GetPortStatus: typeReq=0xa300, wValue=0, wIndex=1, wLength=4
            rc = s32(e.m.call('ehci_hub_control', [hcd, 0xa300, 0, 1, buf, 4]))
            return (rc, e.m.u32(buf), e.events)
        check(f'ehci_hub_control GetPortStatus bmcs_speed={speed_bits}', case_hub_speed)

    for label, portsc in [
        ('ehci_hub_control RESET disconnected (M6 -ENODEV)', 0x00001000),
        ('ehci_hub_control RESET connected HS', 0x00001005),
        ('ehci_hub_control RESET connected LS (no companion handoff)', 0x00001401),
    ]:
        def case_hub_reset(e, portsc=portsc):
            e.prepare()
            e.init_uhc_caps(P1_UHC)
            _, hcd, _, _ = e.make_hcd_ehci(P1_UHC, 1)
            e.write_uhc32(P1_UHC, UHC_CAPLEN + 0x20, portsc)
            buf = e.m.alloc(bytes(16))
            # SetPortFeature: typeReq=0x2303, wValue=USB_PORT_FEAT_RESET(4), wIndex=1
            rc = s32(e.m.call('ehci_hub_control', [hcd, 0x2303, 4, 1, buf, 0]))
            return (rc, e.read_uhc32(P1_UHC, UHC_CAPLEN + 0x20), e.events)
        check(label, case_hub_reset)

    def case_hub_desc(e):
        e.prepare()
        e.init_uhc_caps(P1_UHC)
        _, hcd, _, _ = e.make_hcd_ehci(P1_UHC, 1)
        buf = e.m.alloc(bytes(16))
        rc = s32(e.m.call('ehci_hub_control', [hcd, 0xa006, 0x2900, 0, buf, 16]))
        return (rc, e.m.read(buf, 9))
    check('ehci_hub_control GetHubDescriptor', case_hub_desc)

    # 11. Exported ehci_adjust_port_wakeup_flags + ehci_suspend + ehci_resume
    for suspend_arg, portsc in [(1, 0x1001), (0, 0x1001), (0, 0x1000)]:
        def case_wakeup(e, sa=suspend_arg, portsc=portsc):
            e.prepare()
            e.init_uhc_caps(P1_UHC)
            _, hcd, ehci, _ = e.make_hcd_ehci(P1_UHC, 1)
            rh = e.m.u32(hcd + OFF_HCD_ROOTHUB)
            e.m.write(rh + 0x300, struct.pack('<B', 1))  # do_remote_wakeup = 1
            e.write_uhc32(P1_UHC, UHC_CAPLEN + 0x20, portsc)
            e.m.call('ehci_adjust_port_wakeup_flags', [ehci, sa, 0])
            return (e.read_uhc32(P1_UHC, UHC_CAPLEN + 0x20), e.events)
        check(f'ehci_adjust_port_wakeup_flags susp={suspend_arg} portsc={portsc:#x}', case_wakeup)

    # 12. ehci_bus_suspend & ehci_bus_resume (verifies M6 disable_irq / enable_irq)
    def case_bus_pm(e):
        e.prepare()
        e.init_uhc_caps(P1_UHC)
        _, hcd, ehci, drv = e.make_hcd_ehci(P1_UHC, 1, irq=63)
        e.m.call('ehci_setup', [hcd])
        e.m.syms['_ehci_run'] = e.m.u32(drv + 24) & ~1
        e.m.call('_ehci_run', [hcd])
        e.events.clear()
        # bus_suspend at drv+0x50 (80), bus_resume at drv+0x54 (84)
        e.m.syms['_bus_susp'] = e.m.u32(drv + 0x50) & ~1
        e.m.syms['_bus_res'] = e.m.u32(drv + 0x54) & ~1
        e.m.write(e.data_addrs['jiffies'], struct.pack('<I', 2000))
        rc_s = s32(e.m.call('_bus_susp', [hcd]))
        ev_s = list(e.events)
        e.events.clear()
        e.m.write(e.data_addrs['jiffies'], struct.pack('<I', 3000))
        rc_r = s32(e.m.call('_bus_res', [hcd]))
        ev_r = list(e.events)
        return (rc_s, ev_s, rc_r, ev_r)
    check('ehci_bus_suspend + ehci_bus_resume (disable_irq / enable_irq)', case_bus_pm)

    # 13. ehci_irq (STS_INT, STS_PCD + PORT_CSC clear, STS_ERR_RXACTIVE, STS_FATAL, 0xFFFFFFFF)
    for label, sts, portsc in [
        ('ehci_irq STS_INT (Chip_Flush_MIU_Pipe)', 0x00000001, 0x1005),
        ('ehci_irq STS_PCD + PORT_CSC (M6 clear PE|CSC|PEC)', 0x00000004, 0x100f),
        ('ehci_irq STS_ERR_RXACTIVE (M6 VBUS drop + monitor arm)', 0x00000040, 0x1005),
        ('ehci_irq STS_FATAL', 0x00000010, 0x1005),
        ('ehci_irq 0xFFFFFFFF removed', 0xFFFFFFFF, 0x1005),
    ]:
        def case_irq(e, sts=sts, portsc=portsc):
            e.prepare(vbus_pin=17)
            e.init_uhc_caps(P1_UHC)
            if sts == 0x40:
                _, hcd, drv = start_port(e, 1, P1_UHC)
            else:
                _, hcd, _, drv = e.make_hcd_ehci(P1_UHC, 1, irq=63)
                e.m.call('ehci_setup', [hcd])
                e.m.call(e.m.u32(drv + 24), [hcd])
            e.events.clear()
            e.write_uhc32(P1_UHC, UHC_CAPLEN + 0x04, sts)
            e.write_uhc32(P1_UHC, UHC_CAPLEN + 0x20, portsc)
            rc = s32(e.m.call(e.m.u32(drv + 12), [hcd]))
            return (
                rc,
                e.read_uhc32(P1_UHC, UHC_CAPLEN + 0x04),
                e.read_uhc32(P1_UHC, UHC_CAPLEN + 0x20),
                e.read_uhc32(P1_UHC, UHC_CAPLEN + 0x08),
                probe_events(e.events),
            )
        check(label, case_irq)

    # 14. IRQ to the monitor, with real platform bindings on both sides.
    def case_monitor_recovery(e):
        e.prepare(vbus_pin=17, monitor_loops=1, dpdm_swap=0, irq=63)
        _, hcd, drv = start_port(e, 1, P1_UHC)
        e.events.clear()
        e.writes.clear()
        rxactive(e, hcd, drv, P1_UHC)
        rc = s32(e.m.call(e.state['thread_fn'], [0]))
        return (
            rc,
            probe_events(e.events),
            e.bank_bytes(P1_UTMI),
            e.bank_bytes(P1_USBC),
            phy_trigger_order(e.writes, P1_UTMI, P1_USBC, P1_UHC),
        )
    check('ehci_monitor_thread ERR_INT_SOF_RXACTIVE full recovery', case_monitor_recovery)

    def case_monitor_two_ports(e):
        e.prepare(vbus_pin=17)
        _, hcd1, drv1 = start_port(e, 1, P1_UHC)
        e.cfg.update(vbus_pin=-1, irq=97)
        _, hcd2, drv2 = start_port(e, 2, P2_UHC)
        e.events.clear()
        e.cfg['vbus_pin'] = 17
        rxactive(e, hcd1, drv1, P1_UHC)
        e.cfg['vbus_pin'] = -1
        rxactive(e, hcd2, drv2, P2_UHC)
        rc = s32(e.m.call(e.state['thread_fn'], [0]))
        order = [1 if h == hcd1 else 2 if h == hcd2 else None for h in e.state['removed_hcds']]
        gpios = [ev[1:] for ev in e.events if ev[0] == 'gpio_dir_out']
        return rc, order, gpios, len(e.state['device_refs'])

    check('RXACTIVE restores both ports, skips an invalid GPIO', case_monitor_two_ports,
          lambda v, o: v == (0, [2], [(17, 0), (-1, 0), (-1, 1)], 0)
          and o == (0, [1, 2], [(17, 0), (17, 1)], 0))

    def case_sleeping_gpio(e):
        e.prepare(vbus_pin=17, gpio_cansleep=1)
        _, hcd, drv = start_port(e, 1, P1_UHC)
        e.events.clear()
        rxactive(e, hcd, drv, P1_UHC)
        irq = [ev for ev in e.events if ev[0] == 'gpio_dir_out']
        e.events.clear()
        rc = s32(e.m.call(e.state['thread_fn'], [0]))
        monitor = [ev for ev in e.events if ev[0] in ('gpio_dir_out', 'msleep')]
        return rc, irq, monitor

    check('RXACTIVE sleeping GPIO is driven by the monitor', case_sleeping_gpio,
          lambda v, o: v == (0, [('gpio_dir_out', 17, 0)], [('gpio_dir_out', 17, 1), ('msleep', 100)])
          and o == (0, [], [('gpio_dir_out', 17, 0), ('msleep', 100),
                           ('gpio_dir_out', 17, 1), ('msleep', 100)]))

    def case_remove_pending(e):
        e.prepare(vbus_pin=17)
        pdev, hcd, drv = start_port(e, 1, P1_UHC)
        rxactive(e, hcd, drv, P1_UHC)
        e.m.call(e.pdrv_op(1, 4), [pdev])
        e.events.clear()
        rc = s32(e.m.call(e.state['thread_fn'], [0]))
        stages = [ev[0] for ev in e.events
                  if ev[0] in ('usb_remove_hcd', 'usb_put_hcd', 'usb_add_hcd')]
        return rc, stages, len(e.state['device_refs'])

    check('RXACTIVE remove before monitor wake', case_remove_pending,
          lambda v, o: v == (0, ['usb_remove_hcd', 'usb_put_hcd', 'usb_add_hcd'], 0)
          and o == (0, [], 0))

    # 15. ehci_get_frame (HW frame index vs SW frame index stepping + wrap at 0x3FFF)
    def case_get_frame(e):
        e.prepare()
        e.init_uhc_caps(P1_UHC)
        _, hcd, ehci, drv = e.make_hcd_ehci(P1_UHC, 1)
        e.m.write(ehci + OFF_EHCI_PERIODIC_SZ, struct.pack('<I', 1024))
        e.write_uhc32(P1_UHC, UHC_CAPLEN + 0x0c, 0x0500)  # HW frame_index = 0x500 -> frame 0xa0
        e.m.syms['_get_frame'] = e.m.u32(drv + 0x2c) & ~1
        hw_f = s32(e.m.call('_get_frame', [hcd]))
        # Enable SW frame index starting at 0x3e00 (step +800 -> > 0x3FFF -> wraps to 0, then +800 -> 100)
        e.set_sw_frame(hcd, True, 0x3e00)
        sw1 = s32(e.m.call('_get_frame', [hcd]))
        sw2 = s32(e.m.call('_get_frame', [hcd]))
        sw3 = s32(e.m.call('_get_frame', [hcd]))
        return (hw_f, sw1, sw2, sw3, e.sw_frame(hcd))
    check('ehci_get_frame HW + SW frame index wrap', case_get_frame)

    # 16. ehci_urb_dequeue ISO on disconnected port with frozen frame_index
    def case_iso_dequeue_sw_frm(e):
        e.prepare(dequeue_clear_after=4)
        e.init_uhc_caps(P1_UHC)
        _, hcd, ehci, drv = e.make_hcd_ehci(P1_UHC, 1)
        e.m.write(ehci + OFF_EHCI_RH_STATE, struct.pack('<I', 2))  # EHCI_RH_RUNNING
        e.m.write(hcd + OFF_HCD_MS_FLAG, struct.pack('<I', 3))
        e.m.write(ehci + OFF_EHCI_ISOC_CNT, struct.pack('<I', 1))
        e.write_uhc32(P1_UHC, UHC_CAPLEN + 0x20, 0x00001000)  # PORT_CONNECT == 0
        e.write_uhc32(P1_UHC, UHC_CAPLEN + 0x0c, 0x00000123)  # frozen frame_index
        urb = e.m.alloc(bytes(SZ_URB), align=16)
        e.m.write(urb + 0x08, struct.pack('<I', 1))  # use_count = 1
        e.m.write(urb + 0x30, struct.pack('<I', 0))  # PIPE_ISOCHRONOUS (bits 31:30 == 0)
        e.cfg['dequeue_urb_addr'] = urb
        e.m.syms['_urb_deq'] = e.m.u32(drv + 0x34) & ~1
        rc = s32(e.m.call('_urb_deq', [hcd, urb, -104]))
        return (rc, e.m.u32(hcd + OFF_HCD_MS_FLAG) & 0xffff, e.sw_frame(hcd)[0], e.events)
    # usbcore's ms_flag bits 0-1: the stock clears them with its own bit 2, ours leaves them
    check('ehci_urb_dequeue ISO disconnected frozen frame_index -> SW frame + ISO poll', case_iso_dequeue_sw_frm,
          lambda v, o: decided_fields(v, o, 1, 0, 3))

    # 17. cleanup_module (stops monitor thread and unregisters both platform drivers)
    def case_cleanup_module(e):
        e.prepare()
        rc_i = s32(e.m.call('init_module', []))
        e.events.clear()
        e.m.call('cleanup_module', [])
        return (rc_i, e.events)
    check('cleanup_module stops monitor + unregisters pdrv1 & pdrv2', case_cleanup_module)

    # 18. ehci_suspend + ehci_resume (exported PM entry points)
    for do_wakeup in (0, 1):
        for hibernated in (0, 1):
            def case_ehci_pm(e, dw=do_wakeup, hib=hibernated):
                e.prepare()
                e.init_uhc_caps(P1_UHC)
                _, hcd, ehci, drv = e.make_hcd_ehci(P1_UHC, 1, irq=63)
                e.m.call('ehci_setup', [hcd])
                e.m.syms['_ehci_run'] = e.m.u32(drv + 24) & ~1
                e.m.call('_ehci_run', [hcd])
                e.events.clear()
                rc_s = s32(e.m.call('ehci_suspend', [hcd, dw]))
                ev_s = list(e.events)
                e.events.clear()
                e.m.call('ehci_resume', [hcd, hib])
                ev_r = list(e.events)
                return (
                    rc_s,
                    ev_s,
                    ev_r,
                    e.read_uhc32(P1_UHC, UHC_CAPLEN + 0x00),
                    e.read_uhc32(P1_UHC, UHC_CAPLEN + 0x08),
                    e.read_uhc32(P1_UHC, UHC_CAPLEN + 0x3c),
                )
            check(f'ehci_suspend/resume do_wakeup={do_wakeup} hibernated={hibernated}', case_ehci_pm)

    # 19. ehci_shutdown + ehci_hub_status_data + relinquish/handed_over
    def case_shutdown_and_hub_sts(e):
        e.prepare()
        e.init_uhc_caps(P1_UHC)
        _, hcd, ehci, drv = e.make_hcd_ehci(P1_UHC, 1, irq=63)
        e.m.call('ehci_setup', [hcd])
        e.m.syms['_ehci_run'] = e.m.u32(drv + 24) & ~1
        e.m.call('_ehci_run', [hcd])
        # hub_status_data with CSC set
        e.write_uhc32(P1_UHC, UHC_CAPLEN + 0x20, 0x1003)
        buf = e.m.alloc(bytes(8))
        e.m.syms['_hub_sts'] = e.m.u32(drv + 0x48) & ~1
        rc_hs = s32(e.m.call('_hub_sts', [hcd, buf]))
        hs_byte = e.m.read(buf, 1)[0]
        # relinquish_port & port_handed_over
        e.m.syms['_relinq'] = e.m.u32(drv + 0x5c) & ~1
        e.m.syms['_handed'] = e.m.u32(drv + 0x60) & ~1
        e.m.call('_relinq', [hcd, 1])
        ho = s32(e.m.call('_handed', [hcd, 1]))
        # shutdown
        e.events.clear()
        e.m.syms['_shut'] = e.m.u32(drv + 0x28) & ~1
        e.m.call('_shut', [hcd])
        return (
            rc_hs,
            hs_byte,
            ho,
            e.read_uhc32(P1_UHC, UHC_CAPLEN + 0x00),
            e.read_uhc32(P1_UHC, UHC_CAPLEN + 0x08),
            e.events,
        )
    check('ehci_hub_status_data + relinquish/handed_over + ehci_shutdown', case_shutdown_and_hub_sts)

    # 20. ehci_endpoint_disable ISO on disconnected port with frozen frame_index
    def case_ep_disable_iso_sw_frm(e):
        e.prepare()
        e.init_uhc_caps(P1_UHC)
        _, hcd, ehci, drv = e.make_hcd_ehci(P1_UHC, 1)
        e.m.call('ehci_setup', [hcd])
        e.m.syms['_ehci_run'] = e.m.u32(drv + 24) & ~1
        e.m.call('_ehci_run', [hcd])
        e.events.clear()
        e.m.write(hcd + OFF_HCD_MS_FLAG, struct.pack('<I', 3))
        e.m.write(ehci + OFF_EHCI_ISOC_CNT, struct.pack('<I', 1))
        e.write_uhc32(P1_UHC, UHC_CAPLEN + 0x20, 0x00001000)  # PORT_CONNECT == 0
        e.write_uhc32(P1_UHC, UHC_CAPLEN + 0x0c, 0x00000246)  # frozen frame_index
        # struct usb_host_endpoint: desc (bmAttributes=1 = ISO at +3), urb_list empty (+24), hcpriv=stream (+32)
        ep = e.m.alloc(bytes(64), align=16)
        e.m.write(ep + 0, bytes([7, 5, 0x81, 0x01, 0x00, 0x02, 1]))  # ISO IN ep1
        e.m.write(ep + 24, struct.pack('<II', ep + 24, ep + 24))      # empty urb_list
        # Minimal ehci_iso_stream with refcount=1, td_list empty (offset +0x04..+0x0b)
        stream = e.m.alloc(bytes(0x80), align=16)
        e.m.write(stream + 0, struct.pack('<I', 1))                   # refcount = 1
        e.m.write(stream + 4, struct.pack('<II', stream + 4, stream + 4))  # empty td_list
        e.m.write(stream + 12, struct.pack('<II', stream + 12, stream + 12))  # empty free_list
        e.m.write(ep + 32, struct.pack('<I', stream))                 # ep->hcpriv = stream
        e.m.syms['_ep_dis'] = e.m.u32(drv + 0x40) & ~1
        e.m.call('_ep_dis', [hcd, ep])
        return (e.m.u32(hcd + OFF_HCD_MS_FLAG) & 0xffff, e.sw_frame(hcd)[0], e.m.u32(ep + 32), e.events)
    check('ehci_endpoint_disable ISO disconnected frozen frame_index -> SW frame + ISO poll', case_ep_disable_iso_sw_frm,
          lambda v, o: decided_fields(v, o, 0, 0, 3))

    # 21. ehci_urb_enqueue bulk OUT (128B QTD/QH pool, BUS2PA on QTD/QH DMA, Chip_Flush_MIU_Pipe)
    def case_bulk_enqueue(e):
        e.prepare()
        e.init_uhc_caps(P1_UHC)
        _, hcd, ehci, drv = e.make_hcd_ehci(P1_UHC, 1, irq=63)
        e.m.call('ehci_setup', [hcd])
        e.m.syms['_ehci_run'] = e.m.u32(drv + 24) & ~1
        e.m.call('_ehci_run', [hcd])
        e.events.clear()
        # Set up usb_device (M6 layout: devnum at +0, speed at +0x20 = USB_SPEED_HIGH (3))
        udev = e.m.alloc(bytes(0x340), align=16)
        e.m.write(udev + 0x00, struct.pack('<I', 2))   # devnum = 2
        e.m.write(udev + 0x20, struct.pack('<I', 3))   # USB_SPEED_HIGH
        # Bulk OUT endpoint (ep2, maxpacket=512)
        ep = e.m.alloc(bytes(64), align=16)
        e.m.write(ep + 0, bytes([7, 5, 0x02, 0x02, 0x00, 0x02, 0]))
        e.m.write(ep + 24, struct.pack('<II', ep + 24, ep + 24))
        # Bulk OUT URB: pipe = (PIPE_BULK=3)<<30 | (ep=2)<<15 | (dev=2)<<8 | (OUT=0)<<7
        pipe = (3 << 30) | (2 << 15) | (2 << 8)
        urb = e.m.alloc(bytes(SZ_URB), align=16)
        e.m.write(urb + 20, struct.pack('<II', urb + 20, urb + 20))  # urb_list
        e.m.write(urb + 40, struct.pack('<I', udev))                 # urb->dev
        e.m.write(urb + 44, struct.pack('<I', ep))                   # urb->ep
        e.m.write(urb + 48, struct.pack('<I', pipe))                 # urb->pipe
        e.m.write(urb + 68, struct.pack('<I', 0x21234000))           # transfer_dma (MIU0 BUS addr)
        e.m.write(urb + 84, struct.pack('<I', 512))                  # transfer_buffer_length
        e.m.syms['_enq'] = e.m.u32(drv + 0x30) & ~1
        rc = s32(e.m.call('_enq', [hcd, urb, 0x20]))
        # Inspect allocated QH's qh_hw DMA (hcpriv->qh_dma and hw->hw_buf[0] after BUS2PA)
        qh = e.m.u32(ep + 32)
        qh_hw = e.m.u32(qh + 0) if qh else 0
        qh_dma = e.m.u32(qh + 4) if qh else 0
        hw_info1 = e.m.u32(qh_hw + 4) if qh_hw else 0
        hw_info2 = e.m.u32(qh_hw + 8) if qh_hw else 0
        # First QTD in qh->qtd_list (offset +16 inside ehci_qh)
        qtd_node = e.m.u32(qh + 16) if qh else 0
        qtd_base = qtd_node - 0x40 if qtd_node else 0  # qtd_list offset inside ehci_qtd (after 0x40 hw? verify via hw_buf)
        return (
            rc,
            qh != 0,
            qh_dma & 0x7f,               # 128B alignment check
            qh_dma < 0x20000000,         # BUS2PA applied!
            hw_info1,
            hw_info2,
            e.read_uhc32(P1_UHC, UHC_CAPLEN + 0x00),
            e.events,
        )
    check('ehci_urb_enqueue bulk OUT (128B QH/QTD, BUS2PA, Chip_Flush_MIU_Pipe)', case_bulk_enqueue)

    # 22. ehci_hrtimer_func with the ISO poll (bit 6; ours EHCI_HRTIMER_ISO_POLL)
    def case_hrtimer_sitd_wd(e):
        e.prepare()
        e.init_uhc_caps(P1_UHC)
        _, hcd, ehci, drv = e.make_hcd_ehci(P1_UHC, 1, irq=63)
        e.m.call('ehci_setup', [hcd])
        e.m.syms['_ehci_run'] = e.m.u32(drv + 24) & ~1
        e.m.call('_ehci_run', [hcd])
        e.events.clear()
        # Arm the ISO poll (bit 6) with timeout in the past (0 ns)
        e.m.write(ehci + 4, struct.pack('<I', 1 << 6))
        e.m.write(ehci + 8 + 6 * 8, struct.pack('<Q', 0))
        hrtimer_ptr = ehci + 112
        fn_ptr = e.m.u32(hrtimer_ptr + 20) & ~1  # hrtimer.function (set by hrtimer_init -> ehci_hrtimer_func)
        # Fallback: look up ehci_hrtimer_func symbol directly
        rc = s32(e.m.call('ehci_hrtimer_func', [hrtimer_ptr]))
        return (rc, e.m.u32(ehci + 4), e.events)
    check('ehci_hrtimer_func ISO poll', case_hrtimer_sitd_wd)

    print(f'ehcicompare: {passed} passed, {failed} failed (total {passed + failed})')
    return 0 if failed == 0 else 1


def main():
    ap = argparse.ArgumentParser(description='Compare our ehci-hcd.ko against vendor ehci-hcd.ko under unicorn.')
    ap.add_argument('--vendor', default=DEFAULT_VENDOR)
    ap.add_argument('--ours', default=DEFAULT_OURS)
    ap.add_argument('-v', '--verbose', action='store_true')
    args = ap.parse_args()
    sys.exit(run_all(args.vendor, args.ours, verbose=args.verbose))


if __name__ == '__main__':
    main()
