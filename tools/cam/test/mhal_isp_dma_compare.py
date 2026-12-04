#!/usr/bin/env python3
"""Compare the ISP DMA part with stock under ARM32 emulation.

Usage: mhal_isp_dma_compare.py [--ours KO] [--vendor KO]
"""

import argparse
from pathlib import Path
import struct

from isp_world import OURS, IQ_FILE, VENDOR, IspWorld, check, hardware_view, riu_banks, words

# Entries isp_abi.h declares void: what stock leaves in r0 is no answer.
VOID = {'DrvIsp_WdmaMiuSel', 'DrvIsp_WdmaSetFrameIndexMode', 'DrvIsp_RdmaMiuSel',
        'DrvIsp_RdmaSetFrameIndexMode', 'DrvIsp_DMA_RingBufferEnable', 'DrvIsp_DMA_DoubleBuffEnable',
        'DrvIsp_DMA_WdmaFifoConfig', 'DrvIsp_DMA_CompressEnable',
        'DrvIsp_DNREngineSoftwareResetFor1stFrame', 'DrvIsp_DNREngineParallelMode',
        'DrvIsp_DNREngineClockEnable', 'DrvIsp_3DNR_PV_Enable', 'DrvIsp_HDRReadDynamicAlign',
        'DrvIsp_DNRReadIQNoiseEst', 'DrvIsp_ROTSetFramePeriod', 'DrvIsp_WDRSetWdrLocalSize',
        'DrvIsp_WDRSetWdrLocalSizeEX', 'DrvIsp_WDRMultipleFrameEnable', 'DrvIsp_ROTEngineDeInit',
        'DrvIsp_NE_EngineDeInit'}


def halfwords(*values):
    return struct.pack(f'<{len(values)}H', *(v & 0xffff for v in values))


def dnr_config(width, height, bayer, compression, arrangement, history_mode, read, write):
    cfg = bytearray(0x48)
    struct.pack_into('<2H5I', cfg, 0, width, height, bayer, compression, arrangement, 16, 1)
    struct.pack_into('<2I', cfg, 0x18, 0x2345670, 0x3456780)
    struct.pack_into('<I', cfg, 0x2c, 0x4567890)
    cfg[0x3c] = 1
    struct.pack_into('<I', cfg, 0x40, history_mode)
    cfg[0x44:0x48] = bytes((*read, *write))
    return bytes(cfg)


def rotation_config(code, width, height, depth, ring):
    cfg = bytearray(0x2c)
    struct.pack_into('<I2HI', cfg, 0, code, width, height, depth)
    struct.pack_into('<4I', cfg, 0x18, 0x1000010, 0x2000020, 0x3000030, 0x4000040)
    cfg[0x28:0x2b] = bytes((70 if ring else 0, 9, ring))
    return bytes(cfg)


def motion_config(on, code, four):
    cfg = bytearray(0x34)
    cfg[0] = on
    struct.pack_into('<I', cfg, 4, code)
    struct.pack_into('<I', cfg, 0xc, 0x5000050)
    struct.pack_into('<4I', cfg, 0x1c, 0x6000060, 0x7000070, 0x8000080, 0x9000090)
    cfg[0x2c:0x31] = bytes((0, 3, 99, 4, four))
    return bytes(cfg)


def ext_config(mode, width, height, enable, fmt, crop_on, crop, flag, auto):
    head = (width, height, 16, 8, mode, 0x1234560, 0x2345670, width * 2 + 64, width + 32)
    return (*head, enable | (fmt & 0xffff) << 16, fmt >> 16 | crop_on << 16, *crop,
            auto | 0x20b0000, flag << 24)


def setup(w):
    """Give each implementation its own hal handle, made by its own HalIsp_Init."""
    drv = w.call('DrvIsp_GetHandle')
    check(bool(drv), True, 'driver context')
    w.call('HalIsp_Init', [drv])
    hal, = struct.unpack('<I', w.ko.read(drv, 4))
    check(bool(hal), True, 'hal handle')
    w.ko.write(w.ko.syms['g_pIspHalHandler'], words(hal))
    return drv, hal


def register_suite(w):
    drv, hal = setup(w)
    cases = []

    def run(fn, *args):
        buffers = [(index, w.ko.alloc(data), len(data)) for index, data in enumerate(args)
                   if isinstance(data, bytes)]
        argv = list(args)
        for index, address, _ in buffers:
            argv[index] = address
        before = riu_banks(w)
        step = w.step(fn, fn, argv)
        writes = hardware_view(before, [e for e in step['events'] if e[0] == 'riu'])
        output = [w.ko.read(address, size) for _, address, size in buffers]
        ret = None if fn in VOID else step['ret']
        cases.append((f'{fn} #{len(cases)}', (ret, output, writes)))

    run('DrvIsp_InitSwIfWdma', drv, 0, 0, 0)
    run('DrvIsp_DeinitSwIfWdma', drv)

    # WDMA, RDMA and the raw pipes, node by node; RDMA nodes past 1 have no bank, in stock too.
    for node in (0, 1, 2, 3, 4, 7, 8, 12, 15, 16):
        for fmt, on in ((0, 1), (1, 1), (2, 1), (3, 1), (10, 1), (6, 1), (2, 0)):
            cfg = words(1920 + node, 1080, fmt, on) + bytes((node & 1, 0, 0, 0, 33, 44, 0, 0))
            run('DrvIsp_RawStorePipeConfig', drv, node, cfg)
        run('DrvIsp_RawStorePipeDisable', drv, node)
        run('DrvIsp_RawStorePipeUpdateAddr', drv, node, 0x2345678)
        run('DrvIsp_RawStorePipeUpdateAddr', drv, node, 0x80000010)
        run('DrvIsp_RawStorePipeUpdateAddr', drv, node, 0)
        run('DrvIsp_RawStorePipeTrigger', drv, node, 0)
        run('DrvIsp_WdmaMiuSel', drv, node, node % 5)
        run('DrvIsp_WdmaSetFrameIndexMode', drv, node, node & 1)
        for index in (0, 1, 2):
            run('DrvIsp_WdmaUpdateBaseAddrEx', drv, node, 0x3456780 + index, index)
            if node < 2:
                run('DrvIsp_RdmaUpdateBaseAddrEx', drv, node, 0x4567800 + index, index)
        run('DrvIsp_DMA_FbcEnable', drv, node, 1)
        run('DrvIsp_DMA_FbcEnable', drv, node, 0)
        for on, compress, ping_pong in ((1, 0, 0), (1, 1, 1), (0, 1, 0), (0, 0, 1)):
            for fmt in (0, 1, 2, 3, 4, 7, 9, 10, 11):
                run('DrvIsp_RawStorePitchAddrConfig', drv, node, on, 2592, 1944 - node, fmt,
                    0x5678900, compress, ping_pong)
    for node in (0, 1):
        for fmt, data_type, threshold, burst, trigger in (
                (0, 0, 0, 0, 0), (1, 1, 20, 0, 1), (2, 0, 0, 40, 1), (3, 1, 99, 99, 0),
                (10, 0, 7, 8, 1), (5, 0, 0, 0, 0)):
            cfg = bytearray(0x3c)
            struct.pack_into('<8I', cfg, 0, 1280 - node, 720, 4096, 40 + node, fmt, node, 1, node & 1)
            struct.pack_into('<I', cfg, 0x20, trigger)
            struct.pack_into('<3HxxHxxI', cfg, 0x28, 300, 0, trigger, node + 2, data_type)
            cfg[0x38:0x3a] = bytes((threshold, burst))
            run('DrvIsp_RawFetchPipeConfig', drv, node, bytes(cfg))
        run('DrvIsp_RawFetchPipeDisable', drv, node)
        run('DrvIsp_RawFetchPipeUpdateAddr', drv, node, 0x6789000)
        run('DrvIsp_RawFetchPipeTrigger', drv, node)
        run('DrvIsp_RdmaMiuSel', drv, node, node + 1)
        run('DrvIsp_RdmaSetFrameIndexMode', drv, node, 1)
        run('DrvIsp_DMA_RingBufferEnable', drv, node, 1)
        run('DrvIsp_DMA_RingBufferSetSize', drv, node, 0x2100 if node else 200)
        run('DrvIsp_DMA_FbdEnable', drv, node, 1)
        run('DrvIsp_DMA_FbdFrameWidth', drv, node, 5000 if node else 1920)
        run('DrvIsp_DMA_DoubleBuffEnable', drv, node, node & 1)
        run('DrvIsp_SetRdmaFenceID', drv, node, 0x55a0 + node)
        run('DrvIsp_GetRdmaFenceID', drv, node)
        for fmt in (0, 1, 3, 10, 4):
            for compress, eighth in ((0, 0), (1, 1), (1, 0)):
                run('DrvIsp_RawFetchPitchAddrConfig', drv, node, 2592, 1944, fmt, 0x789a000,
                    compress, eighth, 5184, 24)
    for value in (0, 1, 2, 3, 4):
        run('DrvIsp_DMA_FbcVsyncSelection', drv, value)
        run('DrvIsp_DMA_WdmaFifoConfig', drv, value)
    for fmt in (10, 3):
        run('DrvIsp_DMA_FbcInit', drv, fmt)
    run('DrvIsp_DMA_CompressEnable', drv, 1)
    for rdma in (0, 1):
        for fn, value in (('ISP_RDMAEnable', 1), ('ISP_RDMAReqThd', 300), ('ISP_RDMAReqBustNum', 77),
                          ('ISP_RDMAReqBlank', 90)):
            run(fn, hal, rdma, value)
        run('ISP_RDMAReset', hal, rdma)
        run('ISP_GetRdmaFenceID', hal, rdma)
    for rdma in (0, 1, 2):
        run('ISP_DmaFbdEnable', hal, rdma, 1)
        run('ISP_RdmaAutoTriggerModeSelect', hal, rdma, 21)

    # 3DNR, IMI and HDR alignment.
    levels = ((1920, 1080, 1, 0, 0, 0, (4, 6), (5, 7)), (3840, 2160, 2, 2, 1, 1, (8, 9), (3, 4)),
              (2592, 1944, 3, 0, 2, 2, (1, 2), (3, 2)), (1280, 720, 4, 2, 3, 3, (0, 0), (0, 0)),
              (640, 480, 0, 1, 0, 1, (7, 7), (7, 7)), (8000, 9000, 1, 2, 1, 3, (2, 3), (4, 5)),
              (333, 111, 2, 0, 1, 0, (9, 9), (1, 1)), (4096, 2304, 3, 2, 0, 2, (5, 4), (3, 2)))
    for level, values in enumerate(levels):
        cfg = dnr_config(*values)
        run('DrvIsp_DNREngineInit', drv, level & 1, cfg)
        run('DrvIsp_3DNR_CalRefBufSize', cfg)
        run('DrvIsp_3DNR_CalHistBufSize', cfg)
        run('DrvIsp_DNREngineEnable', drv, 0, level & 1)
        run('DrvIsp_DNREngineSoftwareResetFor1stFrame', drv, 0, level & 1)
    run('DrvIsp_3DNR_CalRefBufSize', 0)
    run('DrvIsp_3DNR_CalHistBufSize', 0)
    run('DrvIsp_DNREngineDeInit', drv, 0)
    run('DrvIsp_DNREngineParallelMode', drv, 1)
    run('DrvIsp_DNREngineClockEnable', drv, 0, 1)
    run('DrvIsp_DNRMIUSel', drv, 0, 2, 0)
    run('DrvIsp_DNRMIUSel', drv, 0, 7, 0)
    run('DrvIsp_3DNR_PV_Enable', drv)
    run('DrvIsp_IsHwPost3DNR')
    for reg in range(0x1b, 0x2b):
        w.riu_wr16(0x131e, reg, 0x1234 + reg * 0x111)
    run('DrvIsp_HDRReadDynamicAlign', drv, 0, bytes(32))
    w.riu_wr16(0x1321, 0x7e, 0xbeef)
    w.riu_wr16(0x1321, 0x7f, 0x1357)
    estimate = w.ko.alloc(bytes(range(256)) * 3)
    run('DrvIsp_DNRReadIQNoiseEst', drv, 0, bytes(0x200), estimate)
    w.riu_wr16(0x1328, 0x1f, 0xc0)
    run('ISP_GetDbg3DNRRingIndex', hal)
    for on, addr in ((1, 0x80000), (1, 0x200000), (0, 0x1000)):
        run('DrvIsp_IMI_Enable', drv, on, addr)
    run('DrvIsp_IMI_ReservedSize')
    run('DrvIsp_IMI_GetWidthLimit')

    # Rotation, motion and NE.
    for code in range(9):
        run('DrvIsp_RotEngineIsEnable', code)
        for depth, ring in ((0, 0), (1, 1), (2, 1)):
            run('DrvIsp_ROTEngineInit', drv, rotation_config(code, 1920 + code, 1080, depth, ring))
        run('DrvIsp_ROTEngineDeInit', drv)
        for four in (0, 1):
            run('DrvIsp_MotionEngineInit', drv, motion_config(1, code, four))
        run('DrvIsp_NE_EngineInit', drv, rotation_config(code, 64, 64, 0, 0), motion_config(1, code, 0))
        run('DrvIsp_NE_EngineInit', drv, rotation_config(code, 64, 64, 0, 0), motion_config(0, code, 0))
    run('DrvIsp_MotionEngineDeInit', drv)
    run('DrvIsp_NE_EngineDeInit', drv)
    for size in ((1920, 1080), (3840, 2160), (17, 9)):
        run('DrvIsp_MotionCalBufSize', *size)
    for fn in ('DrvIsp_MotionRdmaGetMiuReqNum', 'DrvIsp_NE_IsSupported', 'DrvIsp_NE_CalBufSize',
               'DrvIsp_ROT_GetMiuReqNum'):
        run(fn)
    run('ISP_NE_SetStatsBuf', hal, 0x1234570)
    for reset in (1, 0):
        run('ISP_RotationSWReset', hal, reset)
    w.riu_wr16(0x1310, 0x1f, 0xe123)
    run('ISP_ROTGetOutputLineCnt', hal)
    run('DrvIsp_GetDbgRotBaseAddr', drv)
    run('DrvIsp_ROTSetFramePeriod', drv, 33333, 1920, 1080)
    run('DrvIsp_ROTSetFramePeriod', drv, 33333, 0, 0)
    interval = w.ko.syms['gtIspFrameIntervalInfo']
    for sensor, isp in ((33333000, 33000000), (33333000, 20000000), (500, 33000000), (90000000, 1000)):
        w.ko.write(interval + 0x100, words(sensor))
        w.ko.write(interval + 0xd0, words(isp))
        run('DrvIsp_IrqRotProcFramePeriod', drv)

    # WDR helpers.
    run('DrvIsp_WDRSetWdrMloadBuffer', drv, 0x8abcdef0)
    run('DrvIsp_WDRSetWdrGlobalSize', drv, 1920, 1080, 0)
    run('DrvIsp_WDRSetWdrLocalSize', drv)
    run('DrvIsp_WDRSetWdrLocalSizeEX', drv, 1920, 1080, 16, 9)
    run('DrvIsp_WDRReadDefogStatic', drv, 0)
    run('DrvIsp_WDRReadDefogStatic', drv, bytes(64))
    for on in (1, 0, 7):
        run('DrvIsp_WDRMultipleFrameEnable', drv, on)
    run('DrvIsp_ReadWDRTbl', drv, 0, 13, 0)

    # External WDMA: the writer of mode 7 in every format, the borrowed WDMA 7 in the others.
    # Modes 9 and 10 are left out: stock programs them from uninitialised stack.
    for fmt in range(8):
        for crop, flag in (((0, 0, 0, 0), 0), ((32, 16, 1280, 720), 1), ((0, 0, 640, 0), 0)):
            cfg = ext_config(7, 1920, 1080, 1, fmt, fmt & 1, crop, flag, 1)
            run('DrvIsp_ExtWdmaActConfig', drv, *cfg)
    run('DrvIsp_ExtWdmaActConfig', drv, *ext_config(7, 1920, 1080, 0, 1, 1, (0, 0, 0, 0), 1, 0))
    for mode in (0, 2, 3, 4, 5, 6, 8, 11):
        run('DrvIsp_ExtWdmaActConfig', drv, *ext_config(mode, 1280, 720, 1, 2, 0, (0, 0, 0, 0), 0, mode & 1))
    w.riu_wr16(0x130c, 0x44, 0)
    run('DrvIsp_IsExtWdmaActEnable', drv)
    w.riu_wr16(0x130c, 0x44, 77)
    run('DrvIsp_IsExtWdmaActEnable', drv)
    run('HalIsp_ExtWdmaGetLineCnt', hal)
    for mode, direct in ((7, 0), (7, 1), (3, 0), (3, 1)):
        run('DrvIsp_ExtWdmaActDisable', drv, mode, direct)
        w.riu_wr16(0x130c, 0x44, 0)
        run('DrvIsp_IsExtWdmaActEnable', drv)
    for fn in ('DrvIsp_IsExtWdma420', 'DrvIsp_IsExtWdma2', 'ISP_IsExtWdam420'):
        run(fn)
    return cases


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--vendor', type=Path, default=VENDOR)
    parser.add_argument('--ours', type=Path, default=OURS, help='our full mhal.ko')
    args = parser.parse_args()
    iq = IQ_FILE.read_bytes()
    stock = register_suite(IspWorld(args.vendor, iq))
    cases = register_suite(IspWorld(args.ours, iq))
    for expected, actual in zip(stock, cases, strict=True):
        check(actual, expected, expected[0])
    print(f'{args.ours}: {len(cases)} DMA part checks passed', flush=True)


if __name__ == '__main__':
    main()
