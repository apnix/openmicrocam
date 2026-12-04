#!/usr/bin/env python3
"""Compare frame and debug paths against stock VIF in the ARM32 VIF world.

Usage: mhal_vif_frame_compare.py [--vendor KO] [--ours KO] [--scenario NAME]
"""

import argparse
from pathlib import Path
import struct

import klayout
from mhal_vif_core_compare import CoreWorld
from vif_world import (FRAME_US, REPO, VENDOR, VIF_BANKS, hardware_view,
                       check, frame, words)

OURS = REPO / 'kmods/microcam-mhal/mhal.ko'
EXPORTS = {
    'MHal_VIF_QueueFrameBuffer', 'MHal_VIF_QueryFrames', 'MHal_VIF_DequeueFrameBuffer',
    'MHal_VIF_PortStatQuery', 'MHal_VIF_DevReset', 'MHal_VIF_RegisterGetPtsCallback',
    'DrvVif_DoVifFrameEndCb', 'DrvVifGetRtHdrBufHandle', 'DrvVif_GetSensorFrmCnt64',
    'MHal_Vif_GetSensorFrmCnt64', 'DrvVif_GetTotalFrameCount', 'DrvVif_ResetTotalFrameCount',
}
CONFIG_CALLS = {
    'MHal_VIF_GroupSetConfig': (1, 0x30),
    'MHal_VIF_DevSetConfig': (1, 0x28),
    'MHal_VIF_PipeSetConfig': (2, 8),
    'MHal_VIF_PortSetConfig': (2, 40),
    'MHal_VIF_QueueFrameBuffer': (2, 88),
}
DEBUG_CALLS = {
    'MHal_VIF_SetMclk': 2,
    'MHal_VIF_GroupEnable': 1,
    'MHal_VIF_GroupDisable': 1,
    'MHal_VIF_DevEnable': 1,
    'MHal_VIF_DevDisable': 1,
    'MHal_VIF_InputMask': 2,
    'MHal_VIF_QueryFrames': 2,
    'MHal_VIF_DequeueFrameBuffer': 2,
    'DrvVif_SensorReset': 2,
    'VIFPipeDbgSetEn': 2,
}


class FrameWorld(CoreWorld):
    """Keep the VIF core and frame live. Only the shared services are stand-ins."""

    def __init__(self, ko, *, vendor, revision=0, package=0, yuv_hdn=0):
        super().__init__(ko, vendor=vendor)
        self.set_revision(revision)
        self.ko.h['Chip_Get_Package_Type'] = lambda m, a: package
        self.ispscl_replies['DrvIspScl_Yuv2B_H_DN_Status'] = yuv_hdn
        self.debug = False
        for name, (index, size) in CONFIG_CALLS.items():
            self.at_entry(name, self.observe_call(name, index, size))
        for name, count in DEBUG_CALLS.items():
            self.at_entry(name, self.observe_call(name, count))
        old_file_write = self.ko.h['vfs_write']

        def write_file(m, a):
            if self.files.get(a[0]) == '/tmp/vif-autotest':
                self.rec('autotest-text', m.read(a[1], a[2]).decode())
            return old_file_write(m, a)

        self.ko.h['vfs_write'] = write_file

    def switch_fence(self, dma, wrong):
        return self.fence_switch(dma, wrong=wrong)

    def observe_call(self, name, count, size=0):
        def observe(a):
            if self.debug:
                data = [*a[:count]]
                if size:
                    data.append(self.ko.read(a[count], size).hex())
                self.rec('debug-call', name, data)
        return observe

    def debug_write(self, text):
        self.debug = True
        try:
            return super().debug_write(text)
        finally:
            self.debug = False


def trace(events, label):
    """The step as the hardware sees it (hardware_view); normalize callback addresses."""
    result = []
    for event in events:
        kind = event[0]
        if kind == 'isrcb-register':
            event = event[:2]
        elif kind == 'dt-read':
            continue
        elif kind == 'table-write':
            payload = 1 if event[2] == 1 else 2 if event[2] == 3 else 4
            event = [*event[:4], event[4][:payload]]
        elif kind == 'write':
            bank, reg = event[1:3]
            if label == 'remove' and bank in VIF_BANKS and reg in (0x60, 0x64, 0x6a):
                # Core teardown masks and clears the sources before freeing the IRQ.
                continue
        elif ((kind == 'file-write-bad' or event == ['file-close', -2])
              and label == 'dqframe failed open'):
            # The reference passes the failing open result to write and close.
            # The replacement returns from the file helper and frees the same buffer.
            continue
        result.append(event)
    return hardware_view(result)


def packed(data):
    return lambda world: world.ko.alloc(data)


def word_args(*values):
    return packed(words(*values))


def output(size, index):
    return lambda w, args: w.ko.read(args[index], size)


class Compare:
    def __init__(self, vendor, ours, verbose):
        self.modules = vendor, ours
        self.count = 0
        self.steps = 0
        self.verbose = verbose
        self.worlds = []
        self.exports = set()
        # Mercury6 has one package: on 7.3 our border answers 0 and the other packages' paths are 4.9's
        self.packages = klayout.release(str(ours)) == '4.9.227'

    def equal(self, got, want, label):
        check(got, want, label)
        self.count += 1

    def step(self, label, fn, *args, out=None, wide=False, void=False, print_count=False):
        observations = []
        for w in self.worlds:
            if observations:
                w.expect_boundary((event[1], event[2], event[3])
                                  for event in observations[0][0]['events'] if event[0] == 'boundary')
            inputs = [a(w) if callable(a) else a for a in args]
            now = w.now_us
            before = len(w.irq_sleeps), len(w.lock_sleeps)
            target = getattr(w, fn[1:]) if fn.startswith(':') else fn
            step = w.step(label, target, inputs, wide=wide,
                          output=None if out is None else lambda: out(w, inputs))
            if observations:
                w.check_boundary()
            if void:
                step['ret'] = None
            observations.append((step, w.now_us - now,
                                 (len(w.irq_sleeps) - before[0], len(w.lock_sleeps) - before[1])))
        (ref, elapsed_ref, sleep_ref), (actual, elapsed, sleep) = observations
        self.equal(actual['ret'], ref['ret'], f'{label}: return/output')
        self.equal(elapsed, elapsed_ref, f'{label}: elapsed')
        self.equal(sleep, sleep_ref, f'{label}: interrupt/lock sleeps')
        if print_count:
            self.equal(len(actual['prints']), len(ref['prints']), f'{label}: diagnostic count')
        want, got = trace(ref['events'], label), trace(actual['events'], label)
        if want != got:
            for i, (expected, observed) in enumerate(zip(want, got)):
                if expected != observed:
                    raise AssertionError(f'{label}: event {i}\nstock {want[max(0, i-2):i+4]!r}'
                                         f'\n ours {got[max(0, i-2):i+4]!r}')
        self.equal(len(got), len(want), f'{label}: event count, tail stock={want[len(got):]} ours={got[len(want):]}')
        self.count += len(want)
        self.steps += 1
        if fn in EXPORTS:
            self.exports.add(fn)
        if self.verbose:
            print(f'{label} OK', flush=True)
        return ref['ret']

    def setup(self, *, pipe=1, port=0, hdr=0, width=640, height=480, precision=1, fbc=0,
              pixel=0x2a, out_pixel=0x2a, frame_mode=1, intf=4, mux=0, fields=0, rate=0,
              revision=0, package=0, yuv_hdn=0):
        if self.worlds:
            self.close()
        package = package if self.packages else 0
        self.worlds = [FrameWorld(ko, vendor=i == 0, revision=revision, package=package, yuv_hdn=yuv_hdn)
                       for i, ko in enumerate(self.modules)]
        self.pipe, self.port = pipe, port
        self.channels = range(2 if hdr else 1)
        self.width, self.height = width, height
        self.pixel, self.work, self.fbc, self.fields, self.rate = out_pixel, frame_mode, fbc, fields, rate
        self.step('registry', 'ISRCB_EarlyInit')
        self.step('probe', 'DrvVif_Init', out=lambda w, a: w.resources())
        self.step('MHal init', 'MHal_VIF_Init')
        self.step('pad map', 'MHal_VIF_SetVIFDev2SensorPadMux', 0, word_args(0, 0, 1, 2, 3))
        grp = word_args(intf, mux, hdr, *([0] * 9))
        self.step('group config', 'MHal_VIF_GroupSetConfig', 0, grp, lambda w: w.mem_ops)
        self.step('group enable', 'MHal_VIF_GroupEnable', 0)
        for ch in self.channels:
            self.seed_received(ch)
            dev = packed(struct.pack('<4H8I', 0, 0, width, height, pixel, precision, *([0] * 6)))
            self.step(f'device {ch} config', 'MHal_VIF_DevSetConfig', ch, dev)
            self.step(f'device {ch} enable', 'MHal_VIF_DevEnable', ch)
        self.step('route', 'MHal_VIF_PipeSetConfig', 0, pipe, word_args(1, 0))
        for event in (0, 1, 2, 4):
            self.step(f'event callback {event}', 'MHal_VIF_RegisterEventCallback',
                      0, event, lambda w: w.event_cb, 0, 0x100 + event)
        self.step('PTS callback', 'MHal_VIF_RegisterGetPtsCallback', lambda w: w.pts_cb)
        self.configure(1)
        if hdr:
            for w in self.worlds:
                w.delayed_line(300)
        self.step('unmask', 'MHal_VIF_InputMask', 0, 0)

    def close(self):
        self.step('release route', 'MHal_VIF_PipeSetConfig', 0, self.pipe, word_args(0, 0))
        for ch in self.channels:
            self.step(f'device {ch} disable', 'MHal_VIF_DevDisable', ch)
        self.step('group reset', 'MHal_VIF_GroupReset', 0, 0)
        self.step('group disable', 'MHal_VIF_GroupDisable', 0)
        self.step('MHal deinit', 'MHal_VIF_Deinit')
        self.step('remove', 'DrvVif_Deinit', out=lambda w, a: w.resources())
        self.worlds = []

    def configure(self, on):
        data = struct.pack('<2I4H6I', on, self.fbc, 0, 0, self.width, self.height,
                           self.height, self.width, self.work, self.pixel, self.rate, self.fields)
        return self.step('port on' if on else 'port off', 'MHal_VIF_PortSetConfig',
                         self.pipe, self.port, packed(data))

    def seed_received(self, ch=0, *, field=0):
        for w in self.worlds:
            w.received(ch, self.width, self.height, field=field)

    def fire(self, bits, *, ch=0, elapsed=0):
        self.step(f'IRQ {ch} bits {bits}', ':irq', ch, bits, elapsed,
                  out=lambda w, a: w.irq_status(ch))

    def queue(self, addr, cookie=0x42, *, both=False, print_count=False):
        data = bytearray(frame(addr, cookie, self.width, self.height))
        if both:
            struct.pack_into('<I', data, 0x3c, 3)
        return self.step('queue', 'MHal_VIF_QueueFrameBuffer', 0, self.port, packed(data),
                         print_count=print_count)

    def query(self):
        return self.step('query', 'MHal_VIF_QueryFrames', 0, self.port, word_args(0xa9a9a9a9),
                         out=output(4, 2))

    def dequeue(self):
        return self.step('dequeue', 'MHal_VIF_DequeueFrameBuffer', 0, self.port,
                         packed(bytes([0xa9]) * 0x58), out=output(0x58, 2))

    def stat(self):
        return self.step('stats', 'MHal_VIF_PortStatQuery', self.pipe, self.port,
                         packed(bytes([0xa9]) * 0x34), out=output(0x34, 2))

    def fence(self, dma, wrong=False):
        # fence_switch's wrong argument is keyword-only.
        self.step('fence switch', ':switch_fence', dma, wrong)

    def done(self, dma, field_address=None):
        self.step('WDMA done', ':complete', dma, field_address)

    def debug(self, command, label=None):
        self.step(label or command, ':debug_write', command)


def formats(c):
    for precision in range(4):
        for fbc in (0, 1):
            c.setup(precision=precision, fbc=fbc, width=1280 if fbc else 643, height=481,
                    package=2 if precision == 2 else 0)
            c.stat()
            c.configure(0)


def buffers(c):
    c.setup()
    c.query()
    c.dequeue()
    c.configure(0)
    c.configure(1)
    for n in range(9):
        c.queue(0x200000 + n * 0x100000, n)
    c.query()
    c.stat()
    c.configure(0)
    c.configure(1)
    c.debug('pdbg 1 1')
    c.queue(0x200000, print_count=True)
    c.debug('pdbg 1 0')
    c.queue(0x300000, 0x43)
    c.queue(0x400000, 0x44)
    c.fire(2)
    c.query()
    c.fire(2)
    c.fence(1, wrong=True)
    c.fire(1, elapsed=FRAME_US)
    c.query()
    c.done(1)
    c.fence(1)
    c.fire(1, elapsed=FRAME_US)
    c.query()
    c.dequeue()
    c.stat()
    c.configure(0)
    c.done(1)
    c.configure(1)
    c.stat()
    c.queue(0)
    c.queue(0x600000)
    c.fire(2)
    c.fire(2)
    c.fence(1)
    c.fire(1, elapsed=FRAME_US)
    c.done(1)
    c.query()
    c.stat()
    c.configure(0)


def counts_and_reset(c):
    c.setup(pipe=5)
    for kind in (0, 1, 2, 3):
        c.step(f'reset {kind}', 'MHal_VIF_DevReset', 0, kind)
    c.queue(0x200000)
    c.fire(2)
    c.fire(1, elapsed=FRAME_US)
    for ch in (0, 5, 0x15, 0xffffffff):
        c.step(f'low/high count {ch}', 'DrvVif_GetSensorFrmCnt64', ch, wide=True)
    for dev in (0, 5, 16):
        c.step(f'MHal low/high count {dev}', 'MHal_Vif_GetSensorFrmCnt64', dev, wide=True)
    for w in c.worlds:
        wide = 0xabcd12345678
        if w.vendor:
            w.call('DrvVif_SetMetaDataCnt', [5, 0, wide & 0xffffffff, wide >> 32])
        else:
            w.ko.write(w.ko.syms['sensor_count'] + 8 * 5, struct.pack('<Q', wide))
    for getter in ('DrvVif_GetSensorFrmCnt64', 'MHal_Vif_GetSensorFrmCnt64'):
        c.step(f'{getter} with nonzero high word', getter, 5, wide=True)
    c.step('HDR handle', 'DrvVifGetRtHdrBufHandle')
    c.step('frame end', 'DrvVif_DoVifFrameEndCb', 0, void=True)
    c.step('total frames', 'DrvVif_GetTotalFrameCount', 0)
    c.step('reset total', 'DrvVif_ResetTotalFrameCount', void=True)
    c.step('total frames after reset', 'DrvVif_GetTotalFrameCount', 0)
    c.configure(0)


def paired_and_port1(c):
    c.setup(hdr=1)
    c.queue(0x200000)
    c.queue(0x400000)
    c.fire(2)
    c.fire(2)
    c.fence(1)
    c.fence(2, wrong=True)
    c.fire(1, ch=1, elapsed=FRAME_US)
    c.done(1)
    c.done(2)
    c.query()
    c.dequeue()
    c.stat()
    c.configure(0)
    c.setup(port=1, pixel=0, yuv_hdn=1)
    c.queue(0x200000)
    c.queue(0x400000)
    c.fire(2)
    c.fire(2)
    c.fence(9)
    c.fire(1, elapsed=FRAME_US)
    c.done(9)
    c.query()
    c.dequeue()
    c.stat()
    c.step('metadata port 1', 'DrvVif_GetSensorFrmCnt64', 9, wide=True)
    c.step('reset port 1', 'MHal_VIF_DevReset', 0, 2)
    c.configure(0)


def fields(c):
    for paired in (True, False):
        c.setup(intf=0, pixel=0, out_pixel=0, fields=1, width=640, height=480)
        c.queue(0x200000, both=True)
        c.queue(0x400000, both=True)
        for n, parity in enumerate((0, int(paired), 0)):
            c.seed_received(field=parity)
            c.fire(2)
            c.fence(1)
            base = 0x200000 if n < 2 else 0x400000
            c.done(1, base + parity * c.width * 2)
            c.fire(1, elapsed=FRAME_US)
            c.stat()
        c.query()
        c.dequeue()
        c.configure(0)


def capped(c):
    for cap, width, height, hdr in ((False, 3840, 2160, 0), (True, 640, 480, 0),
                                    (True, 3840, 2160, 0), (True, 1920, 1080, 0), (True, 2560, 1440, 1)):
        c.setup(hdr=hdr, width=width, height=height)
        for w in c.worlds:
            w.efuse(cap=cap)
        c.queue(0x1000000)
        c.queue(0x3000000)
        c.fire(2)
        c.fire(2)
        for _ in range(9):
            c.fire(1, elapsed=FRAME_US)
            if hdr:
                c.fire(1, ch=1)
        c.stat()
        c.configure(0)


def bt_stats(c):
    """The received width of a multiplexed BT656 / BT1120 input is divided by the mux."""
    for intf in (0, 2, 3):
        c.setup(intf=intf, mux=1, pixel=0, out_pixel=0)
        c.stat()
        c.configure(0)


def realtime_debug(c):
    c.setup(frame_mode=0, width=3840, height=2160)
    for _ in range(4):
        c.fire(1, elapsed=FRAME_US // 2)
        c.fire(2, elapsed=FRAME_US - FRAME_US // 2)
    c.stat()
    c.step('interrupts text', ':sysfs', 'vif_ints')
    c.step('geometry text', ':sysfs', 'vif_info')
    c.step('open', ':fops', 'open', 0, 0)
    c.step('read', ':fops', 'read', 0, 0, 0, 0)
    c.step('unrelated ioctl', ':fops', 'ioctl', 0, 0, 0)
    c.step('other V ioctl', ':fops', 'ioctl', 0, 0x5643, 0)
    c.step('reset ioctl', ':fops', 'ioctl', 0, 0x80605642, packed(bytes(96)))
    c.step('reset ioctl, no such pad', ':fops', 'ioctl', 0, 0x80605642, packed(struct.pack('<24I', 9, 1, *[0] * 22)))
    for w in c.worlds:
        w.copy_limit = 4
    c.step('short ioctl', ':fops', 'ioctl', 0, 0x80605642, packed(bytes(96)))
    c.debug('pdbg 1 1', 'short write')
    for w in c.worlds:
        w.copy_limit = None
    c.debug('unknown')
    c.debug('pdbg 1 1')
    c.debug('autotest 0 /tmp/vif-autotest 30000')
    c.debug('pdbg 1 0')
    c.step('release', ':fops', 'release', 0, 0)
    c.configure(0)
    c.close()


def debug_commands(c):
    c.setup()
    for text in ('groupcfg 0 4 3 0 0 1', 'mclk_ext 0', 'groupen 0 0', 'groupen 0 1',
                 'devcfg 0 0 10 0 0 640 480', 'deven 0 0', 'deven 0 1',
                 'pipecfg 0 1 1 0'):
        c.debug(text)
    c.configure(0)
    for text in ('portcfg 1 0 1 1 0 0 0 640 480 1 640 480',
                 'mask 0 1', 'mask 0 0', 'alloc_buf 0 64', 'qframe_buf 0 0 10 640 480 0',
                 'free_buf 0', 'dqframe_cus_buf 0'):
        c.debug(text)
    for w in c.worlds:
        w.alloc_error = True
    c.debug('qframe 0 0 10 640 480', 'qframe failed allocation')
    for w in c.worlds:
        w.alloc_error = False
    c.debug('qframe 0 0 10 640 480')
    c.debug('qframe 0 0 10 640 480')
    c.debug('qframe_cus_buf 0 0 10 640 480 23000000')
    c.fire(2)
    c.fire(2)
    c.fence(1)
    c.fire(1, elapsed=FRAME_US)
    c.done(1)
    c.fence(1)
    c.fire(1, elapsed=FRAME_US)
    for w in c.worlds:
        w.file_error = True
    c.debug('dqframe 0 /tmp/vif.raw', 'dqframe failed open')
    for w in c.worlds:
        w.file_error = False
    c.fire(2)
    c.done(1)
    c.fire(1, elapsed=FRAME_US)
    c.debug('dqframe 0 /tmp/vif.raw')
    c.debug('qframe_cus_buf 0 0 10 640 480 24000000')
    c.fire(2)
    c.fence(1)
    c.fire(1, elapsed=FRAME_US)
    c.done(1)
    c.debug('dqframe_cus_buf 0')
    c.configure(0)


def main():
    scenarios = (formats, buffers, counts_and_reset, paired_and_port1, fields, capped, bt_stats,
                 realtime_debug, debug_commands)
    parser = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    parser.add_argument('--vendor', type=Path, default=VENDOR)
    parser.add_argument('--ours', type=Path, default=OURS)
    parser.add_argument('--scenario', choices=tuple(fn.__name__ for fn in scenarios))
    parser.add_argument('--verbose', action='store_true')
    args = parser.parse_args()
    comparison = Compare(args.vendor, args.ours, args.verbose)
    for scenario in scenarios:
        if args.scenario in (None, scenario.__name__):
            scenario(comparison)
    comparison.close()
    if args.scenario is None:
        check(comparison.exports, EXPORTS, 'frame exports exercised')
    print(f'{comparison.count}/{comparison.count} comparisons passed in {comparison.steps} steps; '
          f'{len(comparison.exports)}/{len(EXPORTS)} frame exports exercised')


if __name__ == '__main__':
    main()
