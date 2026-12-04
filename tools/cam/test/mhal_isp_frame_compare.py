#!/usr/bin/env python3
"""Compare ISP frame under ARM32 emulation.

Usage: mhal_isp_frame_compare.py [--ours KO] [--vendor KO]
"""

import argparse
from pathlib import Path
import struct

from isp_world import (OURS, BOOT_IQ, IQ_FILE, VENDOR, IspWorld, bringup, channel_at, channel_size, check, cmdq_view, kernel_3a,
                       mid_at, realtime, words)

MASK = 0xffffffff
WORK_DATA_BYTES = 0x44


def put(w, addr, *data):
    w.ko.write(addr, words(*data))


def wide(number):
    return number & MASK, number >> 32


def queue_suite(w):
    queue = w.ko.alloc(bytes(0x34))
    check(w.call('IspMidWorkCreate', [queue]), 0, 'work queue creation')
    data = w.ko.alloc(bytes(WORK_DATA_BYTES))
    label = w.ko.alloc(b'frame-test\0')
    received = []

    def record(m, a):
        received.append(m.u32(a[0]))
        return 0

    cb = w.callback('test_frame_work', record)
    frame = 0x3100000010

    def add(due, value):
        put(w, data, value)
        return w.call('IspMidWorkAdd', [queue, 0, *wide(due), cb, 1, data, label, 0])

    def execute(due, kind=1, replay=False):
        return w.call('IspMidWorkExecute', [queue, 0, *wide(due), kind, int(replay)])

    for i in range(32):
        check(add(frame + i, i), 0, f'work slot {i}')
    check(add(frame + 32, 32), MASK, 'queue overflow')
    check(add(frame + 1, 101), 0, 'replace an entry in a full queue')
    check(execute(frame + 1, kind=2), MASK, 'work type filter')
    check(execute(frame + 1), 0, 'run the due replacement')
    check(execute(frame + 1), MASK, 'consume a scheduled item once')
    check(execute(frame + 1, replay=True), 0, 'replay retained frame-mode item')
    check(received, [101, 101], 'no callback for expired item')
    check(w.call('IspMidWorkFlush', [queue]), 0, 'work queue flush')
    check(execute(frame + 2, replay=True), MASK, 'flush clears replay data')
    check(w.call('IspMidWorkDestroy', [queue]), 0, 'work queue release')


def channel_fixture(w):
    ch = w.ko.alloc(bytes(channel_size(w.ko)))
    put(w, mid_at(w.ko, 'active_channel'), 0)
    put(w, mid_at(w.ko, 'channel'), ch)
    w.ko.write(ch + channel_at(w.ko, 'opened'), b'\x01')
    return ch


def delay_suite(w):
    ch = channel_fixture(w)
    put(w, ch + channel_at(w.ko, 'plane.gain_delay'), 4, 1)
    check(w.call('CameraIsp_WorkQueueInit', [ch]), 0, 'channel work queue')
    w.call('CameraIsp_3A_FrameCntInit', [ch, 0])
    offsets = struct.unpack('<4I', w.ko.read(ch + channel_at(w.ko, 'shutter_offset'), 16))
    check(offsets, (3, 0, 3, 1), 'offsets from unequal sensor delays')
    put(w, ch + channel_at(w.ko, 'ae_out.long_exp'), 430, 2200, 1024)
    starts = 0x100000002
    check(w.call('CameraIsp_AddSensorShutterGainWorkQueue',
                 [w.vif_channel, ch, *wide(starts), *offsets[:2]]), 0, 'queue exposure ahead of sensor delay')
    for i, operation in enumerate(('DrvSensorSetGain', None, None, 'DrvSensorSetUs')):
        old = (w.sensor_us, w.sensor_gain)
        step = w.step(f'sensor work {i}', 'IspMidWorkExecute',
                      [ch + channel_at(w.ko, 'work'), 0, *wide(starts + i), 1, 0])
        calls = [event[1] for event in step['events'] if event[0] == 'boundary']
        check(calls, [operation] if operation else [], 'sensor operation order')
        expected = (430 if i == 3 else old[0], 2200 if i == 0 else old[1])
        check((w.sensor_us, w.sensor_gain), expected, 'scheduled exposure')
    check(w.call('CameraIsp_WorkQueueDeInit', [ch]), 0, 'channel work closed')


def metadata_suite(w):
    ch = channel_fixture(w)
    out = w.ko.alloc(bytes(24))
    instance = w.ko.alloc(bytes(0xa4))

    def publish(frame, shutter, gain, ct):
        put(w, ch + channel_at(w.ko, 'frame'), *wide(frame))
        put(w, ch + channel_at(w.ko, 'history_slot'), 0)
        put(w, ch + channel_at(w.ko, 'shutter_history[3]'), shutter)
        put(w, ch + channel_at(w.ko, 'gain_history[3]'), gain)
        put(w, ch + channel_at(w.ko, 'ct_history'), ct)
        check(w.call('CameraIsp_SaveFrameMetaDataInfoToPool', [ch]), 0, 'metadata publish')

    def timestamp(value):
        put(w, out, *wide(value))
        check(w.call('MHalVpeIspNextFramePTS', [instance, 0, out]), 1, 'timestamp accepted')

    def lookup(value):
        put(w, out, *wide(value), 0, 0, 0, 0xaabbccdd)
        result = w.call('CameraIsp_GetFrameMetaDataInfo', [0, out])
        if result:
            return None
        shutter, gain, ct, tail = struct.unpack('<4I', w.ko.read(out + 8, 16))
        check(tail, 0xaabbccdd, 'metadata output boundary')
        return shutter, gain, ct

    first = 0x123400000000
    for i in range(17):
        publish(i + 1, i + 50, i + 1000, i + 5000)
        timestamp(first + i)
        check(lookup(first + i), (i + 50, i + 1000, i + 5000), 'PTS lookup')
    check(lookup(first), None, 'evicted timestamp')
    publish(19, 444, 333, 222)
    timestamp(first + 1)
    check(lookup(first + 1), (444, 333, 222), 'replace repeated timestamp at the insertion cursor')
    check(lookup(first + 1), (444, 333, 222), 'repeat metadata read')
    check(lookup(first + 17), None, 'absent timestamp')
    check(w.call('MHalVpeIspNextFramePTS', [instance, 0, 0]), 0, 'null PTS')
    w.call('IspLogSetEn', [2, 1])
    for ch_id, data in ((40, out), (0, 0)):
        step = w.step('refused metadata read', 'CameraIsp_GetFrameMetaDataInfo', [ch_id, data])
        check((step['ret'] & 0xffffffff, step['prints']),
              (0xffffffff, [f'CameraIsp_GetFrameMetaDataInfo, ch:{ch_id} data:NULL\n']), 'refused metadata read log')


def batch_suite(w):
    list(bringup(w))
    inst = w.new_instance()
    check(w.input(inst), 1, 'realtime batch open')
    ch = w.channel()
    capacity = 0x8000 // 8
    record = struct.pack('<IHH', 0x131110, 4, 7)
    block = w.ko.alloc(record * capacity)
    writer = mid_at(w.ko, 'writer')
    write_multi = w.ko.u32(mid_at(w.ko, 'writer.write_multi'))

    def active_count():
        active = w.ko.u32(mid_at(w.ko, 'batches.slot'))
        return w.ko.u32(mid_at(w.ko, 'batches.count') + active * 4)

    w.call('CameraIspCmdqBuffer_GetNextWrBufPtr', [ch])
    initial = active_count()
    w.call(write_multi, [writer, block, capacity - initial])
    check(active_count(), initial, 'multi-write at the limit leaves the batch intact')
    w.call(write_multi, [writer, block, capacity - initial - 1])
    check(active_count(), capacity - 1, 'multi-write fills the batch up to the last slot')
    w.call('CameraCmdqBufModeRegW', [writer, 0x131110, 0x111])
    check(active_count(), capacity, 'single write fills last slot')
    w.call('CameraCmdqBufModeRegWM', [writer, 0x131110, 0x222, 0xffff])
    check(active_count(), capacity, 'overflow drops the next write')
    w.call('CameraIspCmdqBuffer_GetNextWrBufPtr', [ch])
    check(active_count(), capacity, 'unsent writes follow the next batch slot')
    active = w.ko.u32(mid_at(w.ko, 'batches.slot'))
    item = w.ko.u32(mid_at(w.ko, 'batches.items') + active * 4)
    buffer = w.call('BufGetVirtAddr', [item])
    check(struct.unpack('<IHH', w.ko.read(buffer + (capacity - 1) * 8, 8)),
          (0x131110, 0x111, 0xffff), 'overflow preserved the last valid write')
    w.call('MHalVpeIspInputClose', [inst])
    check(w.ko.u32(mid_at(w.ko, 'target')), 0, 'close clears the target')
    check(w.dma, {}, 'close frees batch DMA')


def index_suite(w):
    ch = channel_fixture(w)
    check(w.call('CameraIspCmdqBuffer_IndexMode_Init', [0, ch]), 0, 'index allocation')
    check(w.call('CameraIspCmdqBuffer_IndexMode_Enable', [2, ch, 1]), 0, 'index enable')
    check(w.call('CameraIspCmdqBuffer_IndexMode_RegWM', [ch, 0x131120, 0x003d, 0x00ff]), 0, 'index first field')
    check(w.call('CameraIspCmdqBuffer_IndexMode_RegWM', [ch, 0x131120, 0x05c0, 0x0ff0]), 0, 'index merge')
    check(w.call('CameraIspCmdqBuffer_IndexMode_RegWM', [ch, 0x135000, 1, 1]), MASK, 'index bank range')
    w.call('CameraIspCmdqBuffer_IndexMode_KickoffSlave', [w.mi_service, ch])
    check(w.ko.u32(ch + channel_at(w.ko, 'index.count')), 5, 'one indexed command for a repeated register')
    commands = w.ko.u32(ch + channel_at(w.ko, 'index.commands'))
    actual = list(struct.iter_unpack('<HHI', w.ko.read(commands, 5 * 8)))
    check(actual, [(0, 0xa502, 0x1009817d), (0xf000, 0x05cd, 0x10098890),
                   (0, 0xa5a5, 0x1009817e), (0, 1, 0x1009817f), (0, 0x5a5a, 0x1009817c)],
          'index batch encoding and kickoff tags')
    check(w.call('CameraIspCmdqBuffer_IndexMode_DeInit', [ch]), 0, 'index release')
    check(w.dma, {}, 'index releases DMA')


def frame_trace(w, scenario, boot):
    observed = {'DoAe', 'DoAwb', 'DoIq', 'DoIqPerFrame', 'FrameStartProc', 'FrameDoneProc'}
    sensor = {'DrvSensorTryGain', 'DrvSensorTryShutter', 'DrvSensorSetUs',
              'DrvSensorSetGain', 'DrvSensorAeNotify'}
    trace = []
    for step in scenario(w, boot):
        events = []
        for item in step['events']:
            kind, *args = item
            if kind in ('worker', 'cmdq-command', 'cmdq-kick', 'cmdq-write', 'cmdq-discard'):
                events.append(item)
            elif kind == 'entry' and args[0] in observed:
                events.append(item[:3])
            elif kind == 'boundary' and args[0] in sensor:
                events.append(item)
        if events:
            trace.append((step['step'], queued_as_run(events)))
    return trace


def queued_as_run(events):
    """Each run of queued commands, and of the writes the queue then runs, as the hardware runs them (cmdq_view):
    the parts that queue them may merge and order their plain register writes their own way."""
    result, run, kind = [], [], None
    for item in events + [None]:
        here = item and item[0]
        if here != kind and run:
            result += [(kind, *c) if kind == 'cmdq-command' else (kind, *c[1:]) for c in cmdq_view(run)]
            run = []
        kind = here
        if here == 'cmdq-command':
            run.append(item[1:])
        elif here == 'cmdq-write':
            bank, reg, value, mask = item[1:]
            run.append(('write', bank << 8 | reg << 1, value, mask))
        elif here == 'cmdq-kick':
            result.append(item[:1])  # its count is of the commands as queued
        elif item:
            result.append(item)
    return result


def compare_trace(stock, ours, scenario, boot, iq):
    left = frame_trace(IspWorld(stock, iq), scenario, boot)
    right = frame_trace(IspWorld(ours, iq), scenario, boot)
    check(len(right), len(left), 'trace step count')
    for (name, old), (other, new) in zip(left, right):
        check(other, name, 'trace step')
        check(len(new), len(old), f'{name} trace length')
        for pos, (got, expected) in enumerate(zip(new, old)):
            check(got, expected, f'{name} event {pos}')


def main():
    parser = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    parser.add_argument('--vendor', type=Path, default=VENDOR)
    parser.add_argument('--ours', type=Path, default=OURS, help='our full mhal.ko')
    args = parser.parse_args()
    boot, iq = BOOT_IQ.read_bytes(), IQ_FILE.read_bytes()
    groups = 0

    for label, path in (('stock', args.vendor), ('ours', args.ours)):
        for test in (queue_suite, delay_suite, metadata_suite, index_suite, batch_suite):
            test(IspWorld(path, iq))
            groups += 1
            print(f'{label}: {test.__name__} passed', flush=True)
    for scenario in (realtime, kernel_3a):
        compare_trace(args.vendor, args.ours, scenario, boot, iq)
        groups += 1
        print(f'ours: {scenario.__name__} trace matches stock', flush=True)
    print(f'{groups} frame check groups passed')


if __name__ == '__main__':
    main()
