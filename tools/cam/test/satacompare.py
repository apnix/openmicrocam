#!/usr/bin/env python3
"""Compare microcam_sata.ko against the vendor mdrv-sata-host.ko under unicorn (koload.py).
Both compiled ARM Thumb-2 kernel modules receive the same calls, DT properties, eFuse words,
clock responses, AHCI register state, scatter-gather commands, and sysfs reads/writes.
Compares return values, output structures, final RIU/AHCI register state, hardware-ordered
register transitions (pulses, reset/enable, OOB link vote), kernel API calls, and sysfs output.
Each module runs with its own kernel's structure layouts (klayout.py, layouts/sata.c), so --ours takes our 4.9 or our
7.3 build; on 7.3 libahci's own port_start and qc_prep serve (the soc bus's dma-ranges give bus addresses), so the
port_start and qc_prep cases are the 4.9 build's.
usage: satacompare.py [--vendor KO] [--ours KO] [-v]
  needs: uv run --with-requirements tools/cam/test/requirements.txt (the pinned unicorn, pyelftools).
  Prints one line per differing case and the summary; exits 1 if any differ."""
import argparse, os, re, struct, sys
from unicorn import UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)
from koload import Ko  # noqa: E402
import klayout  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

SYSROOT = hostconf.get('MICROCAM_SYSROOT')
DEF_VENDOR = os.path.join(SYSROOT, 'miservice/modules/4.9.227/mdrv-sata-host.ko')
DEF_OURS = os.path.join(REPO, 'kmods/microcam-sata/microcam_sata.ko')

RIU_BASE = 0xFD000000
RIU_SIZE = 0x00400000
PORT0_VA = 0xFD346900
HBA_VA = 0xFD346800
MISC_VA = 0xFD287400
HOST_CTL = HBA_VA + 0x04
PORT_SCR_STAT = PORT0_VA + 0x28
PORT_SCR_CTL = PORT0_VA + 0x2C
EFUSE_WORD = RIU_BASE + (0x101F << 9) + (0x54 << 2)
EFUSE_FLAG = RIU_BASE + (0x101F << 9) + (0x55 << 2)
TRIM_BIAS = RIU_BASE + (0x143B << 9) + (0x50 << 2)
PHYA_RST = RIU_BASE + (0x143C << 9) + (0x44 << 2)

FMT_RE = re.compile(r'%(0?)(\d*)([duxXs])')


def s32(v):
    return v - (1 << 32) if v & 0x80000000 else v


def fmt_c(m, fmt_bytes, args, reg_count=0):
    """Format a C printf string from ARM EABI register + stack arguments."""
    fmt = fmt_bytes.decode('latin1')
    out = []
    pos = 0
    ai = 0

    def next_arg():
        nonlocal ai
        if ai < len(args):
            v = args[ai]
        else:
            v = m.stack_arg(ai - len(args))
        ai += 1
        return v

    for match in FMT_RE.finditer(fmt):
        out.append(fmt[pos:match.start()])
        zero, width, spec = match.groups()
        v = next_arg()
        w = int(width) if width else 0
        if spec == 's':
            s = m.cstr(v).decode('latin1') if v else '(null)'
        elif spec == 'd':
            s = f'{s32(v):{"0" if zero else ""}{w}d}' if w else str(s32(v))
        elif spec == 'u':
            s = f'{v & 0xFFFFFFFF:{"0" if zero else ""}{w}d}' if w else str(v & 0xFFFFFFFF)
        elif spec == 'x':
            s = f'{v & 0xFFFFFFFF:{"0" if zero else ""}{w}x}' if w else f'{v & 0xFFFFFFFF:x}'
        elif spec == 'X':
            s = f'{v & 0xFFFFFFFF:{"0" if zero else ""}{w}X}' if w else f'{v & 0xFFFFFFFF:X}'
        else:
            s = match.group(0)
        out.append(s)
        pos = match.end()
    out.append(fmt[pos:])
    return ''.join(out)


class SataEnv:
    """Emulated Linux 4.9.227 + SigmaStar Mercury6 RIU/AHCI environment for one .ko."""

    def __init__(self, ko_path, cfg=None):
        self.L = L = klayout.load(ko_path, 'sata')
        self.cfg = cfg or {}
        self.events = []
        self.logs = []
        self.mmio_writes = []
        self.touched_addrs = set()
        self.delays = []
        self.clk_events = []
        self.lib_clks = []
        self.lib_clks_on = False
        self.host_reset_left = self.cfg.get('host_reset_polls', 0)
        self.ahci_en_attempt = self.cfg.get('ahci_en_attempt', 1)
        self.ahci_en_tries = 0
        self.ssts_seq = list(self.cfg.get('ssts_seq', [0] * 5))
        self.devm_alloc_n = 0
        self.kmalloc_n = 0
        self.dma_alloc_n = 0
        self.registered_drv = 0
        self.init_host_args = None
        self.sysfs_attrs = {}
        self.removed_attrs = []
        self.fis_calls = []
        self.miu_calls = []
        self.cmd_slot_calls = []
        self.clk_handles = {}
        self.devres_actions = []
        self.hpriv_addr = 0
        self.host_addr = 0
        self.sysfs_dev_addr = 0x5F001000
        self.sysfs_class_addr = 0x5F000100
        self.dt_node_addr = 0x5F000200
        self.dt_dev_addr = 0x5F000300

        handlers = {
            '__platform_driver_register': self._platform_driver_register,
            'platform_driver_unregister': self._platform_driver_unregister,
            'devm_add_action': self._devm_add_action,
            '__devm_add_action': self._devm_add_action,
            'devm_kmalloc': self._devm_kmalloc,
            'devm_kfree': self._devm_kfree,
            '__kmalloc': self._kmalloc,
            'kfree': self._kfree,
            'dmam_alloc_coherent': self._dmam_alloc_coherent,
            'memset': self._memset,
            'memcpy': self._memcpy,
            'strcpy': self._strcpy,
            'snprintf': self._snprintf,
            'scnprintf': self._scnprintf,
            'CamOsSnprintf': self._snprintf,
            'sscanf': self._sscanf,
            'printk': self._printk,
            '_printk': self._printk,
            'arm_heavy_mb': lambda m, a: 0,
            '_dev_info': self._dev_info,
            'dev_warn': self._dev_warn,
            'dev_driver_string': self._dev_driver_string,
            'of_match_node': self._of_match_node,
            'of_find_compatible_node': self._of_find_compatible_node,
            'of_find_device_by_node': self._of_find_device_by_node,
            'of_property_read_variable_u32_array': self._of_read_u32_array,
            'platform_get_resource_byname': self._platform_get_resource_byname,
            'devm_ioremap_resource': self._devm_ioremap_resource,
            'of_clk_get_parent_count': self._of_clk_get_parent_count,
            'of_clk_get': self._of_clk_get,
            '__clk_get_hw': self._clk_get_hw,
            'clk_hw_get_parent_by_index': self._clk_hw_get_parent_by_index,
            'clk_set_parent': self._clk_set_parent,
            'clk_prepare': self._clk_prepare,
            'clk_enable': self._clk_enable,
            'clk_disable': self._clk_disable,
            'clk_unprepare': self._clk_unprepare,
            'clk_put': self._clk_put,
            'ahci_platform_get_resources': self._ahci_get_resources,
            'ahci_platform_enable_resources': self._ahci_enable_resources,
            'ahci_platform_disable_resources': self._ahci_disable_resources,
            'ahci_platform_init_host': self._ahci_init_host,
            'ahci_platform_suspend': self._ahci_suspend,
            'ahci_platform_resume': self._ahci_resume,
            'ahci_platform_suspend_host': self._ahci_suspend_host,
            'ahci_platform_resume_host': self._ahci_resume_host,
            'ahci_port_resume': self._ahci_port_resume,
            'ahci_fill_cmd_slot': self._ahci_fill_cmd_slot,
            'ata_tf_to_fis': self._ata_tf_to_fis,
            'ata_platform_remove_one': self._ata_platform_remove_one,
            'sg_next': self._sg_next,
            'Chip_Phys_to_MIU': self._chip_phys_to_miu,
            'alloc_chrdev_region': self._alloc_chrdev_region,
            'unregister_chrdev_region': self._unregister_chrdev_region,
            'msys_get_sysfs_class': self._msys_get_sysfs_class,
            'device_create': self._device_create,
            'device_destroy': self._device_destroy,
            'device_create_file': self._device_create_file,
            'device_remove_file': self._device_remove_file,
            'msleep': self._msleep,
            '__const_udelay': self._const_udelay,
            '__pdata_exit': self._pdata_exit,
        }
        data = {
            'arm_delay_ops': 16,
            'ahci_ops': 256,
            'ahci_platform_ops': 256,
            'ahci_shost_attrs': 16,
            'ahci_sdev_attrs': 16,
            'ahci_shost_groups': 16,
            'ahci_sdev_groups': 16,
            '__this_module': 64,
        }
        self.ko = Ko(ko_path, handlers, data=data)
        self.ko.u.mem_map(RIU_BASE, RIU_SIZE)

        # Wire arm_delay_ops.const_udelay (+4) to synthetic Thumb stub
        udelay_stub = self.ko.add_stub('__const_udelay')
        self.ko.write(self.ko.syms['arm_delay_ops'] + 4, struct.pack('<I', udelay_stub))
        self.pdata_exit_stub = self.ko.add_stub('__pdata_exit')

        # Pre-seed RIU registers (initial values + eFuse)
        for addr, val in self.cfg.get('init_regs16', {}).items():
            self.ko.write(addr, struct.pack('<H', val & 0xFFFF))
        for addr, val in self.cfg.get('init_regs32', {}).items():
            self.ko.write(addr, struct.pack('<I', val & 0xFFFFFFFF))
        if 'efuse_word' in self.cfg:
            self.ko.write(EFUSE_WORD, struct.pack('<H', self.cfg['efuse_word'] & 0xFFFF))
        if 'efuse_flag' in self.cfg:
            self.ko.write(EFUSE_FLAG, struct.pack('<H', self.cfg['efuse_flag'] & 0xFFFF))

        self.ko.u.hook_add(UC_HOOK_MEM_WRITE, self._on_mmio_write, begin=RIU_BASE, end=RIU_BASE + RIU_SIZE - 1)
        self.ko.u.hook_add(UC_HOOK_MEM_READ, self._on_mmio_read, begin=RIU_BASE, end=RIU_BASE + RIU_SIZE - 1)

        self.drv_name_buf = self.ko.alloc(b'ahci_sstar\0')
        self.ko.call('init_module', [])
        drv = self.registered_drv
        self.probe_fn = self.ko.u32(drv + L['PDRV_PROBE'])
        self.remove_fn = self.ko.u32(drv + L['PDRV_REMOVE'])
        self.drv_name = self.ko.cstr(self.ko.u32(drv + L['PDRV_NAME'])).decode('latin1')
        self.of_table = self.ko.u32(drv + L['PDRV_OF_MATCH'])
        self.pm_ops = self.ko.u32(drv + L['PDRV_PM'])
        self.suspend_fn = self.ko.u32(self.pm_ops + L['PM_SUSPEND']) if self.pm_ops else 0
        self.resume_fn = self.ko.u32(self.pm_ops + L['PM_RESUME']) if self.pm_ops else 0

    def remove(self, pdev):
        """The platform driver's remove; on 7.3 it returns nothing, taken as 0."""
        rc = s32(self.ko.call(self.remove_fn, [pdev]))
        return rc if self.L['RELEASE'] == '4.9.227' else 0

    def reset_trace(self):
        self.events.clear()
        self.logs.clear()
        self.mmio_writes.clear()
        self.touched_addrs.clear()
        self.delays.clear()
        self.clk_events.clear()
        self.fis_calls.clear()
        self.miu_calls.clear()
        self.cmd_slot_calls.clear()
        self.removed_attrs.clear()

    def reg_snapshot(self):
        """Final 16-bit/32-bit state of every MMIO address touched during the test."""
        snap = {}
        for addr in sorted(self.touched_addrs):
            if addr >= HBA_VA:
                a4 = addr & ~3
                snap[a4] = struct.unpack('<I', self.ko.read(a4, 4))[0]
            else:
                a2 = addr & ~1
                snap[a2] = struct.unpack('<H', self.ko.read(a2, 2))[0]
        return snap

    def _on_mmio_write(self, u, access, addr, size, value, _):
        mask = (1 << (size * 8)) - 1
        val = value & mask
        self.mmio_writes.append((addr, size, val))
        self.touched_addrs.add(addr)
        if addr == HOST_CTL:
            self.events.append(('host_ctl', size, val))
            if val & 1:
                # Reset initiated
                self.host_reset_left = self.cfg.get('host_reset_polls', 0)
            if val & 0x80000000:
                self.ahci_en_tries += 1
        elif addr == HBA_VA + 0x0C:
            self.events.append(('ports_impl', val))
        elif addr == PORT_SCR_CTL:
            self.events.append(('sctl', val))
        elif addr == PHYA_RST:
            self.events.append(('phya_rst', val & 1))

    def _on_mmio_read(self, u, access, addr, size, value, _):
        if addr == HOST_CTL:
            cur = struct.unpack('<I', u.mem_read(HOST_CTL, 4))[0]
            if cur & 1:
                if self.host_reset_left > 0:
                    self.host_reset_left -= 1
                else:
                    u.mem_write(HOST_CTL, struct.pack('<I', cur & ~1))
            elif (cur & 0x80000000) and self.ahci_en_tries < self.ahci_en_attempt:
                u.mem_write(HOST_CTL, struct.pack('<I', cur & ~0x80000000))
        elif addr == PORT_SCR_STAT:
            v = self.ssts_seq.pop(0) if self.ssts_seq else 0
            u.mem_write(PORT_SCR_STAT, struct.pack('<I', v))

    # ---- Kernel API stubs ----

    def _platform_driver_register(self, m, a):
        self.registered_drv = a[0]
        self.events.append(('platform_driver_register',))
        return 0

    def _platform_driver_unregister(self, m, a):
        self.events.append(('platform_driver_unregister', a[0] == self.registered_drv))
        return 0

    def _devm_add_action(self, m, a):
        if self.cfg.get('fail_devm_action'):
            return -12 & 0xFFFFFFFF
        self.devres_actions.append((a[1], a[2]))
        return 0

    def release_devres(self):
        while self.devres_actions:
            fn, data = self.devres_actions.pop()
            self.ko.call(fn, [data])

    def _devm_kmalloc(self, m, a):
        self.devm_alloc_n += 1
        if self.cfg.get('fail_devm_kmalloc') == self.devm_alloc_n:
            return 0
        return m.alloc(bytes(a[1]))

    def _devm_kfree(self, m, a):
        self.events.append(('devm_kfree',))
        return 0

    def _kmalloc(self, m, a):
        self.kmalloc_n += 1
        if self.cfg.get('fail_kmalloc') == self.kmalloc_n:
            return 0
        return m.alloc(bytes(a[0]))

    def _kfree(self, m, a):
        return 0

    def _dmam_alloc_coherent(self, m, a):
        self.dma_alloc_n += 1
        if self.cfg.get('fail_dma_alloc'):
            return 0
        size, dma_ptr = a[1], a[2]
        buf = m.alloc(bytes(size), align=4096)
        phys = self.cfg.get('dma_phys', 0x24000000)
        m.write(dma_ptr, struct.pack('<I', phys))
        self.events.append(('dmam_alloc_coherent', size, phys))
        return buf

    def _memset(self, m, a):
        m.write(a[0], bytes([a[1] & 0xFF]) * a[2])
        return a[0]

    def _memcpy(self, m, a):
        m.write(a[0], m.read(a[1], a[2]))
        return a[0]

    def _strcpy(self, m, a):
        s = m.cstr(a[1]) + b'\0'
        m.write(a[0], s)
        return a[0]

    def _snprintf(self, m, a):
        buf, size, fmt_p = a[0], a[1], a[2]
        s = fmt_c(m, m.cstr(fmt_p), [a[3]]).encode('latin1')
        if size > 0:
            clip = s[:size - 1]
            m.write(buf, clip + b'\0')
        return len(s)

    def _scnprintf(self, m, a):
        n = self._snprintf(m, a)
        return min(n, a[1] - 1) if a[1] > 0 else 0

    def _sscanf(self, m, a):
        text = m.cstr(a[0]).decode('latin1')
        fmt = m.cstr(a[1]).decode('latin1').strip()
        specs = fmt.split()
        ptrs = [a[2], a[3]]
        for i in range(len(specs) - 2):
            ptrs.append(m.stack_arg(i))
        tokens = text.split()
        matched = 0
        for i, sp in enumerate(specs):
            if i >= len(tokens):
                break
            if sp == '%d':
                mo = re.match(r'^([+-]?\d+)', tokens[i])
                if not mo:
                    break
                val = int(mo.group(1), 10) & 0xFFFFFFFF
                m.write(ptrs[i], struct.pack('<I', val))
                matched += 1
        return matched

    def _printk(self, m, a):
        s = fmt_c(m, m.cstr(a[0]), a[1:4])
        self.logs.append(s)
        return len(s)

    def _dev_info(self, m, a):
        self.events.append(('dev_info',))
        return 0

    def _dev_warn(self, m, a):
        self.events.append(('dev_warn',))
        return 0

    def _dev_driver_string(self, m, a):
        return self.drv_name_buf

    def _of_match_node(self, m, a):
        return a[0]

    def _of_find_compatible_node(self, m, a):
        compat = m.cstr(a[2]).decode('latin1')
        if self.cfg.get('no_dt_node') or compat != 'sstar,sata':
            return 0
        return self.dt_node_addr

    def _of_find_device_by_node(self, m, a):
        if self.cfg.get('no_dt_dev') or a[0] == 0:
            return 0
        return self.dt_dev_addr

    def _of_read_u32_array(self, m, a):
        prop = m.cstr(a[1]).decode('latin1')
        out_ptr, sz_min = a[2], a[3]
        dt = self.cfg.get('dt', {})
        if prop not in dt:
            return (-22) & 0xFFFFFFFF
        vals = dt[prop]
        if isinstance(vals, int):
            vals = [vals]
        if len(vals) < sz_min:
            return (-75) & 0xFFFFFFFF
        for i in range(sz_min):
            m.write(out_ptr + 4 * i, struct.pack('<I', vals[i] & 0xFFFFFFFF))
        return sz_min

    def _platform_get_resource_byname(self, m, a):
        name = m.cstr(a[2]).decode('latin1')
        if name == 'ahci_port0':
            return 0x5E000010
        if name == 'ahci_misc':
            return 0x5E000020
        return 0

    def _devm_ioremap_resource(self, m, a):
        res = a[1]
        if res == 0x5E000010:
            if self.cfg.get('fail_ioremap_port0'):
                return (-12) & 0xFFFFFFFF
            return self.cfg.get('port0_va', PORT0_VA)
        if res == 0x5E000020:
            if self.cfg.get('fail_ioremap_misc'):
                return (-12) & 0xFFFFFFFF
            return self.cfg.get('misc_va', MISC_VA)
        return (-22) & 0xFFFFFFFF

    def _of_clk_get_parent_count(self, m, a):
        return self.cfg.get('clk_count', 4)

    def _of_clk_get(self, m, a):
        idx = a[1]
        if self.cfg.get('fail_clk_get') == idx:
            return (-2) & 0xFFFFFFFF
        h = m.alloc(struct.pack('<II', idx, 0))
        self.clk_handles[h] = idx
        self.clk_events.append(('get', idx))
        return h

    def _clk_get_hw(self, m, a):
        idx = self.clk_handles.get(a[0], -1)
        return m.alloc(struct.pack('<II', 0, 0x5C000000 + idx))

    def _clk_hw_get_parent_by_index(self, m, a):
        pclk = m.u32(a[0] + 4)
        idx = pclk - 0x5C000000
        if self.cfg.get('fail_clk_parent') == idx:
            pclk = (-2) & 0xFFFFFFFF
        return m.alloc(struct.pack('<II', 0, pclk))

    def _clk_set_parent(self, m, a):
        idx = self.clk_handles.get(a[0], -1)
        self.clk_events.append(('set_parent', idx))
        return (-5 & 0xFFFFFFFF) if self.cfg.get('fail_clk_set_parent') == idx else 0

    def _clk_prepare(self, m, a):
        idx = self.clk_handles.get(a[0], -1)
        self.clk_events.append(('prepare', idx))
        return (-5 & 0xFFFFFFFF) if self.cfg.get('fail_clk_prepare') == idx else 0

    def _clk_enable(self, m, a):
        idx = self.clk_handles.get(a[0], -1)
        self.clk_events.append(('enable', idx))
        return (-5 & 0xFFFFFFFF) if self.cfg.get('fail_clk_enable') == idx else 0

    def _clk_disable(self, m, a):
        idx = self.clk_handles.get(a[0], -1)
        self.clk_events.append(('disable', idx))
        return 0

    def _clk_unprepare(self, m, a):
        idx = self.clk_handles.get(a[0], -1)
        self.clk_events.append(('unprepare', idx))
        return 0

    def _clk_put(self, m, a):
        idx = self.clk_handles.get(a[0], 'err')
        self.clk_events.append(('put', idx))
        return 0

    def _ahci_get_resources(self, m, a):
        """libahci takes the DT clocks into its resources (4.9: clks[] to the first NULL; 7.3: a clk_bulk_data array)."""
        if self.cfg.get('fail_get_resources'):
            return (-12) & 0xFFFFFFFF
        L = self.L
        self.hpriv_addr = m.alloc(bytes(L['HPRIV_SIZE']))
        m.write(self.hpriv_addr + L['HPRIV_MMIO_OFF'], struct.pack('<I', HBA_VA))
        self.lib_clks = []
        for idx in range(self.cfg.get('clk_count', 4)):
            h = m.alloc(struct.pack('<II', idx, 0))
            self.clk_handles[h] = idx
            self.lib_clks.append(h)
        if L['HPRIV_NCLKS_OFF'] < 0:
            m.write(self.hpriv_addr + L['HPRIV_CLKS_OFF'], b''.join(struct.pack('<I', h) for h in self.lib_clks))
        else:
            bulk = m.alloc(b''.join(struct.pack('<II', 0, h) for h in self.lib_clks) or bytes(8))
            m.write(self.hpriv_addr + L['HPRIV_CLKS_OFF'], struct.pack('<I', bulk))
            m.write(self.hpriv_addr + L['HPRIV_NCLKS_OFF'], struct.pack('<I', len(self.lib_clks)))
        return self.hpriv_addr

    def _lib_clocks_on(self):
        """libahci's ahci_platform_enable_clks: prepare and enable each, the ones before a failure undone."""
        for n, h in enumerate(self.lib_clks):
            idx = self.clk_handles[h]
            for act, key in (('prepare', 'fail_clk_prepare'), ('enable', 'fail_clk_enable')):
                failed = self.cfg.get(key) == idx
                self.clk_events.append((act + ('_failed' if failed else ''), idx))
                if failed:
                    if act == 'enable':
                        self.clk_events.append(('unprepare', idx))
                    for h2 in reversed(self.lib_clks[:n]):
                        self.clk_events += [('disable', self.clk_handles[h2]), ('unprepare', self.clk_handles[h2])]
                    return -5
        self.lib_clks_on = True
        return 0

    def _lib_clocks_off(self):
        if self.lib_clks_on:
            for h in reversed(self.lib_clks):
                self.clk_events += [('disable', self.clk_handles[h]), ('unprepare', self.clk_handles[h])]
            self.lib_clks_on = False

    def _ahci_enable_resources(self, m, a):
        self.events.append(('ahci_enable_resources', a[0] == self.hpriv_addr))
        rc = self.cfg.get('fail_enable_resources', 0) or self._lib_clocks_on()
        return rc & 0xFFFFFFFF

    def _ahci_disable_resources(self, m, a):
        self.events.append(('ahci_disable_resources',))
        self._lib_clocks_off()
        return 0

    def _ahci_init_host(self, m, a):
        pdev, hpriv, pi, sht = a
        self.init_host_args = (pdev, hpriv, pi, sht)
        self.events.append(('ahci_init_host',))
        rc = self.cfg.get('fail_init_host', 0)
        if rc == 0:
            self.host_addr = m.alloc(bytes(0x40))
            L = self.L
            m.write(self.host_addr + L['HOST_DEV_OFF'], struct.pack('<I', pdev + L['PDEV_DEV_OFF']))
            m.write(self.host_addr + L['HOST_NPORTS_OFF'], struct.pack('<I', 1))
            m.write(self.host_addr + L['HOST_PRIV_OFF'], struct.pack('<I', hpriv))
            m.write(pdev + L['PDEV_DEV_OFF'] + L['DEV_DRVDATA_OFF'], struct.pack('<I', self.host_addr))
        return rc & 0xFFFFFFFF

    def _ahci_suspend(self, m, a):
        self.events.append(('ahci_suspend',))
        return self.cfg.get('suspend_rc', 0) & 0xFFFFFFFF

    def _ahci_suspend_host(self, m, a):
        self.events.append(('ahci_suspend_host',))
        return self.cfg.get('suspend_rc', 0) & 0xFFFFFFFF

    def _ahci_resume_host(self, m, a):
        self.events.append(('ahci_resume_host',))
        return self.cfg.get('resume_rc', 0) & 0xFFFFFFFF

    def _ahci_resume(self, m, a):
        self.events.append(('ahci_resume',))
        return self.cfg.get('resume_rc', 0) & 0xFFFFFFFF

    def _ahci_port_resume(self, m, a):
        self.events.append(('ahci_port_resume',))
        return self.cfg.get('port_resume_rc', 0) & 0xFFFFFFFF

    def _ahci_fill_cmd_slot(self, m, a):
        self.cmd_slot_calls.append((a[1], a[2]))
        return 0

    def _ata_tf_to_fis(self, m, a):
        tf_p, pmp, is_cmd, buf_p = a
        tf_bytes = m.read(tf_p, 0x18)
        self.fis_calls.append((tf_bytes, pmp & 0xFF, is_cmd & 0xFF))
        # Write recognizable FIS marker into cmd_tbl[0..19]
        m.write(buf_p, struct.pack('<BBBB', 0x27, (is_cmd & 1) << 7 | (pmp & 0xF), tf_bytes[0], tf_bytes[4]) + bytes(16))
        return 0

    def _ata_platform_remove_one(self, m, a):
        self.events.append(('ata_platform_remove_one',))
        self._lib_clocks_off()	# the host's devres release runs libahci's host stop: its resources off
        return self.cfg.get('remove_rc', 0) & 0xFFFFFFFF

    def _sg_next(self, m, a):
        # Scatterlist array: 16 bytes per entry (page_link, offset, length, dma_address)
        return a[0] + 16

    def _chip_phys_to_miu(self, m, a):
        phys = (a[0] & 0xFFFFFFFF) | ((a[1] & 0xFFFFFFFF) << 32)
        self.miu_calls.append(phys)
        miu = (phys - 0x20000000) & 0xFFFFFFFF if phys >= 0x20000000 else (0xE0000000 + phys) & 0xFFFFFFFF
        return (miu, 0)

    def _alloc_chrdev_region(self, m, a):
        dev_ptr, first, cnt, name_p = a
        name = m.cstr(name_p).decode('latin1')
        self.events.append(('alloc_chrdev_region', first, cnt, name))
        if self.cfg.get('fail_chrdev'):
            return (-16) & 0xFFFFFFFF
        devt = (240 << 20) | 3  # major 240, minor 3 -> MKDEV(240, 0) = 240 << 20
        m.write(dev_ptr, struct.pack('<I', devt))
        return 0

    def _unregister_chrdev_region(self, m, a):
        self.events.append(('unregister_chrdev_region', a[0], a[1]))
        return 0

    def _msys_get_sysfs_class(self, m, a):
        return self.sysfs_class_addr

    def _device_create(self, m, a):
        cls, parent, devt, drvdata = a
        fmt_p = m.stack_arg(0)
        name = m.cstr(fmt_p).decode('latin1')
        self.events.append(('device_create', cls == self.sysfs_class_addr, parent, devt, drvdata, name))
        if self.cfg.get('fail_device_create'):
            return -12 & 0xFFFFFFFF
        return self.sysfs_dev_addr

    def _device_destroy(self, m, a):
        self.events.append(('device_destroy', a[0] == self.sysfs_class_addr, a[1]))
        return 0

    def _device_create_file(self, m, a):
        dev_p, attr_p = a[0], a[1]
        name = m.cstr(m.u32(attr_p + 0)).decode('latin1')
        mode = struct.unpack('<H', m.read(attr_p + 4, 2))[0]
        show_fn = m.u32(attr_p + 8)
        store_fn = m.u32(attr_p + 12)
        self.events.append(('device_create_file', dev_p == self.sysfs_dev_addr, name, mode))
        if self.cfg.get('fail_device_file') == name:
            return -12 & 0xFFFFFFFF
        self.sysfs_attrs[name] = (mode, show_fn, store_fn, attr_p)
        return 0

    def _device_remove_file(self, m, a):
        dev_p, attr_p = a[0], a[1]
        name = m.cstr(m.u32(attr_p + 0)).decode('latin1')
        self.sysfs_attrs.pop(name, None)
        self.removed_attrs.append((dev_p == self.sysfs_dev_addr, name))
        self.events.append(('device_remove_file', dev_p == self.sysfs_dev_addr, name))
        return 0

    def _msleep(self, m, a):
        self.delays.append(('msleep', a[0]))
        self.events.append(('msleep', a[0]))
        return 0

    def _const_udelay(self, m, a):
        self.delays.append(('udelay_mult', a[0]))
        self.events.append(('udelay_mult', a[0]))
        return 0

    def _pdata_exit(self, m, a):
        self.events.append(('pdata_exit', a[0]))
        return 0

    # ---- High-level driver helpers ----

    def make_pdev(self):
        pdev = self.ko.alloc(bytes(self.L['PDEV_SIZE']))
        self.ko.write(pdev + self.L['PDEV_DEV_OFF'] + self.L['DEV_OFNODE_OFF'], struct.pack('<I', self.dt_node_addr))
        return pdev

    def run_probe(self):
        pdev = self.make_pdev()
        rc = s32(self.ko.call(self.probe_fn, [pdev]))
        priv_info = None
        init_info = None
        if self.hpriv_addr:
            hflags = self.ko.u32(self.hpriv_addr + self.L['HPRIV_FLAGS_OFF'])
            priv_p = self.ko.u32(self.hpriv_addr + self.L['HPRIV_PDATA_OFF'])
            if priv_p:
                # the record's fields the kernel's own SATA hooks read; the rest is each driver's own
                priv_info = {
                    'hflags': hflags,
                    'hd_link': self.ko.u32(priv_p + 0x24),
                    'phy_mode': self.ko.u32(priv_p + 0x28),
                    'first_oob': self.ko.u32(priv_p + 0x2C),
                    'ssc_en': self.ko.read(priv_p + 0x30, 1)[0],
                }
        if self.init_host_args:
            _, _, pi, sht = self.init_host_args
            L, u32 = self.L, self.ko.u32
            pi_flags, pi_lflags, pio, mwdma, udma, pops = (u32(pi + L[k]) for k in (
                'PI_FLAGS', 'PI_LFLAGS', 'PI_PIO', 'PI_MWDMA', 'PI_UDMA', 'PI_OPS'))
            sht_name = self.ko.cstr(u32(sht + L['SHT_NAME'])).decode('latin1')
            sht_proc = self.ko.cstr(u32(sht + L['SHT_PROC'])).decode('latin1')
            can_q, this_id = s32(u32(sht + L['SHT_CANQ'])), s32(u32(sht + L['SHT_THIS_ID']))
            sg_tbl, sg_prot = u32(sht + L['SHT_SG']) & 0xFFFF, u32(sht + L['SHT_SG_PROT']) & 0xFFFF
            max_sec, dma_bnd = u32(sht + L['SHT_MAX_SEC']), u32(sht + L['SHT_DMA_BND'])
            init_info = {
                'pi': (pi_flags, pi_lflags, pio, mwdma, udma),
                'sht': (sht_name, sht_proc, can_q, this_id, sg_tbl, sg_prot, max_sec, dma_bnd),
                'pops_inherits_libahci': self.ko.u32(pops + L['OPS_INHERITS']) in (self.ko.syms.get('ahci_ops'),
                                                                     self.ko.syms.get('ahci_platform_ops')),
            }
            self.port_ops = pops
        if rc:
            self.release_devres()
        return pdev, rc, priv_info, init_info

    def get_port_ops(self):
        pops = self.port_ops
        return {
            'qc_prep': self.ko.u32(pops + self.L['OPS_QC_PREP']),
            'port_start': self.ko.u32(pops + self.L['OPS_PORT_START']),
            'host_stop': self.ko.u32(pops + self.L['OPS_HOST_STOP']),
            'inherits': self.ko.u32(pops + self.L['OPS_INHERITS']),
        }

    def host_stop(self):
        """The port operations' host_stop; one inherited from ahci_platform_ops is the kernel's
        (4.9.227 libahci_platform.c ahci_host_stop: the resources off), played here."""
        pops = self.get_port_ops()
        if pops['host_stop']:
            self.ko.call(pops['host_stop'], [self.host_addr])
        elif pops['inherits'] == self.ko.syms.get('ahci_platform_ops'):
            self.events.append(('ahci_disable_resources',))

    def sysfs_show(self, name):
        _, show_fn, _, attr_p = self.sysfs_attrs[name]
        buf = self.ko.alloc(bytes(4096))
        rc = s32(self.ko.call(show_fn, [self.sysfs_dev_addr, attr_p, buf]))
        out = self.ko.read(buf, max(rc, 0)).decode('latin1') if rc >= 0 else ''
        return rc, out

    def sysfs_store(self, name, text):
        _, _, store_fn, attr_p = self.sysfs_attrs[name]
        raw = text.encode('latin1')
        buf = self.ko.alloc(raw + b'\0')
        rc = s32(self.ko.call(store_fn, [self.sysfs_dev_addr, attr_p, buf, len(raw)]))
        return rc


# ---- Comparison runner ----

class Runner:
    def __init__(self, vendor_ko, ours_ko, verbose=False):
        self.vendor_ko = vendor_ko
        self.ours_ko = ours_ko
        self.verbose = verbose
        self.total = 0
        self.failed = 0

    def pair(self, cfg=None):
        return SataEnv(self.vendor_ko, cfg), SataEnv(self.ours_ko, cfg)

    def generation(self, name, vendor, ours, before, after):
        self.check(name + '/stock_generation', True, before in vendor[1])
        expected = vendor[1].replace(before, after)
        self.check(name + '/decided', (len(expected), expected), ours)

    def decided(self, name, vendor, ours, expected_vendor, expected_ours):
        self.check(name + '/stock', expected_vendor, vendor)
        self.check(name + '/decided', expected_ours, ours)

    def check(self, name, v_val, o_val):
        self.total += 1
        if v_val != o_val:
            self.failed += 1
            print(f'FAIL {name}:')
            print(f'  vendor: {v_val!r}')
            print(f'  ours:   {o_val!r}')
        elif self.verbose:
            print(f'PASS {name}')


def log_text(line):
    """A log line without its KERN_ level prefix."""
    return re.sub(r'^\x01.', '', line)


def err_lines(logs):
    """The KERN_ERR lines: the control files' help and their range messages."""
    return [l for l in logs if l.startswith('\x013')]


def dt_signal_lines(logs):
    return [log_text(l) for l in logs if log_text(l).startswith('[SATA] gen')]


def clocks_on(clk_events):
    """How many times each clock is on after the events."""
    n = {}
    for act, idx in clk_events:
        if act in ('enable', 'disable'):
            n[idx] = n.get(idx, 0) + (1 if act == 'enable' else -1)
    return n


def files_sorted(events):
    """The events with each run of control file creations or removals in name order (the order no one sees)."""
    out, i = [], 0
    while i < len(events):
        j = i
        while j < len(events) and events[j][0] == events[i][0] and events[i][0] in ('device_create_file', 'device_remove_file'):
            j += 1
        if j > i:
            out += sorted(events[i:j])
            i = j
        else:
            out.append(events[i])
            i += 1
    return out


def clocks_before_phy(events):
    """Stock's events with libahci's resources turned on where ours turns them on: as the PHY start begins, where
    stock's own clocks go on."""
    ev = [e for e in events if e[0] != 'ahci_enable_resources']
    on = [e for e in events if e[0] == 'ahci_enable_resources'][:1]
    at = next((i for i, e in enumerate(ev) if e[0] == 'phya_rst'), len(ev))
    return ev[:at] + on + ev[at:]


def trim_values(logs):
    """Extract the three boot-log trim values (SATA_TX_R50, SATA_RX_R50, SATA_TX_R50_IBIAS)."""
    out = []
    for line in logs:
        m = re.search(r'(SATA_(?:TX|RX)_R50(?:_IBIAS)?) trim[^=]*=(0x[0-9A-Fa-f]+)', line)
        if m:
            out.append((m.group(1), int(m.group(2), 16)))
    return out


def compare_trim(r, name, v, o, cfg, preserved_bias=0):
    vr, ours = v.reg_snapshot(), o.reg_snapshot()
    vt, ot = trim_values(v.logs), trim_values(o.logs)
    if cfg.get('efuse_flag') and TRIM_BIAS in vr:
        fuse = cfg['efuse_word']
        low = preserved_bias & 0x03ff
        r.decided(f'{name}/fused_bias', vr.pop(TRIM_BIAS), ours.pop(TRIM_BIAS),
                  low | (fuse & 0x3f00), low | (fuse & 0xfc00))
        r.decided(f'{name}/fused_tx_log', vt.pop(0), ot.pop(0),
                  ('SATA_TX_R50', (fuse >> 5) & 0x1f), ('SATA_TX_R50', fuse & 0x1f))
    r.check(f'{name}/regs', vr, ours)
    r.check(f'{name}/trim_logs', vt, ot)
    if not cfg.get('efuse_flag'):
        text = lambda logs: [log_text(l) for l in logs if 'rim' in l]
        r.check(f'{name}/trim_text', text(v.logs), text(o.logs))


def libahci_off(count):
    return [(action, i) for i in reversed(range(count)) for action in ('disable', 'unprepare')]


def clock_shutdown(count):
    return [(action, i) for i in reversed(range(count))
            for action in ('disable', 'unprepare', 'put')]


def check_probe_failures(r):
    # A clock that cannot start: ours stops with its error, the PHY isolated, no clock left on (libahci's
    # clocks: the parent ours sets, the prepare and enable libahci runs).
    for label, cfg, rc in [
        ('parent', {'fail_clk_parent': 0}, -6),
        ('set_parent', {'fail_clk_set_parent': 0}, -5),
        ('prepare', {'fail_clk_prepare': 0}, -5),
        ('enable', {'fail_clk_enable': 1}, -5),
    ]:
        v, o = r.pair(cfg)
        _, vr, _, _ = v.run_probe()
        _, ours, _, _ = o.run_probe()
        name = f'probe_clock_{label}'
        r.check(f'{name}/errno', rc, ours)
        r.check(f'{name}/host_init', None, o.init_host_args)
        r.check(f'{name}/clocks_off', True, all(n == 0 for n in clocks_on(o.clk_events).values()))
        r.check(f'{name}/reset_not_started', [], [e for e in o.events if e[0] == 'host_ctl'])
        r.check(f'{name}/isolated', 0x1000, o.reg_snapshot()[MISC_VA] & 0x1000)

    for label, cfg, vra, ora, vendor_stage, our_stage in [
        ('host_reset', {'host_reset_polls': 600}, 0, -110, 'device_create_file', 'ahci_disable_resources'),
        # nothing after the module's registration: ours takes its devres action before the start
        ('devres_action', {'fail_devm_action': True}, 0, -12, 'device_create_file', 'platform_driver_register'),
        # ours takes libahci's resources before the start
        ('get_resources', {'fail_get_resources': True}, -12, -12, 'ports_impl', 'platform_driver_register'),
        ('enable_resources', {'fail_enable_resources': -5}, -5, -5,
         'ahci_enable_resources', 'ahci_enable_resources'),
        ('init_host', {'fail_init_host': -19}, -19, -19, 'ahci_disable_resources', 'ahci_disable_resources'),
        ('chrdev', {'fail_chrdev': True}, 0, -16, 'device_create_file', 'ata_platform_remove_one'),
        ('device_create', {'fail_device_create': True}, 0, -12, 'device_create_file', 'ata_platform_remove_one'),
        ('device_file', {'fail_device_file': 'cts_pattern'}, 0, -12,
         'device_create_file', 'ata_platform_remove_one'),
    ]:
        v, o = r.pair(cfg)
        _, vr, _, _ = v.run_probe()
        _, ours, _, _ = o.run_probe()
        name = f'probe_fail_{label}'
        r.decided(f'{name}/errno', vr, ours, vra, ora)
        r.decided(f'{name}/last_stage', v.events[-1][0], o.events[-1][0], vendor_stage, our_stage)
        r.check(f'{name}/clocks_off', True, all(n == 0 for n in clocks_on(o.clk_events).values()))
        r.check(f'{name}/no_sysfs_files', {}, o.sysfs_attrs)
        control = [e[0] for e in o.events if e[0].startswith(('device_', 'unregister_chrdev'))]
        expected = {
            'device_create': ['device_create', 'unregister_chrdev_region'],
            'device_file': ['device_create'] + ['device_create_file'] * 2
                           + ['device_remove_file', 'device_destroy', 'unregister_chrdev_region'],
        }
        r.check(f'{name}/ctl_unwind', expected.get(label, []), control)
        if label == 'chrdev':
            r.check(f'{name}/stock_null_device_files', [False] * 4,
                    [e[1] for e in v.events if e[0] == 'device_create_file'])


def run_all(r):
    # 1. Module registration metadata
    v, o = r.pair()
    r.check('drv_meta',
            (v.drv_name, v.ko.cstr(v.of_table + v.L['OFID_COMPAT']), bool(v.probe_fn), bool(v.remove_fn), bool(v.suspend_fn), bool(v.resume_fn)),
            (o.drv_name, o.ko.cstr(o.of_table + o.L['OFID_COMPAT']), bool(o.probe_fn), bool(o.remove_fn), bool(o.suspend_fn), bool(o.resume_fn)))

    # 2. Full probe scenarios (DT, eFuse, clocks, reset, AHCI_EN, OOB voting, tuning)
    probe_cases = [
        ('probe_board_default', {
            'dt': {'phy_mode': 2, 'phy_setting': 0x4200, 'ssc_mode': 0,
                   'gen1_gen2_Vpp': [0xFF, 0xFF], 'gen3_de_emphasis': [0xFF, 0xFF, 0xFF]},
            'efuse_word': 0xCA52, 'efuse_flag': 1,
            'init_regs16': {TRIM_BIAS: 0x0105, RIU_BASE + (0x143A << 9): 0x1000, RIU_BASE + (0x000E << 9) + (0x3D << 2): 0x003F,
                            RIU_BASE + (0x1433 << 9) + (0x21 << 2): 0x0030, RIU_BASE + (0x143C << 9) + (0x30 << 2): 0x0005},
            'host_reset_polls': 2, 'ahci_en_attempt': 2,
            'ssts_seq': [0, 0, 0, 0, 0],
        }),
        ('probe_no_efuse_gen3_link', {
            'dt': {'phy_mode': 1, 'phy_setting': 0, 'ssc_mode': 1,
                   'gen1_gen2_Vpp': [2, 4], 'gen3_de_emphasis': [1, 2, 6]},
            'efuse_word': 0x0000, 'efuse_flag': 0,
            'host_reset_polls': 0, 'ahci_en_attempt': 1,
            'ssts_seq': [0x133, 0x133, 0x123, 0x133, 0x113],
        }),
        ('probe_efuse_all_ones_gen2_tie', {
            'dt': {'phy_mode': 0, 'phy_setting': 0x1234, 'ssc_mode': 0,
                   'gen1_gen2_Vpp': [4, 5], 'gen3_de_emphasis': [0, 0xFF, 7]},
            'efuse_word': 0xFFFF, 'efuse_flag': 1,
            'ssts_seq': [0x113, 0x123, 0x123, 0x113, 0x143],  # tie 2 vs 2 + strange spd=4
        }),
        ('probe_dt_missing_optional_props', {
            'dt': {},  # tests default phy_mode=2 and static {0xff, 0} initializer!
            'efuse_word': 0x5A3C, 'efuse_flag': 1,
            'ssts_seq': [0x103, 0x113, 0x113, 0x133, 0x133],  # tie G1 vs G3 -> G3 wins
        }),
        ('probe_invalid_phy_mode_and_deemph', {
            'dt': {'phy_mode': 9, 'phy_setting': 0x4200, 'ssc_mode': 0,
                   'gen1_gen2_Vpp': [5, 6], 'gen3_de_emphasis': [1, 3, 2]},
            'efuse_word': 0xA5C3, 'efuse_flag': 1,
            'ssts_seq': [0x113, 0x113, 0x113, 0x113, 0x113],
        }),
        ('probe_invalid_deemph_lvl', {
            'dt': {'phy_mode': 2, 'gen3_de_emphasis': [1, 1, 9]},
            'efuse_word': 0x1234, 'efuse_flag': 1,
            'ssts_seq': [0, 0, 0, 0, 0],
        }),
        ('probe_clk_count_zero', {
            'dt': {'phy_mode': 2, 'gen1_gen2_Vpp': [0xFF, 0xFF], 'gen3_de_emphasis': [0xFF, 0xFF, 0xFF]},
            'efuse_flag': 0, 'clk_count': 0,
            'ssts_seq': [0] * 5,
        }),
        ('probe_ahci_en_retries_exhausted', {
            'dt': {'phy_mode': 2, 'gen1_gen2_Vpp': [0xFF, 0xFF], 'gen3_de_emphasis': [0xFF, 0xFF, 0xFF]},
            'efuse_flag': 0, 'ahci_en_attempt': 99,
            'ssts_seq': [0] * 5,
        }),
        ('probe_fail_devm_kmalloc', {'fail_devm_kmalloc': 1}),
        ('probe_fail_ioremap_port0', {'fail_ioremap_port0': True}),
        ('probe_fail_ioremap_misc', {'fail_ioremap_misc': True}),
    ]

    for cname, cfg in probe_cases:
        v, o = r.pair(cfg)
        _, vrc, vpriv, vinit = v.run_probe()
        _, orc, opriv, oinit = o.run_probe()
        if vinit and o.L['RELEASE'] != '4.9.227':	# 7.3: libata's base template sets max_sectors (LBA48's)
            sht = vinit['sht']
            vinit = dict(vinit, sht=sht[:6] + (65535,) + sht[7:])
        r.check(f'{cname}/rc_priv_init', (vrc, vpriv, vinit), (orc, opriv, oinit))
        compare_trim(r, cname, v, o, cfg, cfg.get('init_regs16', {}).get(TRIM_BIAS, 0))
        r.check(f'{cname}/dt_signal_log', dt_signal_lines(v.logs), dt_signal_lines(o.logs))
        r.decided(f'{cname}/events', files_sorted(v.events), files_sorted(o.events),
                  files_sorted(v.events), clocks_before_phy(files_sorted(v.events)))
        if orc == 0:
            # stock turns each clock on itself and libahci again; ours leaves them to libahci, with the stock parent
            count = cfg.get('clk_count', 4)
            r.decided(f'{cname}/clocks_on', clocks_on(v.clk_events), clocks_on(o.clk_events),
                      {i: 2 for i in range(count)}, {i: 1 for i in range(count)})
            parents = lambda ev: sorted(i for a, i in ev if a == 'set_parent')
            r.check(f'{cname}/clock_parents', parents(v.clk_events), parents(o.clk_events))
            r.check(f'{cname}/parent_before_on', True,
                    all(o.clk_events.index(('set_parent', i)) < o.clk_events.index(('enable', i))
                        for i in range(count)))
    check_probe_failures(r)

    v, o = r.pair({'ssts_seq': [0x133] * 5})
    reprobe = []
    for env in (v, o):
        pdev, rc, priv, _ = env.run_probe()
        r.check('reprobe/first', (0, 3), (rc, priv['hd_link']))
        env.remove(pdev)
        env.release_devres()
        env.ssts_seq = [0x113] * 4 + [0]
        _, rc, priv, _ = env.run_probe()
        reprobe.append((rc, priv['hd_link'], env.sysfs_show('sata_dump')[1].splitlines()[1]))
    r.decided('reprobe/link_vote', *reprobe,
              (0, 3, 'link[0] = 1 ,link[1] = 4 ,link[2] = 0 ,link[3] = 5 ,'),
              (0, 1, 'link[0] = 1 ,link[1] = 4 ,link[2] = 0 ,link[3] = 0 ,'))

    # Keep the stock no-disk vote on a board that enables the device in DT.
    v, o = r.pair({'ssts_seq': [0] * 5})
    for env in (v, o):
        _, rc, priv, _ = env.run_probe()
        side = 'stock' if env is v else 'ours'
        sleeps = [ms for call, ms in env.delays if call == 'msleep' and ms == 500]
        ctl = [e[1] for e in env.events if e[0] == 'sctl']
        r.check(f'no_disk/{side}', (0, 0, [500] * 5, [0x31, 0x30] * 5),
                (rc, priv['hd_link'], sleeps, ctl))

    base_dt = {'dt': {'phy_mode': 2, 'gen1_gen2_Vpp': [0xFF, 0xFF], 'gen3_de_emphasis': [0xFF, 0xFF, 0xFF]}, 'efuse_flag': 0}
    # 3, 4: our port_start and qc_prep, on 4.9 only; on 7.3 libahci's own serve: none of ours in the operations
    v, o = r.pair({'dt': {'phy_mode': 2}, 'efuse_flag': 0})
    v.run_probe()
    o.run_probe()
    if o.L['RELEASE'] != '4.9.227':
        ops = o.get_port_ops()
        r.check('port_ops/libahci_own_on_7.3', (0, 0), (ops['port_start'], ops['qc_prep']))
    else:
        # 3. port_start (all combinations of n_ports, FBS cap, PMP, FBSCP, YES_FBS, failures)
        port_start_cases = [
            ('ps_1port_nofbs', 1, 0, 0, 0, 0, 0, {}),
            ('ps_2ports_nofbs', 2, 1, 0, 0, 0, 0, {}),
            ('ps_fbs_fbscp', 1, 0, 1 << 16, 1 << 19, 1 << 22, 0, {}),
            ('ps_fbs_forced', 1, 0, 1 << 16, 1 << 19, 0, 1 << 14, {}),
            ('ps_fbs_notcap', 1, 0, 1 << 16, 1 << 19, 0, 0, {}),
            ('ps_fail_pp', 1, 0, 0, 0, 0, 0, {'fail_devm_kmalloc': 2}),
            ('ps_fail_irqdesc', 2, 0, 0, 0, 0, 0, {'fail_devm_kmalloc': 3}),
            ('ps_fail_dma', 1, 0, 0, 0, 0, 0, {'fail_dma_alloc': True}),
        ]
        for cname, nports, port_no, cap, ap_flags, port_cmd, hflags, extra in port_start_cases:
            cfg = dict(base_dt, **extra)
            v, o = r.pair(cfg)
            v.run_probe()
            o.run_probe()
            v.reset_trace()
            o.reset_trace()
            res_pair = []
            for env in (v, o):
                pops = env.get_port_ops()
                env.ko.write(env.host_addr + env.L['HOST_NPORTS_OFF'], struct.pack('<I', nports))
                env.ko.write(env.hpriv_addr + env.L['HPRIV_CAP_OFF'], struct.pack('<I', cap))
                env.ko.write(env.hpriv_addr + env.L['HPRIV_FLAGS_OFF'], struct.pack('<I', hflags))
                env.ko.write(HBA_VA + 0x100 + port_no * 0x80 + 0x18, struct.pack('<I', port_cmd))
                ap = env.ko.alloc(bytes(env.L['AP_SIZE']))
                env.ko.write(ap + env.L['AP_FLAGS_OFF'], struct.pack('<I', ap_flags))
                env.ko.write(ap + env.L['AP_PORTNO_OFF'], struct.pack('<I', port_no))
                env.ko.write(ap + env.L['AP_HOST_OFF'], struct.pack('<I', env.host_addr))
                rc = s32(env.ko.call(pops['port_start'], [ap]))
                pp = env.ko.u32(ap + env.L['AP_PRIV_OFF'])
                pp_info = None
                if pp:
                    cmd_slot = env.ko.u32(pp + 0x04)
                    cmd_slot_dma = env.ko.u32(pp + 0x08)
                    cmd_tbl = env.ko.u32(pp + 0x0C)
                    cmd_tbl_dma = env.ko.u32(pp + 0x10)
                    rx_fis = env.ko.u32(pp + 0x14)
                    rx_fis_dma = env.ko.u32(pp + 0x18)
                    intr_mask = env.ko.u32(pp + 0x30)
                    fbs_sup = env.ko.read(pp + 0x34, 1)[0]
                    irq_p = env.ko.u32(pp + 0x17C)
                    irq_s = env.ko.cstr(irq_p).decode('latin1') if irq_p else None
                    pp_info = (cmd_slot_dma, rx_fis - cmd_slot, rx_fis_dma,
                               cmd_tbl - cmd_slot, cmd_tbl_dma, intr_mask, fbs_sup, irq_s)
                res_pair.append((rc, pp_info, list(env.events)))
            r.check(f'port_start/{cname}', res_pair[0], res_pair[1])

        # 4. qc_prep (ATA read/write, ATAPI with CDB, no-DMA, multi-SG, PMP, tags)
        qc_cases = [
            ('ata_nodma_rd', 0, 0x01, 0, 0, 0, [], b''),
            ('ata_dma_rd_1sg', 3, 0x06, 0x00, 0x02, 0, [(0x25001000, 512)], b''),
            ('ata_dma_wr_4sg', 15, 0x06, 0x08, 0x02, 2,
             [(0x25000000, 4096), (0x25002000, 8192), (0x26000000, 512), (0x27000100, 65536)], b''),
            ('atapi_rd_12cdb', 0, 0x08, 0x00, 0x02, 1, [(0x24008000, 2048)], bytes(range(12))),
            ('atapi_wr_16cdb', 31, 0x09, 0x08, 0x02, 5, [(0x24010000, 4096), (0x24011000, 4096)], bytes(range(0x10, 0x20))),
        ]
        v, o = r.pair(base_dt)
        v.run_probe()
        o.run_probe()
        for cname, tag, prot, tf_flags, qc_flags, pmp, sgs, cdb in qc_cases:
            v.reset_trace()
            o.reset_trace()
            res_pair = []
            for env in (v, o):
                pops = env.get_port_ops()
                ap = env.ko.alloc(bytes(env.L['AP_SIZE']))
                pp = env.ko.alloc(bytes(0x180))
                cmd_tbl_base = env.ko.alloc(bytes(32 * 0xB00))
                env.ko.write(pp + 0x0C, struct.pack('<I', cmd_tbl_base))
                env.ko.write(ap + env.L['AP_PRIV_OFF'], struct.pack('<I', pp))
                link = env.ko.alloc(struct.pack('<II', 0, pmp))
                dev = env.ko.alloc(bytes(0x200))
                env.ko.write(dev + env.L['DEV_LINK_OFF'], struct.pack('<I', link))
                env.ko.write(dev + env.L['DEV_CDBLEN_OFF'], struct.pack('<I', len(cdb)))
                sg_buf = env.ko.alloc(bytes(max(len(sgs), 1) * 16))
                for i, (addr, length) in enumerate(sgs):
                    env.ko.write(sg_buf + i * 16, struct.pack('<IIII', 0, 0, length, addr))
                qc = env.ko.alloc(bytes(0x100))
                env.ko.write(qc + env.L['QC_AP_OFF'], struct.pack('<II', ap, dev))
                env.ko.write(qc + env.L['QC_TF_FLAGS_OFF'], struct.pack('<I', tf_flags))
                env.ko.write(qc + env.L['QC_TF_PROT_OFF'], struct.pack('<B', prot))
                if cdb:
                    env.ko.write(qc + env.L['QC_CDB_OFF'], cdb)
                env.ko.write(qc + env.L['QC_FLAGS_OFF'], struct.pack('<III', qc_flags, tag, len(sgs)))
                env.ko.write(qc + env.L['QC_SG_OFF'], struct.pack('<I', sg_buf))
                env.ko.call(pops['qc_prep'], [qc])
                slot_tbl = env.ko.read(cmd_tbl_base + tag * 0xB00, 0x80 + len(sgs) * 16)
                high_offsets = [0x84 + i * 16 for i in range(len(sgs))]
                high_words = [struct.unpack_from('<I', slot_tbl, off)[0] for off in high_offsets]
                expected_calls = [addr for addr, _ in sgs]
                if env is v:
                    expected_calls = [word for addr in expected_calls for word in (addr, 0)]
                    expected_high = [0xe0000000] * len(sgs)
                else:
                    expected_high = [0] * len(sgs)
                side = 'stock' if env is v else 'decided'
                r.check(f'qc_prep/{cname}/{side}_miu_calls', expected_calls, env.miu_calls)
                r.check(f'qc_prep/{cname}/{side}_high_words', expected_high, high_words)
                table = bytearray(slot_tbl)
                for off in high_offsets:
                    struct.pack_into('<I', table, off, 0)
                res_pair.append((table, list(env.fis_calls), list(env.cmd_slot_calls)))
            r.check(f'qc_prep/{cname}', res_pair[0], res_pair[1])

    # 5. host_stop (pdata NULL, pdata->exit NULL, pdata->exit non-NULL)
    # a DT device has no platform data, so a legacy pdata->exit never runs on this SoC
    for cname, mode in [('no_pdata', 0), ('no_exit', 1)]:
        v, o = r.pair(base_dt)
        v.run_probe()
        o.run_probe()
        v.reset_trace()
        o.reset_trace()
        for env in (v, o):
            pops = env.get_port_ops()
            dev = env.ko.u32(env.host_addr + env.L['HOST_DEV_OFF'])
            if mode == 0:
                env.ko.write(dev + env.L['DEV_PDATA_OFF'], struct.pack('<I', 0))
            elif mode == 1:
                pd = env.ko.alloc(struct.pack('<II', 0, 0))
                env.ko.write(dev + env.L['DEV_PDATA_OFF'], struct.pack('<I', pd))
            else:
                pd = env.ko.alloc(struct.pack('<II', 0, env.pdata_exit_stub))
                env.ko.write(dev + env.L['DEV_PDATA_OFF'], struct.pack('<I', pd))
            env.host_stop()
        # Normalize pdata_exit arg (dev pointer) to bool
        ve = [(e[0], e[1] == v.ko.u32(v.host_addr + v.L['HOST_DEV_OFF'])) if e[0] == 'pdata_exit' else e for e in v.events]
        oe = [(e[0], e[1] == o.ko.u32(o.host_addr + o.L['HOST_DEV_OFF'])) if e[0] == 'pdata_exit' else e for e in o.events]
        r.check(f'host_stop/{cname}', ve, oe)

    # 6. Sysfs: sata_dump, test_gen, cts_pattern (all 3x5), de_emphasis (all en=0 3x8 & en=1 3x8)
    v, o = r.pair(dict(base_dt, ssts_seq=[0x113, 0x123, 0x133, 0x133, 0]))
    v.run_probe()
    o.run_probe()

    # sata_dump show & store
    r.check('sysfs/sata_dump_show', v.sysfs_show('sata_dump'), o.sysfs_show('sata_dump'))
    payload = '1\n'
    r.decided('sysfs/sata_dump_store', v.sysfs_store('sata_dump', payload),
              o.sysfs_store('sata_dump', payload), 0, len(payload))

    # initial show of de_emphasis, cts_pattern, test_gen
    for attr in ('de_emphasis', 'cts_pattern', 'test_gen'):
        v.reset_trace()
        o.reset_trace()
        r.check(f'sysfs/{attr}_show_init', v.sysfs_show(attr), o.sysfs_show(attr))
        r.check(f'sysfs/{attr}_show_init_log', err_lines(v.logs), err_lines(o.logs))

    # test_gen store & show (valid 0..2, invalid 3, -1, bad)
    for val in ('0', '1', '2', '3', '-1', 'abc'):
        v.reset_trace()
        o.reset_trace()
        r.check(f'sysfs/test_gen_store_{val}', v.sysfs_store('test_gen', val + '\n'), o.sysfs_store('test_gen', val + '\n'))
        r.check(f'sysfs/test_gen_regs_{val}', v.reg_snapshot(), o.reg_snapshot())
        r.check(f'sysfs/test_gen_show_{val}', v.sysfs_show('test_gen'), o.sysfs_show('test_gen'))
        r.check(f'sysfs/test_gen_log_{val}', err_lines(v.logs), err_lines(o.logs))

    # cts_pattern: all 3 test_gen x 5 patterns + invalid
    for gen in (0, 1, 2):
        v.sysfs_store('test_gen', f'{gen}\n')
        o.sysfs_store('test_gen', f'{gen}\n')
        for pat in ('0', '1', '2', '3', '4', '5', 'bad'):
            v.reset_trace()
            o.reset_trace()
            r.check(f'sysfs/cts_g{gen}_p{pat}_store',
                    v.sysfs_store('cts_pattern', pat + '\n'),
                    o.sysfs_store('cts_pattern', pat + '\n'))
            vr, ours = v.reg_snapshot(), o.reg_snapshot()
            if gen == 1 and pat == '1':
                regs = (RIU_BASE + (0x143c << 9) + (0x7c << 2),
                        RIU_BASE + (0x143c << 9) + (0x7d << 2),
                        RIU_BASE + (0x143c << 9) + (0x21 << 2))
                r.decided('sysfs/cts_gen2_mftp', tuple(vr.pop(a) for a in regs),
                          tuple(ours.pop(a) for a in regs),
                          (0x5555, 0x15, 0x205), (0x3333, 0x13, 0x105))
            r.check(f'sysfs/cts_g{gen}_p{pat}_regs', vr, ours)
            name = f'sysfs/cts_g{gen}_p{pat}_show'
            before, after = v.sysfs_show('cts_pattern'), o.sysfs_show('cts_pattern')
            if gen:
                rates = ('1.5Gbps', '3.0Gbps', '6.0Gbps')
                r.generation(name, before, after, rates[gen - 1], rates[gen])
            else:
                r.check(name, before, after)
            r.check(f'sysfs/cts_g{gen}_p{pat}_log', err_lines(v.logs), err_lines(o.logs))

    # de_emphasis: en=0 across all 3 gens x 8 levels, en=1 across all 3 dB x 8 levels, + invalid inputs
    for gen in (0, 1, 2):
        for lvl in range(8):
            v.sysfs_store('test_gen', f'{gen}\n')
            o.sysfs_store('test_gen', f'{gen}\n')
            v.reset_trace()
            o.reset_trace()
            s = f'0 0 {lvl}\n'
            r.check(f'sysfs/deemph_en0_g{gen}_l{lvl}_store', v.sysfs_store('de_emphasis', s), o.sysfs_store('de_emphasis', s))
            r.check(f'sysfs/deemph_en0_g{gen}_l{lvl}_regs', v.reg_snapshot(), o.reg_snapshot())
            name = f'sysfs/deemph_en0_g{gen}_l{lvl}_show'
            before, after = v.sysfs_show('de_emphasis'), o.sysfs_show('de_emphasis')
            if gen:
                r.generation(name, before, after, f'Gen{gen} Vppdiff', f'Gen{gen + 1} Vppdiff')
            else:
                r.check(name, before, after)
            r.check(f'sysfs/deemph_en0_g{gen}_l{lvl}_log', err_lines(v.logs), err_lines(o.logs))

    for db in (0, 1, 2):
        for lvl in range(8):
            v.reset_trace()
            o.reset_trace()
            s = f'1 {db} {lvl}\n'
            r.check(f'sysfs/deemph_en1_db{db}_l{lvl}_store', v.sysfs_store('de_emphasis', s), o.sysfs_store('de_emphasis', s))
            r.check(f'sysfs/deemph_en1_db{db}_l{lvl}_regs', v.reg_snapshot(), o.reg_snapshot())
            r.check(f'sysfs/deemph_en1_db{db}_l{lvl}_show', v.sysfs_show('de_emphasis'), o.sysfs_show('de_emphasis'))
            r.check(f'sysfs/deemph_en1_db{db}_l{lvl}_log', err_lines(v.logs), err_lines(o.logs))

    for bad in ('2 0 0\n', '-1 0 0\n', '1 3 0\n', '1 -2 0\n', '1 0 8\n', '1 0\n', 'xyz\n'):
        v.reset_trace()
        o.reset_trace()
        tag = bad.strip().replace(' ', '_')
        r.check(f'sysfs/deemph_bad_{tag}_store', v.sysfs_store('de_emphasis', bad), o.sysfs_store('de_emphasis', bad))
        r.check(f'sysfs/deemph_bad_{tag}_regs', v.reg_snapshot(), o.reg_snapshot())
        r.check(f'sysfs/deemph_bad_{tag}_log', err_lines(v.logs), err_lines(o.logs))

    # 7. suspend, resume, remove (rc=0 and rc=-EBUSY), cleanup_module
    for remove_rc in (0, -16):
        cfg = dict(base_dt, efuse_word=0xCA52, efuse_flag=1, remove_rc=remove_rc)
        v, o = r.pair(cfg)
        vpdev, _, _, _ = v.run_probe()
        opdev, _, _, _ = o.run_probe()

        # suspend
        v.reset_trace()
        o.reset_trace()
        vrc = s32(v.ko.call(v.suspend_fn, [vpdev + v.L['PDEV_DEV_OFF']]))
        orc = s32(o.ko.call(o.suspend_fn, [opdev + o.L['PDEV_DEV_OFF']]))
        # ours: libahci's host suspend, then its resources off, then the PHY; stock's ahci_platform_suspend is both
        expect = [e for v_e in v.events for e in
                  ([('ahci_suspend_host',), ('ahci_disable_resources',)] if v_e == ('ahci_suspend',) else [v_e])]
        r.decided(f'pm_suspend_rc{remove_rc}/rc_events', (vrc, v.events), (orc, o.events),
                  (0, v.events), (0, expect))
        r.check(f'pm_suspend_rc{remove_rc}/clks', libahci_off(4), o.clk_events)
        r.check(f'pm_suspend_rc{remove_rc}/stock_clks', clock_shutdown(4),
                [e for i in reversed(range(4)) for e in v.clk_events
                 if e[1] == i and e[0] in ('disable', 'unprepare', 'put')])
        r.check(f'pm_suspend_rc{remove_rc}/regs', v.reg_snapshot(), o.reg_snapshot())

        # resume
        v.reset_trace()
        o.reset_trace()
        vrc = s32(v.ko.call(v.resume_fn, [vpdev + v.L['PDEV_DEV_OFF']]))
        orc = s32(o.ko.call(o.resume_fn, [opdev + o.L['PDEV_DEV_OFF']]))
        # ours turns libahci's resources on as the PHY start begins, then resumes libahci's host
        at = next(i for i, e in enumerate(v.events) if e[0] == 'phya_rst')
        expect = [('ahci_resume_host',) if e == ('ahci_resume',) else e
                  for e in v.events[:at] + [('ahci_enable_resources', True)] + v.events[at:]]
        r.decided(f'pm_resume_rc{remove_rc}/rc_events', (vrc, v.events), (orc, o.events),
                  (0, v.events), (0, expect))
        r.check(f'pm_resume_rc{remove_rc}/clocks_on', {i: 1 for i in range(4)}, clocks_on(o.clk_events))
        compare_trim(r, f'pm_resume_rc{remove_rc}', v, o, cfg)

        # remove
        v.reset_trace()
        o.reset_trace()
        vrc = v.remove(vpdev)
        orc = o.remove(opdev)
        if o.L['RELEASE'] != '4.9.227':	# 7.3: remove returns nothing
            vrc = 0
        r.check(f'remove_rc{remove_rc}/rc_events', (vrc, files_sorted(v.events)), (orc, files_sorted(o.events)))
        o.release_devres()
        r.check(f'remove_rc{remove_rc}/clks', libahci_off(4), o.clk_events)

        # cleanup_module
        v.reset_trace()
        o.reset_trace()
        v.ko.call('cleanup_module', [])
        o.ko.call('cleanup_module', [])
        r.check(f'cleanup_rc{remove_rc}', v.events, o.events)


    alt_misc = MISC_VA + 0x100
    v, o = r.pair(dict(base_dt, misc_va=alt_misc))
    vpdev, _, _, _ = v.run_probe()
    opdev, _, _, _ = o.run_probe()
    v.reset_trace()
    o.reset_trace()
    vrc = s32(v.ko.call(v.suspend_fn, [vpdev + v.L['PDEV_DEV_OFF']]))
    orc = s32(o.ko.call(o.suspend_fn, [opdev + o.L['PDEV_DEV_OFF']]))
    r.check('pm_suspend_dt_misc/rc', vrc, orc)
    r.decided('pm_suspend_dt_misc/power_write', v.mmio_writes[-1], o.mmio_writes[-1],
              (MISC_VA, 2, 0x1000), (alt_misc, 2, 0x1000))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--vendor', default=DEF_VENDOR)
    ap.add_argument('--ours', default=DEF_OURS)
    ap.add_argument('-v', '--verbose', action='store_true')
    args = ap.parse_args()
    r = Runner(args.vendor, args.ours, verbose=args.verbose)
    run_all(r)
    print(f'satacompare: {r.failed} of {r.total} checks failed')
    sys.exit(1 if r.failed else 0)


if __name__ == '__main__':
    main()
