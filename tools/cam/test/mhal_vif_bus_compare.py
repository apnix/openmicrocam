#!/usr/bin/env python3
"""Compare VIF bus configuration with stock using the complete VIF block.

Usage: mhal_vif_bus_compare.py [--vendor KO] [--ours KO]
"""

import argparse
import re
import struct
from collections import Counter
from itertools import product, zip_longest
from pathlib import Path

import vif_world
from mhal_vif_core_compare import CoreWorld, OURS, observations
from vif_world import PAD_KEYS, PAD_VALUES, VENDOR, check, words
from mhal_emu import clock_levels


EXPORTS = {
    'DrvVif_SetIOPad', 'DrvVif_SetMclk', 'DrvVif_QueryMCLK',
    'DrvVif_SensorReset', 'DrvVif_SensorPdwn', 'MHal_VIF_SetMclk',
}
PAD_FOR_GROUP = (0, 2, 1, 3)
FREQUENCIES = (27000, 72000, 61700, 54000, 48000, 43200,
               36000, 24000, 21600, 12000, 5400, 37125)
STATUS = 'DrvIspScl_Yuv2B_H_DN_Status'
BUSES = {0: 'parallel', 1: 'mipi', 3: 'bt656', 4: 'bt1120'}


def diagnostics(logs):
    """Compare the condition and its data. Each implementation supplies its own text."""
    result = []
    for message in logs:
        if (message.startswith(('vif driver probe', 'Create device file.', 'vif driver remove'))
                or re.match(r'\x017(?:Ch\d+ pipe\d+ mask|\[MIPI_Port_(?:En|Ds)\])', message)
                or re.match(r'\[DrvVif_PortSetConfig_MIPI\] DevID \d+, VifChnHdr', message)
                or re.fullmatch(r'rst dma\d+~\n', message)
                or re.search(r'(?:Register|Unregister) FIFO FULL \d+ callback', message)):
            continue
        if 'Invalid MCLK Setting' in message or 'clock channel' in message:
            result.append('clock-channel')
        elif 'eMultiplexMode' in message or 'has no multiplex mode' in message:
            result.append(('multiplex', int(re.search(r'\d+\s*$', message).group())))
        elif 'Field combine mode' in message or 'field pairing' in message:
            result.append('field-pair')
        elif 'Unsupport RGB sensor' in message or 'cannot receive RGB' in message:
            result.append('bt-rgb')
        elif 'Port 1 only support YUV422' in message or 'port 1 requires YUV422' in message:
            result.append('port1-yuv')
        elif 'Unsupport VifPort1' in message or 'parallel input has no port 1' in message:
            result.append('parallel-port1')
        elif 'Over Spec and unspport vif port1' in message or 'chip configuration disables port 1' in message:
            result.append('otp-port1')
        elif 'UnSupport Realtime mode' in message or 'realtime mode is unavailable' in message:
            result.append('realtime')
        elif 'unsupport workmode' in message or 'cannot use the requested mode' in message:
            result.append(('work-mode', *map(int, re.search(r'pipe (\d+) port (\d+)', message).groups())))
        elif 'Sensor data precision error' in message or 'rejects precision code' in message:
            result.append(('precision', int(re.search(r'\d+\s*$', message).group())))
        elif 'unidentify output format' in message or 'unknown output format' in message:
            result.append(('pixel', int(re.search(r'(\d+)\)?\s*$', message).group(1))))
        else:
            result.append(message)
    return result


def ordered_events(events, label, fn, *, vendor):
    return observations(events, label, vendor=vendor)


def dt_reads(worlds):
    """The pad properties each side reads, in any order; stock also reads vif_sr_gpio_puse_0 and drops it."""
    vendor, ours = (sorted(w.capture_properties) for w in worlds)
    return ours, [read for read in vendor if read[0] != 'vif_sr_gpio_puse_0']


class Compare:
    def __init__(self, vendor, ours):
        self.worlds = [CoreWorld(vendor, vendor=True), CoreWorld(ours, vendor=False)]
        self.count = 0
        self.calls = Counter()

    def equal(self, got, want, label):
        check(got, want, label)
        self.count += 1

    def step(self, label, fn, *args, output=None, ours_fn=None):
        v, o = self.worlds
        argv = [[item(w) if callable(item) else item for item in args] for w in self.worlds]
        ref = v.step(label, fn, argv[0], output=(lambda: output(v)) if output else None)
        want = [tuple(event[1:]) for event in ref['events'] if event[0] == 'boundary']
        o.expect_boundary(want)
        got = o.step(label, ours_fn or fn, argv[1], output=(lambda: output(o)) if output else None)
        o.check_boundary()
        self.count += 1
        self.equal(got['ret'], ref['ret'], f'{label} return/output')
        self.equal(diagnostics(got['prints']), diagnostics(ref['prints']), f'{label} diagnostics')
        a = ordered_events(got['events'], label, fn, vendor=False)
        b = ordered_events(ref['events'], label, fn, vendor=True)
        for i, (actual, expected) in enumerate(zip_longest(a, b)):
            self.equal(actual, expected, f'{label} event {i}')
        self.calls[fn] += 1
        return ref['ret']

    def start(self, properties=None):
        for w in self.worlds:
            if properties is not None:
                w.dt['sstar,vif'].update(properties)
        self.step('registry', 'ISRCB_EarlyInit')
        self.step('probe', 'DrvVif_Init', output=lambda w: w.resources())
        self.equal(*dt_reads(self.worlds), 'pad DT reads')
        self.step('MHal init', 'MHal_VIF_Init')

    def seed(self, *registers):
        for w in self.worlds:
            for bank, reg, value in registers:
                w.riu_wr16(bank, reg, value)

    def group(self, group, intf, mux=1, edge=0, pad=None, hdr=0):
        if pad is None:
            pad = PAD_FOR_GROUP[group]
        self.step('pad map', 'MHal_VIF_SetVIFDev2SensorPadMux',
                  group, alloc(words(pad, 0, 1, 2, 3)))
        self.step(f'group {group} interface {intf}, mux {mux}, edge {edge}',
                  'MHal_VIF_GroupSetConfig', group, alloc(words(intf, mux, hdr, edge, *([0] * 8))), 0)

    def device(self, channel, pixel, precision, height=481, mask=0):
        data = struct.pack('<4H8I', 3, 5, 641, height, pixel, precision, mask, 0, 0, 0, 0, 0)
        self.step(f'device {channel}, format {pixel}, precision {precision}, height {height}',
                  'MHal_VIF_DevSetConfig', channel, alloc(data))

    def route(self, channel, pipe, hdn=0):
        self.step('pipe route', 'MHal_VIF_PipeSetConfig', channel, pipe, alloc(words(1, int(hdn > 0))))
        for w in self.worlds:
            w.ispscl_replies[STATUS] = hdn

    def port(self, pipe, port, *, pixel=0, work=0, fbc=0, fields=0):
        values = (fbc, 9, 7, 320, 236, 240, 324, work, pixel, 3, fields)
        description = f'{pipe}/{port}, format {pixel}, work {work}, FBC {fbc}, fields {fields}'
        if self.step(f'output start {description}', 'MHal_VIF_PortSetConfig', pipe, port,
                     alloc(struct.pack('<2I4H6I', 1, *values))) == 0:
            self.step(f'output stop {description}', 'MHal_VIF_PortSetConfig', pipe, port,
                      alloc(struct.pack('<2I4H6I', 0, *values)))

def alloc(data):
    return lambda w: w.ko.alloc(data)


def set_pads(c, label, pad, bus, cfg):
    """SetIOPad on both; on 7.3 ours selects the VIF node's state sr<pad>-<bus> where the stock set the pads, none
    where it refused."""
    ours = c.worlds[1]
    before = len(ours.pad_states)
    ret = c.step(label, 'DrvVif_SetIOPad', pad, bus, cfg)
    if vif_world.PADS_BY_PINCTRL:
        c.equal(ours.pad_states[before:], [('sstar,vif', f'sr{pad}-{BUSES[bus]}')] if ret == 0 else [],
                f'{label} pad state')


def set_mclk(c, pad, on, khz):
    """SetMclk on both; on 7.3 ours sets the pad's MCLK through the clock framework where the stock wrote its field:
    the step's clocks are compared as levels (mhal_emu.clock_levels)."""
    marks = [w.clock_mark() for w in c.worlds]
    c.step(f'MCLK pad {pad}, {khz} kHz, enabled {on}', 'DrvVif_SetMclk', pad, on, khz)
    if vif_world.PADS_BY_PINCTRL:
        want, got = clock_levels(*c.worlds, marks)
        c.equal(got, want, f'MCLK pad {pad}, {khz} kHz, enabled {on} clock')


def pins(c, alternate=False):
    alternate_props = {
        f'vif_sr{pad}_{key}': [0x1f if 'mipi_mode' not in key else (3 if pad < 2 else 1)]
        for pad, values in enumerate(PAD_VALUES)
        for key, value in zip(PAD_KEYS, values) if value is not None
    }
    alternate_props.update({f'vif_sr{pad}_mclk_37p125': [int(pad % 2)] for pad in range(4)})
    alternate_props['vif_sr_gpio_puse_0'] = [1]
    c.start(alternate_props if alternate else None)
    for pad, bus in product(range(5), range(6)):
        c.seed((0x101e, 0x50, 0xf3c5), *[(0x103e, reg, 0xffff) for reg in range(0x1b, 0x3b)])
        set_pads(c, f'SetIOPad {pad}/{bus}', pad, bus, 7)
    if alternate:
        for mode in (0, 1, 2, 4, 5, 7):
            for w in c.worlds:
                w.dt['sstar,vif'].update({f'vif_sr{pad}_mipi_mode': [mode] for pad in range(4)})
            c.step('remove', 'DrvVif_Deinit')
            c.step('probe with new CSI options', 'DrvVif_Init')
            c.equal(*dt_reads(c.worlds), 'probe pad DT reads')
            for pad in range(4):
                c.seed(*[(0x103e, reg, 0xffff) for reg in range(0x1b, 0x3b)])
                set_pads(c, f'CSI pad {pad}, mode {mode}', pad, 1, 0)
    for pad in range(5):
        for khz, on in product((*FREQUENCIES, 12345), (0, 1)):
            c.seed(*[(0x1038, reg, 0xffff) for reg in (0x62, 0x65, 0x66)])
            set_mclk(c, pad, on, khz)
        for khz in (*FREQUENCIES, 12345):
            c.step(f'query MCLK pad {pad}, {khz} kHz', 'DrvVif_QueryMCLK', pad, khz)
        for level, fn in product((0, 1, 2), ('DrvVif_SensorReset', 'DrvVif_SensorPdwn')):
            c.step(f'{fn} pad {pad}, level {level}', fn, pad, level)
    for channel in range(8):
        c.step(f'BT clock channel {channel}', 'MHal_VIF_SetMclk', 0, channel)


def bt_groups(c):
    c.start()
    for group, intf, mux, edge in product(range(4), (0, 2, 3), (0, 1, 2, 3), (0, 1, 2)):
        c.group(group, intf, mux, edge)


def bt_devices(c):
    c.start()
    for group, intf in ((0, 0), (1, 2), (2, 3), (3, 0)):
        ch = group * 4
        c.group(group, intf)
        c.step('group on', 'MHal_VIF_GroupEnable', group)
        for slot, pixel, height, mask in ((0, 0, 800, 1), (1, 0xe, 720, 3), (2, 0xf, 480, 4),
                                          (3, 0x10, 479, 0), (3, 0x2a, 900, 0), (0, 0, 0, 0)):
            c.device(ch + slot, pixel, 1, height, mask)
        c.step('group off', 'MHal_VIF_GroupDisable', group)
        c.step('group on again', 'MHal_VIF_GroupEnable', group)
        c.device(ch, 0, 1, 1080)
        c.step('group off', 'MHal_VIF_GroupDisable', group)

    c.group(0, 0)
    c.device(0, 0, 1, 240)
    c.step('remove', 'DrvVif_Deinit')
    c.step('probe again', 'DrvVif_Init')
    c.group(0, 0)
    c.device(0, 0, 1, 1000)


def parallel(c):
    c.start()
    for group in range(4):
        c.group(group, 1)
        c.step('group on', 'MHal_VIF_GroupEnable', group)
        ch = group * 4
        for precision in range(6):
            c.device(ch, 0x2a, precision)
        c.route(ch, 2)
        for work in (0, 1):
            c.port(2, 0, pixel=0x2a, work=work)
        c.port(2, 1, pixel=0x2a, work=1)
        c.step('group off', 'MHal_VIF_GroupDisable', group)


def clocks_and_fields(c):
    c.start()
    for ch, bits in product(range(16), (0, 0x10, 0x400, 0xffff)):
        bank = 0x1304 + ch // 4
        c.seed((bank, 0x30, bits), (bank, 0x3c, bits))
        c.step(f'BT field {ch}', 'HalVif_Bt656Field', ch, ours_fn='vif_bus_field')
        c.step(f'YC order {ch}', 'HalVif_ITU_TDM_GetYCOutSwap', ch, ours_fn='vif_bus_yc_swap')
    for group, pad in product(range(4), (0, 1, 2, 3, 255)):
        c.group(group, 4, pad=pad)
        c.device(group * 4, 0, 1)


def refusals(c):
    c.start()
    for intf in (0, 1, 2, 3, 4):
        c.group(0, intf)
        c.device(0, 0, 1)
        for pipe in (2, 4):
            c.route(0, pipe)
            for w in c.worlds:
                w.efuse(cut_down=True)
            c.port(pipe, 1, work=1)
            for w in c.worlds:
                w.efuse()
            c.port(pipe, 1)
            if pipe == 4:
                c.port(pipe, 0)


def yuv_ports(c):
    c.start()
    for intf in (0, 2, 3, 4):
        c.group(0, intf)
        c.step('group on', 'MHal_VIF_GroupEnable', 0)
        c.device(0, 0, 1)
        for hdn in (0, 1, -1):
            c.route(0, 2, hdn)
            for pixel, work in product((0, 0xe, 0xf, 0x10, 0x2a, 0x2b, 0x2c, 0x2d, 0x55), (0, 1)):
                c.port(2, 0, pixel=pixel, work=work)
            for pixel in (0, 0x2a, 0x2b, 0x2c, 0x2d, 0x55):
                c.port(2, 1, pixel=pixel, work=1)
        for fbc, fields in product((0, 1), (0, 1)):
            c.port(2, 0, pixel=0, work=1, fbc=fbc, fields=fields)
            c.port(2, 0, pixel=0x2a, work=1, fbc=fbc, fields=fields)
        before = c.worlds[0].riu_rd16(0x1304, 0x06)
        c.seed((0x1304, 0x06, before | 0x1000))
        if intf != 4:
            c.port(2, 0, pixel=0, work=1)
        c.port(2, 1, pixel=0, work=1)
        c.step('group off', 'MHal_VIF_GroupDisable', 0)


def alternate_pins(c):
    pins(c, alternate=True)


def hdr_yuv(c):
    c.start()
    c.group(0, 4, mux=3, hdr=1)
    c.step('HDR group on', 'MHal_VIF_GroupEnable', 0)
    c.device(0, 0, 1)
    for hdn, fbc in product((0, 1), (0, 1)):
        c.route(0, 0, hdn)
        c.port(0, 0, pixel=0, work=1, fbc=fbc)
        c.port(0, 0, pixel=0x2b, work=1, fbc=fbc)
        c.port(0, 1, pixel=0x2b, work=1, fbc=fbc)
    c.step('HDR group off', 'MHal_VIF_GroupDisable', 0)


def dma_reset(c):
    c.start()
    for revision in (0, 1):
        for w in c.worlds:
            w.set_revision(revision)
        c.seed((0x1302, 0x09, 0xa5f9))
        c.step(f'WDMA reset at revision {revision}', 'MHal_VIF_DevReset', 0, 1)


def main():
    parser = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    parser.add_argument('--vendor', type=Path, default=VENDOR)
    parser.add_argument('--ours', type=Path, default=OURS)
    cases = (pins, alternate_pins, bt_groups, bt_devices, clocks_and_fields,
             parallel, refusals, yuv_ports, hdr_yuv, dma_reset)
    args = parser.parse_args()
    count = 0
    exports = set()
    for case in cases:
        c = Compare(args.vendor, args.ours)
        case(c)
        c.step('MHal deinit', 'MHal_VIF_Deinit')
        c.step('remove', 'DrvVif_Deinit', output=lambda w: w.resources())
        count += c.count
        exports.update(EXPORTS & c.calls.keys())
        print(f'{case.__name__}: {c.count}/{c.count} checks passed', flush=True)
    check(exports, EXPORTS, 'bus exports exercised')
    print(f'{count}/{count} checks passed; {len(exports)}/{len(EXPORTS)} bus exports exercised')


if __name__ == '__main__':
    main()
