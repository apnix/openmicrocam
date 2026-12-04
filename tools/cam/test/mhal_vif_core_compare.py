#!/usr/bin/env python3
"""Compare the VIF core with stock using the complete VIF block.

Usage: mhal_vif_core_compare.py [--vendor KO] [--ours KO]
"""

import argparse
from collections import Counter
from pathlib import Path
import struct

from unicorn import UC_HOOK_CODE
from koload import ARGS
from vif_world import REPO, VENDOR, VIF_BANKS, VifWorld, check, hardware_view, words


OURS = REPO / 'kmods/microcam-mhal/mhal.ko'
MASK32 = 0xffffffff
VOID_EXPORTS = {'VIFPipeDbgSetEn', 'DrvVif_TriggerMaskChange', 'HalVif_GetInfo'}


class CoreWorld(VifWorld):
    def __init__(self, ko, *, vendor, replay_ispscl=True):
        super().__init__(ko, replay_ispscl=replay_ispscl)
        self.vendor = vendor
        self.registry = {}
        self.next_handle = 1
        self.capture_properties = []
        self.failure = None
        self.world_handlers()

    def at_entry(self, name, callback):
        """Observe arguments without changing execution."""
        address = self.ko.syms[name] & ~1

        def enter(u, _addr, _size, _data):
            callback([u.reg_read(reg) for reg in ARGS])
        self.u.hook_add(UC_HOOK_CODE, enter, begin=address, end=address)

    def world_handlers(self):
        self.ko.h['CamofPropertyReadU32'] = self.observe_dt(self._cam_of_read_u32)
        self.ko.h['of_property_read_variable_u32_array'] = self.observe_dt(self._of_read_u32_array)
        self.ko.h['misc_register'] = self.misc_register

        if self.vendor:
            return
        self.ko.h.update({
            'mhal_dt_find': lambda m, a: self._get_or_alloc_dt_node(m.cstr(a[0]).decode()),
            'mhal_dt_u32': self.observe_dt(self._cam_of_read_u32),
            'mhal_dt_irq': self._irq_of_parse_and_map,
            'mhal_misc_dev_register': self.register_devices,
            'mhal_misc_dev_unregister': self.unregister_devices,
            'ISRCB_RegisterCallback': self.register_callback,
            'ISRCB_UnRegisterCallback': self.unregister_callback,
            'ISRCB_Proc': self.dispatch,
            'synchronize_sched': lambda m, a: 0,
            'irq_dispose_mapping': lambda m, a: 0,
            'skip_spaces': lambda m, a: a[0] + len(m.cstr(a[0])) - len(m.cstr(a[0]).lstrip()),
        })
        if 'ISRCB_EarlyInit' not in self.ko.syms:
            self.ko.syms['ISRCB_EarlyInit'] = self._callback('vif-isrcb-init', lambda m, a: 0)
            self.ko.syms['ISRCB_Proc'] = self._callback('vif-isrcb-proc', self.dispatch)
            self.external_registry = True
        else:
            self.external_registry = False

    def observe_dt(self, read):
        def wrapped(m, a):
            name = m.cstr(a[1]).decode()
            ret = read(m, a)
            if name.startswith('vif_sr'):
                self.capture_properties.append((name, ret < 0, m.u32(a[2]) if ret >= 0 else None))
            return ret
        return wrapped

    def misc_register(self, m, a):
        if self.failure == 'misc':
            return -12
        return self._misc_register(m, a)

    def _request_threaded_irq(self, m, a):
        if self.failure == 'irq':
            return -16
        return super()._request_threaded_irq(m, a)

    def _device_create_file(self, m, a):
        if self.failure == 'sysfs' and self.dev_files:
            return -12
        return super()._device_create_file(m, a)

    def register_devices(self, m, a):
        misc, name, fops, parent = a
        check([m.cstr(name), parent, m.cstr(m.stack_arg(0)), m.stack_arg(1), m.stack_arg(2)],
              [b'vif', 0, b'vif0', 1, 0], 'misc/class device request')
        check(fops, m.syms['vif_dbg_fops'], 'registered VIF fops')
        if self.failure == 'misc':
            return -12
        # Mock the shared dev.h helper. twin.dev is at byte 124 on the camera ABI.
        dev = m.alloc(bytes(256))
        m.write(misc + 124, words(dev))
        self.misc_devs['vif'] = {'ptr': misc, 'fops': fops, 'parent': parent}
        self.devices[dev] = {'ptr': dev, 'cls': self.msys_class_ptr, 'devt': 1, 'name': 'vif0'}
        self.chr_regions[1] = (1, 'vif0')
        return 0

    def unregister_devices(self, m, a):
        del self.misc_devs['vif']
        self.devices = {p: d for p, d in self.devices.items() if d['name'] != 'vif0'}
        del self.chr_regions[1]
        return 0

    def register_callback(self, m, a):
        event, fn, context = a[:3]
        handle = self.next_handle
        self.next_handle += 1
        self.registry[handle] = (event, fn, context)
        self.rec('isrcb-register', event, context)
        return handle

    def unregister_callback(self, m, a):
        self.rec('isrcb-unregister', bool(a[0]))
        del self.registry[a[0]]
        return 0

    def dispatch(self, m, a):
        self.rec('isrcb', a[0])
        return 0

    def fire_fifo(self, event):
        ret = self.call_in_irq('ISRCB_Proc', [event])
        if not self.vendor and self.external_registry:
            for key, function, context in self.registry.values():
                if key == event:
                    self.call_in_irq(function, [context])
        return ret

    def complete(self, dma, field_address=None):
        if field_address is not None:
            _, index = self.landing[dma]
            self.landing[dma] = field_address, index
        return super().complete(dma)

    def resources(self):
        return (sorted(self.misc_devs), sorted(self.irqs),
                sorted(d['name'] for d in self.devices.values()),
                sorted(self.ko.cstr(self.ko.u32(attr)) for _, attr in self.dev_files),
                len(self.chr_regions))


def observations(events, step, *, vendor):
    """Compare the register state at the writes the hardware acts on, table payloads and ordered border calls."""
    kept = []
    for event in events:
        if event[0] == 'write':
            _, bank, reg = event[:3]
            if not vendor and step == 'remove' and bank in VIF_BANKS and reg in (0x60, 0x64, 0x6a):
                # Core masks and clears the live sources before removing the IRQ.
                continue
        elif event[0] == 'table-write':
            table = event[2]
            words_used = 1 if table == 1 else 2 if table == 3 else 4
            event = [*event[:4], event[4][:words_used]]
        elif step in ('bad group on', 'bad group off') and event[0].startswith('isrcb-'):
            # The out-of-range group has no valid registry slot.
            continue
        elif event[0] == 'isrcb-register':
            # The registrations carry pointers to engine state in different images.
            event = event[:2]
        if event[0] in ('write', 'table-write', 'boundary', 'irq', 'mi-event', 'mi-pts', 'wdma-arm',
                        'irq-request', 'affinity', 'irq-free', 'isrcb-register',
                        'isrcb-unregister', 'isrcb', 'dt-read'):
            kept.append(event)
    return hardware_view(kept)


class Comparison:
    def __init__(self, vendor, ours, verbose):
        self.modules = (vendor, ours)
        self.verbose = verbose
        self.count = 0
        self.calls = Counter()

    def fresh(self):
        self.worlds = [CoreWorld(ko, vendor=i == 0) for i, ko in enumerate(self.modules)]

    def equal(self, actual, expected, description):
        check(actual, expected, description)
        self.count += 1

    def step(self, label, fn, *inputs, output=None, irq=False):
        results = []
        for w in self.worlds:
            args = [x(w) if callable(x) else x for x in inputs]
            invoke = w.call_in_irq if irq else w.call
            now = w.now_us
            result = w.step(label, invoke, (fn, args), output=(lambda: output(w, args)) if output else None)
            if fn in VOID_EXPORTS:
                result['ret'] = result['ret'][1] if output else None
            result['elapsed'] = w.now_us - now
            results.append(result)
        self.calls[fn] += 1
        return self.compare(label, *results)

    def compare(self, label, reference, actual):
        self.equal(actual['ret'], reference['ret'], label)
        if 'elapsed' in reference:
            self.equal(actual['elapsed'], reference['elapsed'], f'{label} wait')
        expected = observations(reference['events'], label, vendor=True)
        observed = observations(actual['events'], label, vendor=False)
        for i, (want, got) in enumerate(zip(expected, observed)):
            self.equal(got, want, f'{label} event {i}')
        self.equal(len(observed), len(expected), f'{label} event count')
        if self.verbose:
            print(f'{label} OK', flush=True)
        return reference['ret']

    def fire(self, ch, bits, elapsed=0):
        r, o = [w.step('irq', w.irq, (ch, bits, elapsed), output=lambda: w.irq_status(ch))
                for w in self.worlds]
        self.compare(f'IRQ {ch}/{bits}', r, o)

    def start(self):
        self.fresh()
        self.step('registry', 'ISRCB_EarlyInit')
        self.step('probe', 'DrvVif_Init', output=lambda w, _: w.resources())
        self.step('probe again', 'DrvVif_Init', output=lambda w, _: w.resources())
        self.step('MHal init', 'MHal_VIF_Init')

    def group(self, g, hdr):
        self.step('group config', 'MHal_VIF_GroupSetConfig', g, alloc_words(4, 3, hdr, *([0] * 9)),
                  lambda w: w.mem_ops)
        self.step('pad map', 'MHal_VIF_SetVIFDev2SensorPadMux', g, alloc_words((0, 2, 1, 3)[g], 0, 1, 2, 3))
        self.step('group on', 'MHal_VIF_GroupEnable', g)

    def device(self, ch, width=640, height=480, precision=1, line1=False, pixel=0x2a):
        def config(w):
            w.received(ch, width, height)
            return w.ko.alloc(struct.pack('<4H8I', 0, 0, width, height, pixel, precision,
                                          0, 13, 0, w.event_cb if line1 else 0, 0, 0))
        self.step('device config', 'MHal_VIF_DevSetConfig', ch, config)
        self.step('device on', 'MHal_VIF_DevEnable', ch)

    def route(self, ch, pipe, on=1, halve=0):
        return self.step('pipe route', 'MHal_VIF_PipeSetConfig', ch, pipe, alloc_words(on, halve))

    def port(self, pipe, port, on=1, work=0, width=640, height=480, pixel=0x2a, fbc=0):
        request = struct.pack('<2I4H6I', on, fbc, 0, 0, width, height, height, width, work, pixel, 0, 0)

        return self.step(f'port {pipe}/{port} {"on" if on else "off"}', 'MHal_VIF_PortSetConfig',
                         pipe, port, lambda w: w.ko.alloc(request))

    def register_events(self, ch):
        for kind in (0, 1, 2, 4):
            self.step(f'event {kind}', 'MHal_VIF_RegisterEventCallback', ch, kind,
                      lambda w: w.event_cb, 0, 0x100 + kind)

    def shutdown(self, group, pipe):
        self.route(group * 4, pipe, 0)
        self.step('device off', 'MHal_VIF_DevDisable', group * 4)
        self.step('group reset', 'MHal_VIF_GroupReset', group, 0)
        self.step('group off', 'MHal_VIF_GroupDisable', group)
        self.step('MHal deinit', 'MHal_VIF_Deinit')
        self.step('remove', 'DrvVif_Deinit', output=lambda w, _: w.resources())


def alloc_words(*values):
    return lambda w: w.ko.alloc(words(*values))


def sentinel(size):
    return lambda w: w.ko.alloc(b'\xcd' * size)


def read_arg(index, size):
    return lambda w, args: w.ko.read(args[index], size)


def camera(c):
    c.start()
    c.group(0, 0)
    c.device(0, 3840, 2160, line1=True)
    c.register_events(0)
    c.route(0, 0)
    c.port(0, 0, width=3840, height=2160)
    c.step('unmask camera', 'MHal_VIF_InputMask', 0, 0)
    c.step('read camera mask', 'MHal_VIF_GetInputMask', 0, sentinel(4), output=read_arg(1, 4))
    for w in c.worlds:
        w.riu_wr16(0x1304, 0x60, 0xff00)
    for event in (1, 2, 4, 8, 15):
        c.fire(0, event, 33333)
    c.fire(1, 15)
    for w in c.worlds:
        which = 'DrvVif_SetSkipStartFrame' if w.vendor else 'vif_ch_skip_start'
        w.call(which, [0, 1])
    c.fire(0, 1, 33333)
    c.step('interrupt counts', 'DrvVif_IntGet', 0, sentinel(20), output=read_arg(1, 20))
    r, o = [w.step('FIFO full', w.fire_fifo, (0x38,)) for w in c.worlds]
    c.compare('FIFO full', r, o)
    c.port(0, 0, 0, width=3840, height=2160)
    c.shutdown(0, 0)
    for w in c.worlds:
        for bank in VIF_BANKS:
            for reg in (8, 9, 10, 11, 0x60, 0x64):
                w.riu_wr16(bank, reg, 0)
    c.step('reprobe', 'DrvVif_Init', output=lambda w, _: w.resources())
    c.step('persisted map', 'MHal_VIF_GetVIFDev2SensorPadMux', 0, sentinel(20), output=read_arg(1, 20))
    c.step('remove', 'DrvVif_Deinit', output=lambda w, _: w.resources())


def mode_change(c):
    """Sensor mode change and back in mi_vif's call order: the input mask around port off, dev off and port on."""
    c.start()
    c.group(0, 0)
    size = None
    for width, height in ((3840, 2160), (1920, 1080), (3840, 2160)):
        if size:
            c.step('mask before port off', 'MHal_VIF_InputMask', 0, 1)
            c.port(0, 0, 0, width=size[0], height=size[1])
            c.step('mask before dev off', 'MHal_VIF_InputMask', 0, 1)
            c.route(0, 0, 0)
            c.step('device off', 'MHal_VIF_DevDisable', 0)
        c.device(0, width, height, line1=True)
        c.register_events(0)
        c.route(0, 0)
        c.step('mask before port on', 'MHal_VIF_InputMask', 0, 1)
        c.port(0, 0, width=width, height=height)
        c.step('unmask', 'MHal_VIF_InputMask', 0, 0)
        for event in (1, 2, 4, 8, 15):
            c.fire(0, event, 8333)
        c.step('channel information', 'HalVif_GetInfo', 0, sentinel(32), output=read_arg(1, 32))
        size = (width, height)
    c.port(0, 0, 0, width=size[0], height=size[1])
    c.shutdown(0, 0)


def hdr_paths(c):
    for group in range(4):
        for hdr in range(5):
            c.start()
            c.group(group, hdr)
            c.step('read HDR mode', 'DrvVif_GetHdrMode', group)
            ch = group * 4
            c.device(ch, precision=(hdr + group) % 5)
            c.route(ch, 0)
            c.port(0, 0)
            c.register_events(ch)
            if hdr in (1, 2, 4):
                for w in c.worlds:
                    w.delayed_line(1500, ch)
                c.step('deferred HDR unmask', 'MHal_VIF_InputMask', ch, 0)
                c.step('read paired mask', 'MHal_VIF_GetInputMask', ch, sentinel(4), output=read_arg(1, 4))
                c.step('HDR mask timeout', 'MHal_VIF_InputMask', ch, 1)
                c.fire(ch, 2)
                c.fire(ch, 1)
                c.fire(ch + 1, 1, 33333)
            c.port(0, 0, 0)
            c.shutdown(group, 0)


def hdr_dma(c):
    for group, pipe, width in ((0, 1, 640), (0, 1, 2640), (1, 0, 2640), (0, 7, 640)):
        c.start()
        ch = 4 * group
        c.group(group, 1)
        c.device(ch, width=width)
        c.route(ch, pipe)
        if c.port(pipe, 0, work=1, width=width, fbc=int(width >= 0xa00)) == 0:
            c.step('ISP HDR companion', 'DrvVif_GetVifChnByPipe', pipe + 1, sentinel(8),
                   output=read_arg(1, 8))
            c.port(pipe, 0, 0, work=1, width=width)
            c.step('ISP released companion', 'DrvVif_GetVifChnByPipe', pipe + 1, sentinel(8),
                   output=read_arg(1, 8))
        c.shutdown(group, pipe)


def fifo_events(c):
    c.start()
    for group in range(4):
        c.group(group, 0)
        for ch in range(16):
            c.step('FIFO listener', 'MHal_VIF_RegisterEventCallback', ch, 4,
                   lambda w: w.event_cb, 0, 0x100 + ch)
        r, o = [w.step('FIFO full', w.fire_fifo, (0x38 + group,)) for w in c.worlds]
        c.compare(f'group {group} FIFO full', r, o)
        c.step('group off', 'MHal_VIF_GroupDisable', group)
    c.step('remove', 'DrvVif_Deinit', output=lambda w, _: w.resources())


def masks(c):
    c.start()
    c.group(0, 1)
    c.device(0)
    c.route(0, 0)
    c.port(0, 0)
    for w in c.worlds:
        w.riu_wr16(0x1342, 0x41, 1)
        w.riu_wr16(0x1342, 0x46, 1)
    for ch, masked, user in ((0, 0, 0), (0, 1, 1), (0, 1, 0), (0, 0, 0),
                             (0, 0, 1), (1, 0, 0)):
        c.step('input mask in IRQ', 'DrvVif_InputMask', ch, masked, user, irq=True)
        c.step('read requested mask', 'DrvVif_GetStreamMask', ch)
        c.step('read hardware mask', 'DrvVif_CheckMaskStatus', ch)
    vendor, ours = c.worlds
    c.equal(bool(vendor.irq_sleeps), True, 'stock mask takes a mutex in interrupt context')
    c.equal(ours.irq_sleeps, [], 'core mask does not sleep in interrupt context')
    for ch in (0, 1):
        c.step('frame-synced SNR mask', 'DrvVif_InputMaskFrameSync', ch, 1, 1, irq=True)
    c.step('arm mask at line', 'DrvVif_TriggerMaskChange', 0)
    c.fire(0, 2)
    c.step('poll applied mask', 'DrvVif_CheckInputMask', 0, 1)
    c.step('poll unapplied mask', 'DrvVif_CheckInputMask', 0, 0)
    c.equal(ours.lock_sleeps, [], 'poll runs outside locked section')
    c.port(0, 0, 0)
    c.shutdown(0, 0)


def probe_masks(c):
    """The probe masks every input for user 0: the SNR skip timer's unmask (user 1) leaves it masked."""
    c.fresh()
    c.step('registry', 'ISRCB_EarlyInit')
    c.step('probe', 'DrvVif_Init', output=lambda w, _: w.resources())
    for masked in (1, 0):
        c.step('SNR skip mask', 'DrvVif_InputMask', 0, masked, 1)
        c.step('read hardware mask', 'DrvVif_CheckMaskStatus', 0)
    c.step('remove', 'DrvVif_Deinit', output=lambda w, _: w.resources())


def upper_pipe_recovery(c):
    """An unmasked input restarts the live pipes it feeds, pipes 4–7 too (stock checks all eight routes)."""
    c.start()
    c.group(0, 1)
    c.device(0)
    for pipe in (0, 5, 7):
        c.route(0, pipe)
    for w in c.worlds:
        w.riu_wr16(0x1342, 0x41, 0xa1)
        w.riu_wr16(0x1342, 0x46, 0xa1)
    for masked in (1, 0):
        c.step('input mask, routes past pipe 3', 'DrvVif_InputMask', 0, masked, 0, irq=True)
    for pipe in (5, 7):
        c.route(0, pipe, 0)
    c.shutdown(0, 0)


def numbering(c):
    c.start()
    for dev in (0, 4, 8, 12, 15, 16):
        for fn in ('DrvVif_ChnID2DevID', 'DrvVif_ChnID2PhyChn', 'DrvVif_GetPhyChnStatus',
                   'DrvVif_GetStreamMask', 'DrvVif_GetHdrMode'):
            c.step(fn, fn, dev)
        for fn in ('DrvVif_Dev2ChnID', 'DrvVif_Dev2GroupID', 'HalVif_DevID2GroupID',
                   'DrvVif_Group2DevID'):
            c.step(fn, fn, dev, sentinel(8), output=read_arg(1, 8))
    for pad in range(5):
        c.step('pad to device', 'DrvVif_GetDevIDBySNRPadID', pad, 2)
    for flag in (0, 1, 2):
        c.step('set default pad map', 'DrvVif_SetUseDefaultPadMap', flag)
        c.step('get default pad map', 'DrvVif_IsUseDefaultPadMap')
    for group in range(4):
        c.step('set device pad', 'DrvVif_SetDev2SNRPadMap', group, group * 4 + 1, group, 2)
        c.step('read pad map', 'MHal_VIF_GetVIFDev2SensorPadMux', group, sentinel(20),
               output=read_arg(1, 20))
        c.step('SNR pad plane', 'DrvVif_GetDev2SNRPadID', group, group * 4 + 1,
               sentinel(4), sentinel(4), output=lambda w, args: [w.ko.read(a, 4) for a in args[2:]])
        c.step('SNR group mode', 'DrvVif_SNRPad2GroupID', group, sentinel(4), sentinel(4),
               output=lambda w, args: [w.ko.read(a, 4) for a in args[1:]])
        c.step('ISP group without mode', 'DrvVif_SNRPad2GroupID', group, sentinel(4), 0, output=read_arg(1, 4))
    c.step('ISP unknown pad without mode', 'DrvVif_SNRPad2GroupID', 4, sentinel(4), 0, output=read_arg(1, 4))
    c.group(0, 0)
    c.device(1)
    for on in (0, 1, 2, 0):
        c.route(1, 2, on, 1)
        c.step('ISP channel output', 'DrvVif_GetVifChnByPipe', 2, sentinel(8), output=read_arg(1, 8))
        c.step('ISP WDMA format', 'DrvVif_GetWdmaInputFmt', 2)
    c.step('ISP pipe out of range', 'DrvVif_GetVifChnByPipe', 8, sentinel(8), output=read_arg(1, 8))
    c.step('ISP sensor format', 'DrvVif_GetSensorInputFmt', 1)
    c.step('ISP channel information', 'HalVif_GetInfo', 1, sentinel(32), output=read_arg(1, 32))
    for on in (0, 1):
        c.step('legacy IRQ enable', 'DrvVif_EnableInterrupt', 0, on)
        c.step('set pipe debug flag', 'VIFPipeDbgSetEn', 2, on)
    c.shutdown(0, 2)


def otp_ports(c):
    for primary, secondary, cap_a, cap_b in ((0, 0, 0, 0), (1, 0, 1, 0), (2, 0, 0, 0),
                                            (3, 0, 1, 1), (3, 1, 0, 1), (3, 2, 0, 0),
                                            (3, 3, 1, 1)):
        c.start()
        c.group(0, 0)
        c.device(0)
        for w in c.worlds:
            for reg, value in ((0x2e, primary), (0x2f, secondary), (0x26, cap_a << 11), (0x2c, cap_b << 11)):
                w.riu_wr16(0x101f, reg, value)
        for pipe in range(8):
            c.route(0, pipe, halve=1)
            for port in range(2):
                if c.port(pipe, port, work=1) == 0:
                    c.port(pipe, port, on=0, work=1)
            c.route(0, pipe, 0)
        c.shutdown(0, 0)


def refusals(c):
    c.start()
    cfg = alloc_words(4, 3, 0, *([0] * 9))
    c.step('bad group', 'MHal_VIF_GroupSetConfig', 4, cfg, 0)
    c.step('unknown group type', 'MHal_VIF_GroupSetConfig', 0, alloc_words(5, 0, 0, *([0] * 9)), 0)
    c.step('invalid HDR', 'MHal_VIF_GroupSetConfig', 0, alloc_words(4, 3, 5, *([0] * 9)), 0)
    c.step('bad group on', 'MHal_VIF_GroupEnable', 4)
    c.step('bad group off', 'MHal_VIF_GroupDisable', 4)
    c.step('bad group reset', 'MHal_VIF_GroupReset', 4, 0)
    c.step('invalid reset mode', 'MHal_VIF_GroupReset', 0, 1)
    c.step('bad map input', 'MHal_VIF_SetVIFDev2SensorPadMux', 4, alloc_words(0, 0, 1, 2, 3))
    c.step('bad dev config', 'MHal_VIF_DevSetConfig', 16, sentinel(40))
    c.step('bad dev on', 'MHal_VIF_DevEnable', 16)
    c.step('bad dev off', 'MHal_VIF_DevDisable', 16)
    c.step('bad dev route', 'MHal_VIF_PipeSetConfig', 16, 0, alloc_words(1, 0))
    c.route(0, 8)
    c.port(0, 0)
    c.port(8, 0)
    c.port(0, 2)
    c.step('bad event type', 'MHal_VIF_RegisterEventCallback', 0, 3, 0, 0, 0)
    c.step('bad mask dev', 'MHal_VIF_InputMask', 16, 1)
    c.step('bad mask output', 'MHal_VIF_GetInputMask', 16, sentinel(4), output=read_arg(1, 4))
    c.step('MHal reset', 'MHal_VIF_Reset')
    c.step('pipe query', 'MHal_VIF_PipeQuery')
    c.step('remove', 'DrvVif_Deinit', output=lambda w, _: w.resources())


def probe_rollback(c):
    c.fresh()
    vendor, ours = c.worlds
    vendor.call('DrvVif_Init')
    active = vendor.resources()
    vendor.call('DrvVif_Deinit')
    inactive = vendor.resources()
    for fault, errno in (('irq', -16), ('misc', -12), ('sysfs', -12)):
        ours.failure = fault
        c.equal(ours.call('DrvVif_Init'), errno & MASK32, f'{fault} failure propagated')
        c.equal(ours.resources(), inactive, f'{fault} registration rollback')
        ours.failure = None
        c.equal(ours.call('DrvVif_Init'), 0, f'{fault} retry')
        c.equal(ours.resources(), active, f'{fault} registration after retry')
        c.equal(ours.call('DrvVif_Deinit'), 0, f'{fault} removal after retry')
        c.equal(ours.resources(), inactive, f'{fault} resources after removal')


def main():
    parser = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    parser.add_argument('--vendor', type=Path, default=VENDOR)
    parser.add_argument('--ours', type=Path, default=OURS)
    scenarios = (camera, mode_change, hdr_paths, hdr_dma, fifo_events, masks, probe_masks, upper_pipe_recovery, numbering, otp_ports, refusals, probe_rollback)
    parser.add_argument('--scenario', choices=tuple(s.__name__ for s in scenarios))
    parser.add_argument('--verbose', action='store_true')
    args = parser.parse_args()
    c = Comparison(args.vendor, args.ours, args.verbose)
    for scenario in scenarios:
        if not args.scenario or args.scenario == scenario.__name__:
            scenario(c)
    exports = {name for name in c.worlds[1].exports
               if name.startswith(('MHal_VIF_', 'DrvVif_', 'HalVif_', 'VIFPipe'))}
    exercised = exports & c.calls.keys()
    if not args.scenario:
        check(len(exercised), 47, 'core export coverage')
    print(f'{c.count}/{c.count} comparisons passed; {len(exercised)} exports exercised')


if __name__ == '__main__':
    main()
