#!/usr/bin/env python3
"""Compare ISP API routing, IQ/CALI handlers and CUS3A adaptors on ARM32.

Usage: mhal_isp_api_compare.py [--ours KO] [--vendor KO]
"""

import argparse
import hashlib
from pathlib import Path
import random
import struct

from unicorn import UC_HOOK_CODE
from unicorn.arm_const import UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R0, UC_ARM_REG_R1

from isp_world import (OURS, VENDOR, IQ_METHOD_SLOTS, skip_flags, channel_at, channel_size, check, ctx_at, ctx_read, ctx_size,
                       ctx_write, cus3a_bypass, mid_at, own_names)
from koload import ARGS
from mhal_emu import MhalEmu

AE_SIZE = 0x6000
AWB_SIZE = 0x2000

# Standard payload IQ handlers: (id, suffix, size, ctx_offset, dirty_slot)
IQ_PAYLOAD_CASES = (
    (0x1005, 'Contrast', 76, 0x3a62c, 13),
    (0x1006, 'Brightness', 76, 0x3a594, 11),
    (0x1007, 'Lightness', 76, 0x3a5e0, 12),
    (0x1008, 'GammaLUT', 26120, 0x3a678, 14),
    (0x1009, 'YUVGammaLUT', 17416, 0x40c80, 23),
    (0x100a, 'Saturation', 416, 0x3879c, 3),
    (0x100b, 'Defog', 28, 0x499ac, 17),
    (0x100c, 'RGBmatrix', 488, 0x385b4, 2),
    (0x100d, 'FalseColor', 144, 0x38a5c, 6),
    (0x100e, 'NR3D', 2116, 0x37d48, 10),
    (0x100f, 'NRDeSpike', 588, 0x36ef4, 8),
    (0x1010, 'NRLuma', 588, 0x37140, 16),
    (0x1011, 'NRChroma', 280, 0x499c8, 33),
    (0x1012, 'Sharpness', 4904, 0x38c48, 9),
    (0x1013, 'CrossTalk', 348, 0x38aec, 7),
    (0x1014, 'OBC', 144, 0x3893c, 4),
    (0x1015, 'OBC_P1', 144, 0x389cc, 5),
    (0x1016, 'WDR', 1640, 0x46f5c, 21),
    (0x1017, 'DynamicDP', 756, 0x45490, 19),
    (0x1018, 'HSV', 4940, 0x45c10, 20),
    (0x1019, 'RGBIR', 756, 0x49504, 22),
    (0x101b, 'PFC', 400, 0x497fc, 28),
    (0x101c, 'DEMOSAIC', 416, 0x36d54, 30),
    (0x101d, 'COLORTRANS', 28, 0x49fa0, 25),
    (0x101e, 'HDR', 960, 0x49fbc, 26),
    (0x101f, 'Effect', 12, 0x4c7a0, 27),
    (0x1021, 'LSC', 592, 0x4a398, 35),
    (0x1027, 'R2Y', 24, 0x49f88, 34),
    (0x1028, 'ALSC', 8336, 0x4a67c, 37),
    (0x1029, 'LSC_CTRL', 148, 0x4a5e8, 36),
    (0x102a, 'ALSC_CTRL', 148, 0x4c70c, 38),
    (0x102b, 'DynamicDP_CLUSTER', 1164, 0x45784, 39),
    (0x102d, 'NRLuma_Adv', 2492, 0x3738c, 44),
    (0x102e, 'NRChroma_Adv', 776, 0x49ae0, 29),
    (0x102f, 'PFC_EX', 32, 0x4998c, 40),
    (0x1030, 'HDR_EX', 28, 0x4a37c, 41),
    (0x1031, 'SHP_EX', 1572, 0x39f70, 42),
    (0x1032, 'NR_3D_EX', 36, 0x3858c, 43),
    (0x1033, 'DUMMY', 26192, 0x4c7b8, 45),
    (0x1034, 'DUMMY_EX', 1548, 0x52e08, 46),
    (0x1035, 'WDRCurveFull', 3900, 0x475c8, 47),
    (0x1036, 'AdaptiveGamma', 1028, 0x45088, 14),
    (0x1037, 'NRChroma_Pre', 416, 0x49de8, 49),
    (0x1038, 'TEMP', 264, 0x53414, 50),
    (0x103c, 'ALSC_ADJ', 152, 0x53520, 52),
)

AE_SET_IDS = (
    (0x1403, 8, 'DrvAlgo_IF_AE_SetEVComp'),
    (0x1404, 4, 'DrvAlgo_IF_AE_SetExpMode'),
    (0x1405, 16, 'DrvAlgo_IF_AE_SetManualExpo'),
    (0x1406, 4, 'DrvAlgo_IF_AE_SetState'),
    (0x1407, 132, 'DrvAlgo_IF_AE_SetTarget'),
    (0x1408, 40, 'DrvAlgo_IF_AE_SetConverge'),
    (0x1409, 32, 'DrvAlgo_IF_AE_SetExposureLimit'),
    (0x140a, 260, 'DrvAlgo_IF_AE_SetPlainExpTbl'),
    (0x140b, 260, 'DrvAlgo_IF_AE_SetPlainShortExpTbl'),
    (0x140c, 4, 'DrvAlgo_IF_AE_SetWinWgtType'),
    (0x140d, 3076, 'DrvAlgo_IF_AE_SetWinWgt'),
    (0x140e, 4, 'DrvAlgo_IF_AE_SetFlicker'),
    (0x140f, 296, 'DrvAlgo_IF_AE_SetStrategy'),
    (0x1410, 8, 'DrvAlgo_IF_AE_SetRGBIRAE'),
    (0x1411, 132, 'DrvAlgo_IF_AE_SetAEHDR'),
    (0x1412, 16, 'DrvAlgo_IF_AE_SetManualExpoShort'),
    (0x1413, 16, 'DrvAlgo_IF_AE_SetFlickerEX'),
    (0x1415, 8, 'DrvAlgo_IF_AE_SetStabilizer'),
    (0x1416, 660, 'DrvAlgo_IF_AE_SetStrategyEX'),
    (0x1418, 12, 'DrvAlgo_IF_AE_SetDayNightDetection'),
)

AE_GET_IDS = (
    (0x1401, 520, 'DrvAlgo_IF_AE_GetHistWghtY'),
    (0x1402, 572, 'DrvAlgo_IF_AE_QueryExposureInfo'),
    (0x1403, 8, 'DrvAlgo_IF_AE_GetEVComp'),
    (0x1404, 4, 'DrvAlgo_IF_AE_GetExpMode'),
    (0x1405, 16, 'DrvAlgo_IF_AE_GetManualExpo'),
    (0x1406, 4, 'DrvAlgo_IF_AE_GetState'),
    (0x1407, 132, 'DrvAlgo_IF_AE_GetTarget'),
    (0x1408, 40, 'DrvAlgo_IF_AE_GetConverge'),
    (0x1409, 32, 'DrvAlgo_IF_AE_GetExposureLimit'),
    (0x140a, 260, 'DrvAlgo_IF_AE_GetPlainExpTbl'),
    (0x140b, 260, 'DrvAlgo_IF_AE_GetPlainShortExpTbl'),
    (0x140c, 4, 'DrvAlgo_IF_AE_GetWinWgtType'),
    (0x140d, 3076, 'DrvAlgo_IF_AE_GetWinWgt'),
    (0x140e, 4, 'DrvAlgo_IF_AE_GetFlicker'),
    (0x140f, 296, 'DrvAlgo_IF_AE_GetStrategy'),
    (0x1410, 8, 'DrvAlgo_IF_AE_GetRGBIRAE'),
    (0x1411, 132, 'DrvAlgo_IF_AE_GetAEHDR'),
    (0x1412, 16, 'DrvAlgo_IF_AE_GetManualExpoShort'),
    (0x1413, 16, 'DrvAlgo_IF_AE_GetFlickerEX'),
    (0x1414, 12, 'DrvAlgo_IF_AE_GetFlickerInfo'),
    (0x1415, 8, 'DrvAlgo_IF_AE_GetStabilizer'),
    (0x1416, 660, 'DrvAlgo_IF_AE_GetStrategyEX'),
    (0x1417, 14, 'DrvAlgo_IF_AE_GetStrategyEXInfo'),
    (0x1418, 12, 'DrvAlgo_IF_AE_GetDayNightDetection'),
)

AWB_SET_IDS = (
    (0x1802, 1464, 'DrvAlgo_IF_AWB_SetAttr'),
    (0x1803, 52, 'DrvAlgo_IF_AWB_SetAttrEx'),
    (0x1804, 44, 'DrvAlgo_IF_AWB_SetMultiLSAttr'),
    (0x1806, 4, 'DrvAlgo_IF_AWB_SetCTMwb'),
    (0x1807, 12, 'DrvAlgo_IF_AWB_SetDayNightDetection'),
    (0x1809, 12, 'DrvAlgo_IF_AWB_SetStabilizer'),
    (0x2c03, 84, 'DrvAlgo_IF_AWB_SetGoldenLightArea'),
)

AWB_GET_IDS = (
    (0x1801, 24, 'DrvAlgo_IF_AWB_QueryInfo'),
    (0x1802, 1464, 'DrvAlgo_IF_AWB_GetAttr'),
    (0x1803, 52, 'DrvAlgo_IF_AWB_GetAttrEx'),
    (0x1804, 44, 'DrvAlgo_IF_AWB_GetMultiLSAttr'),
    (0x1806, 4, 'DrvAlgo_IF_AWB_GetCTMwb'),
    (0x1807, 12, 'DrvAlgo_IF_AWB_GetDayNightDetection'),
    (0x1809, 12, 'DrvAlgo_IF_AWB_GetStabilizer'),
    (0x2c03, 84, 'DrvAlgo_IF_AWB_GetGoldenLightArea'),
    (0x2c04, 23044, 'DrvAlgo_IF_AWB_GetCTStats'),
    (0x2c05, 34560, 'DrvAlgo_IF_AWB_GetHWStats'),
    (0x2c06, 80, 'DrvAlgo_IF_AWB_GetCurLightArea'),
)

AF_IDS = (
    (0x1c01, 8, True, True),
    (0x1c02, 128, True, True),
    (0x1c03, 84, True, True),
    (0x1c04, 52, True, True),
    (0x1c05, 3, True, True),
    (0x1c06, 4, True, True),
    (0x1c07, 12, True, True),
    (0x1c08, 28, True, True),
    (0x1c09, 40, True, True),
    (0x1c29, 16, True, True),
    (0x1c2a, 8, True, True),
    (0x1c2b, 272, True, True),
    (0x1c2c, 8, True, True),
    (0x1c2d, 24, True, True),
    (0x1c2e, 8, True, True),
    (0x1c2f, 6, True, True),
    (0x1c30, 8, False, True),
)

CUS_SET_SIZES = (
    (0x2e06, 56), (0x2e08, 3), (0x2e0a, 24), (0x2e0b, 4), (0x2e0c, 12),
    (0x2e0e, 20), (0x2e0f, 140), (0x2e10, 52), (0x2e11, 8), (0x2e12, 10),
    (0x2e16, 24), (0x2e18, 24), (0x2e21, 12), (0x2e22, 8), (0x2e23, 8),
    (0x2e24, 3), (0x2e25, 4), (0x2e26, 12), (0x2e27, 28), (0x2e28, 40),
)

CUS_GET_SIZES = (
    (0x66, 64), (0x2e01, 46088), (0x2e02, 256), (0x2e03, 256), (0x2e04, 108),
    (0x2e05, 65), (0x2e07, 34568), (0x2e09, 41), (0x2e0b, 4), (0x2e0c, 12),
    (0x2e0d, 7168), (0x2e0e, 20), (0x2e0f, 140), (0x2e10, 52), (0x2e11, 8),
    (0x2e12, 10), (0x2e13, 16), (0x2e14, 20), (0x2e15, 4), (0x2e17, 24),
    (0x2e18, 24), (0x2e19, 34568), (0x2e1a, 8), (0x2e1e, 512), (0x2e20, 16),
    (0x2e22, 8), (0x2e23, 8), (0x2e24, 3), (0x2e25, 4), (0x2e26, 12),
    (0x2e27, 28), (0x2e28, 40),
)


def sha256_file(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


class ApiHarness:
    """Self-contained ARM32 harness for API unit and integration comparison."""

    def __init__(self, ko_path):
        self.world = MhalEmu(ko_path)
        self.ko = self.world.ko
        own_names(self.ko)
        self.mid = self.ko.syms['g_tIspMidHandler']
        self.skip_addr = skip_flags(self.ko)
        self.bypass_addr = cus3a_bypass(self.ko)
        self.ctx = self.ko.alloc(bytes(ctx_size(self.ko)))
        self.ctx1 = self.ko.alloc(bytes(ctx_size(self.ko)))
        self.ae = self.ko.alloc(bytes(AE_SIZE))
        self.awb = self.ko.alloc(bytes(AWB_SIZE))
        self.af = self.ko.alloc(bytes(0x100))
        self.ch = self.ko.alloc(bytes(channel_size(self.ko)))
        self.buf = self.ko.alloc(bytes(0x10000))
        self.af_area = self.ko.alloc(bytes(0x2000))
        self.inst = self.ko.alloc(bytes(0xa4))

        self.events = []
        self.state = {
            'vif': 2,
            'planes': 0,
            'fps': 30,
            'hdr_mode': 0,
            'hdr_pipe': 0,
            'sensor_bind': 1,
            'vcm_cur_rc': 0,
            'vcm_mm_rc': 0,
            'stats_bytes': 128,
            'af_roi_mode': 1,
            'af_roi_vblk': 8,
            'root_path': '/config/iqfile',
        }
        self._root_cstr = self.ko.alloc(b'/config/iqfile\x00')
        self._install_iq_methods(self.ctx)
        self._install_iq_methods(self.ctx1)
        self._install_af_methods()
        self._install_siblings()
        self.prints = 0
        self._hook('CamOsPrintf', 1, self._count_print)
        self._hook('printk', 1, self._count_print)         # ours prints through the kernel's own call
        self.reset_channel()

    def at(self, path):
        """The address of a field of the channel."""
        return self.ch + channel_at(self.ko, path)

    def _callback(self, name, handler):
        self.ko.h[name] = handler
        return self.ko.add_stub(name)

    def _hook(self, name, argc, fn):
        """Override a symbol in the loaded module (handles internal and external)."""
        self.ko.h[name] = fn
        addr = self.ko.syms.get(name, 0) & ~1
        if not addr:
            return

        def entry(u, _a, _sz, _):
            args = [u.reg_read(r) for r in ARGS]
            args = args[:argc] + [self.ko.stack_arg(i) for i in range(max(0, argc - len(args)))]
            res = fn(self.ko, args)
            if isinstance(res, tuple):
                u.reg_write(UC_ARM_REG_R0, res[0] & 0xffffffff)
                u.reg_write(UC_ARM_REG_R1, res[1] & 0xffffffff)
            elif res is not None:
                u.reg_write(UC_ARM_REG_R0, res & 0xffffffff)
            u.reg_write(UC_ARM_REG_PC, u.reg_read(UC_ARM_REG_LR))

        self.world.u.hook_add(UC_HOOK_CODE, entry, begin=addr, end=addr)

    def _install_iq_methods(self, target_ctx):
        for idx, mname in enumerate(IQ_METHOD_SLOTS):
            def mk(name, i):
                def handler(m, a):
                    if name == 'get_version':
                        m.write(a[1], struct.pack('<I', 0x1001))
                        m.write(a[2], struct.pack('<I', 1))
                        m.write(a[3], struct.pack('<I', 3))
                        self.events.append((name, a[0] == target_ctx))
                    elif name == 'set_version':
                        v = struct.unpack('<I', m.read(a[1], 4))[0]
                        self.events.append((name, a[0] == target_ctx, v))
                    elif name == 'get_init_status':
                        m.write(a[1], b'\x01')
                        self.events.append((name, a[0] == target_ctx))
                    elif name == 'get_iso_index':
                        m.write(a[1], struct.pack('<I', 9))
                        self.events.append((name, a[0] == target_ctx))
                    elif name == 'trigger':
                        self.events.append((name, a[0] == target_ctx, a[1], a[2]))
                    elif name == 'set_mode':
                        v = struct.unpack('<I', m.read(a[1], 4))[0]
                        self.events.append((name, a[0] == target_ctx, v))
                    elif name == 'get_mode':
                        m.write(a[1], struct.pack('<I', 1))
                        self.events.append((name, a[0] == target_ctx))
                    elif name == 'set_fast':
                        v = m.read(a[1], 1)[0]
                        self.events.append((name, a[0] == target_ctx, v))
                    elif name == 'get_fast':
                        m.write(a[1], b'\x01')
                        self.events.append((name, a[0] == target_ctx))
                    elif name == 'set_mirror_flip':
                        self.events.append((name, a[0] == target_ctx, a[1]))
                    else:
                        head = struct.unpack('<I', m.read(a[1], 4))[0]
                        self.events.append((name, a[0] == target_ctx, head))
                    return 0x20 + i
                return handler
            cb = self._callback(f'iq_{target_ctx:#x}_{mname}', mk(mname, idx))
            self.ko.write(target_ctx + ctx_at(self.ko, f'run.methods.{mname}'), struct.pack('<I', cb))

    def _install_af_methods(self):
        for i in range(0x24):
            off = i * 4
            def mk(offset):
                def handler(m, a):
                    self.events.append(('af_method', offset, a[0] == self.af, a[1] == self.buf))
                    return 0x300 + offset
                return handler
            cb = self._callback(f'af_{off:#x}', mk(off))
            self.ko.write(self.af + off, struct.pack('<I', cb))

    def _count_print(self, _m, _a):
        self.prints += 1
        return 0

    def _install_siblings(self):
        # 3A handlers: record name + valid handle + first word of payload
        for _, _, name in AE_SET_IDS + AE_GET_IDS:
            def mk_ae(nm):
                def h(m, a):
                    w0 = struct.unpack('<I', m.read(a[1], 4))[0]
                    self.events.append((nm, a[0] == self.ae, w0))
                    if 'Get' in nm or 'Query' in nm:
                        m.write(a[1], struct.pack('<I', 0xae000001))
                    return 0
                return h
            self._hook(name, 2, mk_ae(name))

        for _, _, name in AWB_SET_IDS + AWB_GET_IDS + ((0x240f, 0, 'DrvAlgo_IF_CALIv30_AWB_CaliApply'),):
            def mk_awb(nm):
                def h(m, a):
                    w0 = struct.unpack('<I', m.read(a[1], 4))[0]
                    self.events.append((nm, a[0] == self.awb, w0))
                    if 'Get' in nm or 'Query' in nm:
                        m.write(a[1], struct.pack('<I', 0xab000001))
                    return 0x0d if (nm.endswith('CaliApply') and w0 not in (3, 4)) else 0
                return h
            self._hook(name, 2, mk_awb(name))

        # Mid / frame / fmode / stats / dbg / sensor / VCM siblings
        self._hook('CameraOS_MutexLock', 0, lambda m, a: 0)
        self._hook('CameraOS_MutexUnlock', 0, lambda m, a: 0)
        self._hook('CameraIsp_EnableChannel3A', 2, lambda m, a: (
            self.events.append(('EnableChannel3A', a[0], a[1])),
            0,
        )[1])
        self._hook('CameraIsp_GetVifChBySensorId', 1, lambda m, a: self.state['vif'])
        self._hook('IspMid_IsFrameMode', 1, lambda m, a: 1 if a[0] in (2, 3, 5) else 0)
        self._hook('IspMid_IsEnableHdrPipe', 1, lambda m, a: self.state['hdr_pipe'])
        self._hook('IspMid_IsSensorBindExist', 1, lambda m, a: self.state['sensor_bind'])
        self._hook('_GetIspRootPath', 0, lambda m, a: self._root_cstr)

        self._hook('DrvSensorGetPlaneMode', 2, lambda m, a: (
            self.events.append(('PlaneMode', a[0])),
            m.write(a[1], struct.pack('<I', self.state['planes'])),
            0,
        )[2])
        self._hook('DrvSensorGetShutterInfo', 2, lambda m, a: (
            self.events.append(('ShutterInfo', a[0])),
            m.write(a[1], struct.pack('<4I', 0, 200000 + a[0] * 1000, 15000 + a[0] * 1000, 444 + a[0])),
            0,
        )[2])
        self._hook('DrvSensorGetAEMinMaxGain', 3, lambda m, a: (
            self.events.append(('MinMaxGain', a[0])),
            m.write(a[1], struct.pack('<I', 1024 + a[0] * 10)),
            m.write(a[2], struct.pack('<I', 65536 + a[0] * 10)),
            0,
        )[3])
        self._hook('DrvIsp_Vif_GetHdrChOffset', 0, lambda m, a: 4)
        self._hook('DrvSensorGetFPS', 2, lambda m, a: (
            self.events.append(('GetFPS', a[0])),
            m.write(a[1], struct.pack('<I', self.state['fps'])),
            0,
        )[2])
        self._hook('DrvSensorI2cRead', 2, lambda m, a: (
            self.events.append(('I2cRead', a[0], m.read(a[1], 24))),
            m.write(a[1] + 20, struct.pack('<I', 0x4321)),
            0,
        )[2])
        self._hook('DrvSensorI2cWrite', 2, lambda m, a: (
            self.events.append(('I2cWrite', a[0], m.read(a[1], 24))),
            0,
        )[1])
        self._hook('DrvVcmGetCurPos', 2, lambda m, a: (
            self.events.append(('VcmCur', a[0])),
            m.write(a[1], struct.pack('<I', 321)),
            self.state['vcm_cur_rc'],
        )[2])
        self._hook('DrvVcmGetMinMaxPos', 3, lambda m, a: (
            self.events.append(('VcmMinMax', a[0])),
            m.write(a[1], struct.pack('<I', 10)),
            m.write(a[2], struct.pack('<I', 1020)),
            self.state['vcm_mm_rc'],
        )[3])
        self._hook('DrvVcmSetPos', 2, lambda m, a: (
            self.events.append(('VcmSet', a[0], a[1])),
            0,
        )[1])

        self._hook('CameraIspAlgo_GetAeHdrModeBySensorGainShutter', 4, lambda m, a: (
            self.events.append(('AeHdrMode', a[0], a[1], a[2])),
            m.write(a[3], bytes([self.state['hdr_mode']])),
            0,
        )[2])
        self._hook('CameraIsp_SensorShutterGainCompensation', 2, lambda m, a: (
            self.events.append(('Comp', a[0], a[1] == self.ch)),
            0,
        )[1])
        self._hook('CameraIsp_AddSensorShutterGainWorkQueue', 6, lambda m, a: (
            self.events.append(('WqSG', a[0], a[1] == self.ch, a[2] | (a[3] << 32), a[4], a[5])),
            0,
        )[1])
        self._hook('CameraIspAlgo_RefreshIqGainData', 1, lambda m, a: (
            self.events.append(('RefreshIq', a[0] == self.ch)),
            0,
        )[1])
        self._hook('CameraIsp_AddDGainWorkQueue', 5, lambda m, a: (
            self.events.append(('WqDG', a[0], a[1] == self.ch, a[2] | (a[3] << 32), a[4])),
            0,
        )[1])
        self._hook('IspMidWorkExecute', 6, lambda m, a: (
            self.events.append(('WqExec', a[0] == self.at('work'), a[2] | (a[3] << 32), a[4], a[5])),
            0,
        )[1])
        self._hook('CameraIsp_SensorAeNotify', 3, lambda m, a: (
            self.events.append(('AeNotify', a[0], a[1] == self.ch, a[2])),
            0,
        )[1])
        self._hook('CameraIspAlgo_IQProcFrame', 4, lambda m, a: (
            self.events.append(('IqProcFrame', a[0], a[1] == self.ch, a[2], a[3])),
            0,
        )[1])

        # Stats & dbg helpers
        self._hook('CameraGetAeStats', 6, lambda m, a: (
            self.events.append(('GetAeStats', a[0], a[1], a[2])),
            m.write(a[4], struct.pack('<I', 32)),
            m.write(a[5], struct.pack('<I', 32)),
            self.state['stats_bytes'],
        )[3])
        self._hook('CameraGetAwbStats', 6, lambda m, a: (
            self.events.append(('GetAwbStats', a[0], a[1], a[2])),
            m.write(a[4], struct.pack('<I', 128)),
            m.write(a[5], struct.pack('<I', 90)),
            self.state['stats_bytes'],
        )[3])
        self._hook('CameraGetHistoStats', 4, lambda m, a: (
            self.events.append(('GetHistoStats', a[0], a[1], a[2])),
            self.state['stats_bytes'],
        )[1])
        self._hook('CameraGetRgbIrHistoStats', 3, lambda m, a: (
            self.events.append(('GetRgbIrStats', a[0], a[1])),
            self.state['stats_bytes'],
        )[1])
        # The AF records: stock reads them one by one, ours all at once through the stats part's reader.
        self._hook('CameraGetAfStats', 4, lambda m, a: (
            a[3] == 0 and a[1] == 448 and self.events.append(('GetAfStats', a[0])),
            self.state['stats_bytes'],
        )[1])
        self._hook('isp_stats_read_af', 2, lambda m, a: (self.events.append(('GetAfStats', a[0])), 0)[1])
        self._hook('CameraSetAeWinBlock', 3, lambda m, a: (
            self.events.append(('SetAeWinBlock', a[0], a[1], a[2])),
            0,
        )[1])
        self._hook('CameraSetAwbWinBlock', 4, lambda m, a: (
            self.events.append(('SetAwbWinBlock', a[0], a[1], a[2], a[3])),
            0,
        )[1])
        self._hook('CameraGetAwbWinBlock', 4, lambda m, a: (
            self.events.append(('GetAwbWinBlock', a[0])),
            m.write(a[1], struct.pack('<I', 64)),
            m.write(a[2], struct.pack('<I', 45)),
            m.write(a[3], b'\x02'),
            0,
        )[4])
        self._hook('CameraSetAeWinBlockRange', 2, lambda m, a: (
            self.events.append(('SetAeWinRange', a[0], struct.unpack('<4I', m.read(a[1], 16)))),
            0,
        )[1])
        self._hook('CameraSetAwbWinBlockRange', 2, lambda m, a: (
            self.events.append(('SetAwbWinRange', a[0], struct.unpack('<4I', m.read(a[1], 16)))),
            0,
        )[1])
        self._hook('CameraSetAFWindow', 3, lambda m, a: (
            self.events.append(('SetAFWin', a[0], struct.unpack('<4I', m.read(a[1], 16)), a[2])),
            0,
        )[1])
        self._hook('CameraGetAFWindow', 3, lambda m, a: (
            self.events.append(('GetAFWin', a[0], a[2])),
            m.write(a[1], struct.pack('<4I', 10 + a[2], 20 + a[2], 300 + a[2], 400 + a[2])),
            0,
        )[2])
        self._hook('CameraGetAF_ROI_Mode', 2, lambda m, a: (
            self.events.append(('GetAFRoi', a[0])),
            m.write(a[1], struct.pack('<2I', self.state['af_roi_mode'], self.state['af_roi_vblk'])),
            0,
        )[2])

        for nm in (
            'CameraSetAFFilterAttr', 'CameraGetAFFilterAttr',
            'CameraSetAFFilterSq', 'CameraGetAFFilterSq',
            'CameraSetAF_ROI_Mode', 'CameraSetHistoWins', 'CameraGetHistoWins',
            'CameraSetAF_YParam', 'CameraGetAF_YParam',
            'CameraSetAF_Source', 'CameraGetAF_Source',
            'CameraSetAFPreFilter', 'CameraGetAFPreFilter',
            'CameraSetAFYMap', 'CameraGetAFYMap',
            'CameraSetAFLdg', 'CameraGetAFLdg',
            'MS_CAM_GetImageResolution', 'MS_CAM_EnableISPOutImage',
            'CameraISP_ImageStoreGetCounter', 'MS_CAM_CaptureHdrRawImage',
            'MS_CAM_CaptureRawImage',
        ):
            def mk_simple(name):
                return lambda m, a: (self.events.append((name, a[0], a[1] == self.buf)), 0)[1]
            self._hook(nm, 2, mk_simple(nm))

    def reset_channel(self):
        self.ko.write(mid_at(self.ko, 'channel'), bytes(32 * 4))
        self.ko.write(mid_at(self.ko, 'cus3a'), bytes(32 * 4))
        self.ko.write(self.bypass_addr, struct.pack('<I', 0))
        self.ko.write(self.skip_addr, struct.pack('<I', 0))
        self.ko.write(mid_at(self.ko, 'channel'), struct.pack('<I', self.ch))
        self.ko.write(self.ch, bytes(channel_size(self.ko)))
        self.ko.write(self.at('ctrl'), struct.pack('<I', 0x7f))
        self.ko.write(self.at('frame'), struct.pack('<Q', 0x10000002a))
        self.ko.write(self.at('ae'), struct.pack('<I', self.ae))
        self.ko.write(self.at('awb'), struct.pack('<I', self.awb))
        self.ko.write(self.at('iq[0].ctx'), struct.pack('<I', self.ctx))
        self.ko.write(self.at('iq[1].ctx'), struct.pack('<I', self.ctx1))
        self.ko.write(self.at('cus3a'), struct.pack('<I', 0x1a))
        self.ko.write(self.at('dgain_offset'), struct.pack('<I', 2))
        self.ko.write(self.at('sensor'), struct.pack('<I', 1))
        self.ko.write(self.at('opened'), b'\x01')
        self.ko.write(self.at('inout.ae.blocks_x'), struct.pack('<HH', 32, 24))
        self.ko.write(self.at('inout.awb.blocks_x'), struct.pack('<HH', 128, 90))
        self.ko.write(self.at('stats.region[STAT_AF]'), struct.pack('<I', self.af_area))
        self.ko.write(self.af_area, bytes(((i * 11 + 5) & 0xff) for i in range(0x2000)))
        self.ko.write(self.inst, bytes(0xa4))
        self.ko.write(self.inst + 0x38, struct.pack('<I', 0))

    def pts_addrs(self):
        if 'isp_frame_pts' in self.ko.syms:
            return self.ko.syms['isp_frame_pts'], self.ko.syms['isp_frame_metadata']
        return self.mid + 0xe98, self.mid + 0xf98


# Functions of the part that only its routers call, reached the same way in both modules: through the lower
# API (an IQ id or a calibration) or the upper one (a user 3A id); the size is the id's.
LOWER_IDS = {
    'SetVersionInfo': ('DrvAlgo_IF_ApiSet', 0x1001, 12), 'GetVersionInfo': ('DrvAlgo_IF_ApiGet', 0x1001, 12),
    'GetParaInitStatus': ('DrvAlgo_IF_ApiGet', 0x1002, 4),
    'SetFastMdoe': ('DrvAlgo_IF_ApiSet', 0x1003, 4), 'GetFastMdoe': ('DrvAlgo_IF_ApiGet', 0x1003, 4),
    'SetMode': ('DrvAlgo_IF_ApiSet', 0x1022, 4), 'GetMode': ('DrvAlgo_IF_ApiGet', 0x1022, 4),
    'Getind': ('DrvAlgo_IF_ApiGet', 0x2802, 4),
    'SetAPIBypassMode': ('DrvAlgo_IF_ApiSet', 0x2803, 8), 'GetAPIBypassMode': ('DrvAlgo_IF_ApiGet', 0x2803, 8),
    'GetOBCCALIB': ('DrvAlgo_IF_ApiGet', 0x1024, 8), 'GetCCMInfo': ('DrvAlgo_IF_ApiGet', 0x102c, 26),
    'OB': ('DrvAlgo_IF_ApiSet', 0x2410, 0), 'SDC': ('DrvAlgo_IF_ApiSet', 0x2414, 0),
    'ALSC': ('DrvAlgo_IF_ApiSet', 0x2415, 0), 'LSC': ('DrvAlgo_IF_ApiSet', 0x2417, 0),
}
UPPER_IDS = {
    'EnableCus3A': ('MHalIspApiSet', 0x2e08, 3), 'AeInit': ('MHalIspApiGet', 0x2e04, 108),
    'AeState': ('MHalIspApiGet', 0x2e05, 65), 'AeApply': ('MHalIspApiSet', 0x2e06, 56),
    'AwbState': ('MHalIspApiGet', 0x2e09, 41), 'AwbApply': ('MHalIspApiSet', 0x2e0a, 24),
    'AfState': ('MHalIspApiGet', 0x2e20, 16), 'AfApply': ('MHalIspApiSet', 0x2e21, 12),
    'I2cRead': ('MHalIspApiGet', 0x2e18, 24), 'I2cWrite': ('MHalIspApiSet', 0x2e18, 24),
    'AeAverages': ('MHalIspApiGet', 0x2e01, 46088), 'AwbAverages': ('MHalIspApiGet', 0x2e07, 34568),
    'AwbAveragesShort': ('MHalIspApiGet', 0x2e19, 34568), 'Histo0': ('MHalIspApiGet', 0x2e02, 256),
    'Histo1': ('MHalIspApiGet', 0x2e03, 256), 'RgbIrHisto': ('MHalIspApiGet', 0x2e1e, 512),
    'AeGrid': ('MHalIspApiSet', 0x2e0b, 4), 'AfWindow': ('MHalIspApiSet', 0x2e0e, 20),
    'AeCrop': ('MHalIspApiSet', 0x2e22, 8), 'AwbCrop': ('MHalIspApiSet', 0x2e23, 8),
    'AwbSamplingSet': ('MHalIspApiSet', 0x2e0c, 12), 'AwbSamplingGet': ('MHalIspApiGet', 0x2e0c, 12),
}


def lower(h, name, ctx, data):
    fn, cid, size = LOWER_IDS[name]
    return h.world.call(fn, (cid, h.ae, h.awb, 0, ctx, size, data))


def upper(h, name, ch, data):
    fn, cid, size = UPPER_IDS[name]
    return h.world.call(fn, (0, ch, cid, size, data))


def run_suite(ko_path, seed=0x345):
    """Run all API cases on one module and return {label: result}."""
    h = ApiHarness(ko_path)
    rng = random.Random(seed)
    out = {}

    def record(label, value):
        assert label not in out, f'duplicate case {label}'
        out[label] = value

    # 1. Direct IQ payload Set/Get handlers + dirty flags + null handle
    for cid, suffix, size, off, slot in IQ_PAYLOAD_CASES:
        payload = rng.randbytes(size)
        ctx_write(h.ko, h.ctx, off, bytes(size))
        ctx_write(h.ko, h.ctx, 0x535b8 + slot * 4, struct.pack('<I', 0))
        h.ko.write(h.buf, payload)
        r_set = h.world.call('DrvAlgo_IF_ApiSet', (cid, h.ae, h.awb, 0, h.ctx, size, h.buf))
        stored = ctx_read(h.ko, h.ctx, off, size)
        dirty = struct.unpack('<I', ctx_read(h.ko, h.ctx, 0x535b8 + slot * 4, 4))[0]
        h.ko.write(h.buf, bytes(size))
        r_get = h.world.call('DrvAlgo_IF_ApiGet', (cid, h.ae, h.awb, 0, h.ctx, size, h.buf))
        loaded = h.ko.read(h.buf, size)
        r_ns = h.world.call('DrvAlgo_IF_ApiSet', (cid, h.ae, h.awb, 0, 0, size, h.buf))
        r_ng = h.world.call('DrvAlgo_IF_ApiGet', (cid, h.ae, h.awb, 0, 0, size, h.buf))
        record(f'iq_direct/{suffix}', (r_set, r_get, r_ns, r_ng, dirty, stored == payload, loaded == payload))

    # 2. Special IQ and CALI handlers
    h.events.clear()
    r1 = h.world.call('DrvAlgo_IF_IQ_ForceTrigIQ', (h.ctx, 4, 22))
    r2 = h.world.call('DrvAlgo_IF_IQ_ForceTrigIQ', (0, 4, 22))
    record('iq_special/ForceTrigIQ', (r1, r2, list(h.events)))

    h.events.clear()
    h.ko.write(h.buf, struct.pack('<I', 3))
    r1 = h.world.call('DrvAlgo_IF_IQ_SetMirrorFlip', (h.ctx, h.buf))
    r2 = h.world.call('DrvAlgo_IF_IQ_SetMirrorFlip', (0, h.buf))
    record('iq_special/SetMirrorFlip', (r1, r2, list(h.events)))

    h.events.clear()
    h.ko.write(h.buf, struct.pack('<3I', 0x55, 1, 2))
    rs = lower(h, 'SetVersionInfo', h.ctx, h.buf)
    h.ko.write(h.buf, bytes(12))
    rg = lower(h, 'GetVersionInfo', h.ctx, h.buf)
    record('iq_special/VersionInfo', (rs, rg, h.ko.read(h.buf, 12), list(h.events)))

    h.events.clear()
    h.ko.write(h.buf, b'\xaa' * 4)
    r_pi = lower(h, 'GetParaInitStatus', h.ctx, h.buf)
    pi_val = h.ko.read(h.buf, 4)
    h.ko.write(h.buf, struct.pack('<I', 0x105))
    r_sf = lower(h, 'SetFastMdoe', h.ctx, h.buf)
    h.ko.write(h.buf, b'\xaa' * 4)
    r_gf = lower(h, 'GetFastMdoe', h.ctx, h.buf)
    gf_val = h.ko.read(h.buf, 4)
    h.ko.write(h.buf, struct.pack('<I', 1))
    r_sm = lower(h, 'SetMode', h.ctx, h.buf)
    h.ko.write(h.buf, bytes(4))
    r_gm = lower(h, 'GetMode', h.ctx, h.buf)
    gm_val = h.ko.read(h.buf, 4)
    h.ko.write(h.buf, bytes(4))
    r_ind = lower(h, 'Getind', h.ctx, h.buf)
    ind_val = h.ko.read(h.buf, 4)
    record('iq_special/methods', (r_pi, pi_val, r_sf, r_gf, gf_val, r_sm, r_gm, gm_val, r_ind, ind_val, list(h.events)))

    # APIBypassMode valid & out of bounds
    byp_res = []
    for mode, slot in ((1, 5), (0, 5), (2, 52), (1, 53)):
        ctx_write(h.ko, h.ctx, 0x535b8, bytes(53 * 4))
        h.ko.write(h.buf, struct.pack('<2I', mode, slot))
        rs = lower(h, 'SetAPIBypassMode', h.ctx, h.buf)
        h.ko.write(h.buf, struct.pack('<2I', 0x99, slot))
        rg = lower(h, 'GetAPIBypassMode', h.ctx, h.buf)
        got = struct.unpack('<2I', h.ko.read(h.buf, 8))
        d = struct.unpack('<I', ctx_read(h.ko, h.ctx, 0x535b8 + min(slot, 52) * 4, 4))[0]
        byp_res.append((rs, rg, got, d))
    record('iq_special/APIBypassMode', tuple(byp_res))

    # OBCCALIB & CCMInfo (positive, 13-bit signed negative, boundary 4095/4096/8191)
    ctx_write(h.ko, h.ctx, 0x389c4, struct.pack('<4H', 100, 200, 300, 400))
    h.ko.write(h.buf, bytes(8))
    r_obc = lower(h, 'GetOBCCALIB', h.ctx, h.buf)
    record('iq_special/OBCCALIB', (r_obc, h.ko.read(h.buf, 8)))

    ccm_outs = []
    for vals, ct in (
        ((1024, 0, 0, 0, 1024, 0, 0, 0, 1024), 5000),
        ((1200, 0x1f9c, 0x1fb4, 0x1fce, 1100, 0x1fe6, 20, 0x1fb0, 1084), 6500),
        ((4095, 4096, 8191, 100, 200, 300, 0x3fff, 0x2000, 0x1000), 3200),
    ):
        ctx_write(h.ko, h.ctx, 0x1baaa, struct.pack('<9H', *vals))
        ctx_write(h.ko, h.ctx, 0x537a0, struct.pack('<I', ct))
        h.ko.write(h.buf, bytes(26))
        rc = lower(h, 'GetCCMInfo', h.ctx, h.buf)
        ccm_outs.append((rc, h.ko.read(h.buf, 26)))
    record('iq_special/CCMInfo', tuple(ccm_outs))

    # The errors stock prints at every level: an IQ bypass slot out of range, a calibration without IQ or data
    h.prints = 0
    h.ko.write(h.buf, struct.pack('<2I', 1, 60))
    log_res = (lower(h, 'SetAPIBypassMode', h.ctx, h.buf), lower(h, 'GetAPIBypassMode', h.ctx, h.buf),
               lower(h, 'OB', 0, h.buf), lower(h, 'LSC', h.ctx, 0))
    record('log/errors', (log_res, h.prints))

    # CALIv30 handlers (valid, null ctx, null data)
    for nm in ('OB', 'LSC', 'ALSC', 'SDC'):
        h.events.clear()
        h.ko.write(h.buf, struct.pack('<I', 3))
        r_ok = lower(h, nm, h.ctx, h.buf)
        r_nc = lower(h, nm, 0, h.buf)
        r_nd = lower(h, nm, h.ctx, 0)
        record(f'cali/{nm}', (r_ok, r_nc, r_nd, list(h.events)))

    # 3. DrvAlgo_IF_ApiSet / DrvAlgo_IF_ApiGet: every accepted ID (valid & bad size), inline, no-op, unknown
    for cid, suffix, size, off, slot in IQ_PAYLOAD_CASES:
        payload = rng.randbytes(size)
        h.ko.write(h.buf, payload)
        rs = h.world.call('DrvAlgo_IF_ApiSet', (cid, h.ae, h.awb, 0, h.ctx, size, h.buf))
        rs_bad = h.world.call('DrvAlgo_IF_ApiSet', (cid, h.ae, h.awb, 0, h.ctx, size - 1, h.buf))
        rs_null = h.world.call('DrvAlgo_IF_ApiSet', (cid, h.ae, h.awb, 0, 0, size, h.buf))
        h.ko.write(h.buf, bytes(size))
        rg = h.world.call('DrvAlgo_IF_ApiGet', (cid, h.ae, h.awb, 0, h.ctx, size, h.buf))
        rg_bad = h.world.call('DrvAlgo_IF_ApiGet', (cid, h.ae, h.awb, 0, h.ctx, size + 1, h.buf))
        rg_null = h.world.call('DrvAlgo_IF_ApiGet', (cid, h.ae, h.awb, 0, 0, size, h.buf))
        record(f'algo_iq/{cid:#x}', (rs, rs_bad, rs_null, rg, rg_bad, rg_null, h.ko.read(h.buf, size) == payload))

    # Special IQ IDs through DrvAlgo_IF_ApiSet/Get
    for cid in (0x101a, 0x1020, 0x1025, 0x1026):
        record(f'algo_noop/{cid:#x}', (
            h.world.call('DrvAlgo_IF_ApiSet', (cid, h.ae, h.awb, 0, h.ctx, 99, h.buf)),
            h.world.call('DrvAlgo_IF_ApiGet', (cid, h.ae, h.awb, 0, h.ctx, 99, h.buf)),
        ))

    # 0x1004, 0x1001, 0x1002, 0x1003, 0x1022, 0x1023, 0x1024, 0x102c, 0x1039, 0x2802, 0x2803
    h.ko.write(h.buf, struct.pack('<I', 1))
    r_s4 = h.world.call('DrvAlgo_IF_ApiSet', (0x1004, h.ae, h.awb, 0, h.ctx, 4, h.buf))
    h.ko.write(h.buf, bytes(4))
    r_g4 = h.world.call('DrvAlgo_IF_ApiGet', (0x1004, h.ae, h.awb, 0, h.ctx, 4, h.buf))
    record('algo_inline/0x1004', (
        r_s4, r_g4, h.ko.read(h.buf, 4),
        h.world.call('DrvAlgo_IF_ApiSet', (0x1004, h.ae, h.awb, 0, h.ctx, 8, h.buf)),
        h.world.call('DrvAlgo_IF_ApiSet', (0x1004, h.ae, h.awb, 0, 0, 4, h.buf)),
        h.world.call('DrvAlgo_IF_ApiGet', (0x1004, h.ae, h.awb, 0, 0, 4, h.buf)),
    ))
    record('algo_inline/0x1023', (
        h.world.call('DrvAlgo_IF_ApiGet', (0x1023, h.ae, h.awb, 0, h.ctx, 1536, h.buf)),
        h.world.call('DrvAlgo_IF_ApiGet', (0x1023, h.ae, h.awb, 0, h.ctx, 4, h.buf)),
        h.world.call('DrvAlgo_IF_ApiSet', (0x1023, h.ae, h.awb, 0, h.ctx, 1536, h.buf)),
    ))
    ctx_write(h.ko, h.ctx, 0x5351c, b'\x7b')
    h.ko.write(h.buf, b'\x00\xee')
    r_39 = h.world.call('DrvAlgo_IF_ApiGet', (0x1039, h.ae, h.awb, 0, h.ctx, 1, h.buf))
    record('algo_inline/0x1039', (
        r_39, h.ko.read(h.buf, 2),
        h.world.call('DrvAlgo_IF_ApiGet', (0x1039, h.ae, h.awb, 0, h.ctx, 4, h.buf)),
        h.world.call('DrvAlgo_IF_ApiGet', (0x1039, h.ae, h.awb, 0, 0, 1, h.buf)),
    ))
    for cid, sz, has_set, has_get in (
        (0x1001, 12, True, True), (0x1002, 4, False, True), (0x1003, 4, True, True),
        (0x1022, 4, True, True), (0x1024, 8, False, True), (0x102c, 26, False, True),
        (0x2802, 4, False, True), (0x2803, 8, True, True),
    ):
        h.ko.write(h.buf, struct.pack('<3I', 1, 5, 0))
        record(f'algo_iq_misc/{cid:#x}', (
            h.world.call('DrvAlgo_IF_ApiSet', (cid, h.ae, h.awb, 0, h.ctx, sz, h.buf)),
            h.world.call('DrvAlgo_IF_ApiSet', (cid, h.ae, h.awb, 0, h.ctx, sz + 1, h.buf)),
            h.world.call('DrvAlgo_IF_ApiGet', (cid, h.ae, h.awb, 0, h.ctx, sz, h.buf)),
            h.world.call('DrvAlgo_IF_ApiGet', (cid, h.ae, h.awb, 0, h.ctx, sz + 1, h.buf)),
        ))

    # AE / AWB IDs via DrvAlgo_IF_ApiSet/Get
    for cid, sz, _ in AE_SET_IDS:
        h.events.clear()
        h.ko.write(h.buf, struct.pack('<I', cid))
        r_ok = h.world.call('DrvAlgo_IF_ApiSet', (cid, h.ae, h.awb, 0, h.ctx, sz, h.buf))
        r_bad = h.world.call('DrvAlgo_IF_ApiSet', (cid, h.ae, h.awb, 0, h.ctx, sz - 1, h.buf))
        r_null = h.world.call('DrvAlgo_IF_ApiSet', (cid, 0, h.awb, 0, h.ctx, sz, h.buf))
        record(f'algo_ae_set/{cid:#x}', (r_ok, r_bad, r_null, list(h.events)))

    for cid, sz, _ in AE_GET_IDS:
        h.events.clear()
        h.ko.write(h.buf, struct.pack('<I', cid))
        r_ok = h.world.call('DrvAlgo_IF_ApiGet', (cid, h.ae, h.awb, 0, h.ctx, sz, h.buf))
        r_bad = h.world.call('DrvAlgo_IF_ApiGet', (cid, h.ae, h.awb, 0, h.ctx, sz + 1, h.buf))
        r_null = h.world.call('DrvAlgo_IF_ApiGet', (cid, 0, h.awb, 0, h.ctx, sz, h.buf))
        record(f'algo_ae_get/{cid:#x}', (r_ok, r_bad, r_null, list(h.events)))

    # 0x1419 and 0x1808: the day/night info, as the AE or AWB handler gives it from a patterned object
    for cid, obj, size, handler in ((0x1419, h.ae, AE_SIZE, 'DrvAlgo_IF_AE_GetDayNightInfo'),
                                    (0x1808, h.awb, AWB_SIZE, 'DrvAlgo_IF_AWB_GetDayNightInfo')):
        h.ko.write(obj, (bytes(range(1, 256)) * (size // 255 + 1))[:size])
        h.ko.write(h.buf, struct.pack('<3I', 0xaa, 0xbb, 0xcc))
        status = h.world.call('DrvAlgo_IF_ApiGet', (cid, h.ae, h.awb, 0, h.ctx, 12, h.buf))
        routed = h.ko.read(h.buf, 12)
        h.ko.write(h.buf, struct.pack('<3I', 0xaa, 0xbb, 0xcc))
        h.world.call(handler, (obj, h.buf))
        record(f'algo_inline/{cid:#x}', (
            status, routed == h.ko.read(h.buf, 12),
            h.world.call('DrvAlgo_IF_ApiGet', (cid, *((0, h.awb) if obj == h.ae else (h.ae, 0)), 0, h.ctx, 12, h.buf)),
            h.world.call('DrvAlgo_IF_ApiGet', (cid, h.ae, h.awb, 0, h.ctx, 4, h.buf)),
        ))
        h.ko.write(obj, bytes(size))

    for cid, sz, _ in AWB_SET_IDS:
        h.events.clear()
        h.ko.write(h.buf, struct.pack('<I', cid))
        r_ok = h.world.call('DrvAlgo_IF_ApiSet', (cid, h.ae, h.awb, 0, h.ctx, sz, h.buf))
        r_bad = h.world.call('DrvAlgo_IF_ApiSet', (cid, h.ae, h.awb, 0, h.ctx, sz - 1, h.buf))
        r_null = h.world.call('DrvAlgo_IF_ApiSet', (cid, h.ae, 0, 0, h.ctx, sz, h.buf))
        record(f'algo_awb_set/{cid:#x}', (r_ok, r_bad, r_null, list(h.events)))

    for cid, sz, _ in AWB_GET_IDS:
        h.events.clear()
        h.ko.write(h.buf, struct.pack('<I', cid))
        r_ok = h.world.call('DrvAlgo_IF_ApiGet', (cid, h.ae, h.awb, 0, h.ctx, sz, h.buf))
        r_bad = h.world.call('DrvAlgo_IF_ApiGet', (cid, h.ae, h.awb, 0, h.ctx, sz + 1, h.buf))
        r_null = h.world.call('DrvAlgo_IF_ApiGet', (cid, h.ae, 0, 0, h.ctx, sz, h.buf))
        record(f'algo_awb_get/{cid:#x}', (r_ok, r_bad, r_null, list(h.events)))

    # AF IDs: null zeroing + non-null vtable recording + bad size
    for cid, sz, has_set, has_get in AF_IDS:
        for fn, valid in (('DrvAlgo_IF_ApiSet', has_set), ('DrvAlgo_IF_ApiGet', has_get)):
            h.events.clear()
            h.ko.write(h.buf, b'\x5a' * (sz + 4))
            r0 = h.world.call(fn, (cid, h.ae, h.awb, 0, h.ctx, sz, h.buf))
            after0 = h.ko.read(h.buf, sz + 4)
            r1 = h.world.call(fn, (cid, h.ae, h.awb, h.af, h.ctx, sz, h.buf))
            rb = h.world.call(fn, (cid, h.ae, h.awb, h.af, h.ctx, sz + 1, h.buf))
            record(f'algo_af/{fn}/{cid:#x}', (r0, after0, r1, rb, list(h.events)))

    # Calibration IDs 0x240f..0x2417
    for cid in (0x240f, 0x2410, 0x2414, 0x2415, 0x2416, 0x2417):
        h.events.clear()
        h.ko.write(h.buf, struct.pack('<I', 3))
        r_ok = h.world.call('DrvAlgo_IF_ApiSet', (cid, h.ae, h.awb, 0, h.ctx, 8, h.buf))
        r_null = h.world.call('DrvAlgo_IF_ApiSet', (cid, 0, 0, 0, 0, 8, h.buf))
        r_get = h.world.call('DrvAlgo_IF_ApiGet', (cid, h.ae, h.awb, 0, h.ctx, 8, h.buf))
        record(f'algo_cali/{cid:#x}', (r_ok, r_null, r_get, list(h.events)))

    # Unknown IDs in DrvAlgo_IF_ApiSet/Get
    for cid in (0x103a, 0x1805, 0x1c10, 0x2411, 0x2c00, 0x2e01):
        record(f'algo_unknown/{cid:#x}', (
            h.world.call('DrvAlgo_IF_ApiSet', (cid, h.ae, h.awb, 0, h.ctx, 4, h.buf)),
            h.world.call('DrvAlgo_IF_ApiGet', (cid, h.ae, h.awb, 0, h.ctx, 4, h.buf)),
        ))

    # 4. CUS3A & Camera functions
    h.reset_channel()
    # Cus3A bypass + enable + status
    byp_trace = []
    for byp in (0, 1, 2, 4, 7):
        h.world.call('CameraIspSetCus3ABypass', (0x3f, 0))
        if byp:
            h.world.call('CameraIspSetCus3ABypass', (byp, 1))
        h.events.clear()
        h.ko.write(h.buf, bytes([1, 1, 1]))
        re = upper(h, 'EnableCus3A', 0, h.buf)
        mf = struct.unpack('<I', h.ko.read(mid_at(h.ko, 'cus3a'), 4))[0]
        h.ko.write(h.at('cus3a'), struct.pack('<I', mf))
        h.ko.write(h.buf, b'\xaa' * 4)
        rg = h.world.call('CameraIsp_GetStatusCus3A', (0, h.buf))
        byp_trace.append((re, mf, rg, h.ko.read(h.buf, 4), list(h.events)))
    h.world.call('CameraIspSetCus3ABypass', (0x3f, 0))
    record('cus3a/bypass_enable_status', tuple(byp_trace))
    record('cus3a/enable_oob', (
        upper(h, 'EnableCus3A', 32, h.buf),
        h.world.call('CameraIsp_GetStatusCus3A', (1, h.buf)),
        h.world.call('CameraIsp_GetStatusCus3A', (32, h.buf)),
    ))

    # AE Init Status (linear & HDR, AE off, null ch)
    for planes, ctrl in ((0, 0x7f), (2, 0x7f), (0, 0x6f)):
        h.state['planes'] = planes
        h.ko.write(h.at('ctrl'), struct.pack('<I', ctrl))
        h.ko.write(h.buf, b'\xaa' * 108)
        h.events.clear()
        r = upper(h, 'AeInit', 0, h.buf)
        record(f'cus3a/ae_init_p{planes}_c{ctrl:#x}', (r, h.ko.read(h.buf, 108), list(h.events)))
    h.ko.write(h.at('ctrl'), struct.pack('<I', 0x7f))
    h.state['planes'] = 0

    # AE Cur Status
    h.ko.write(h.at('ae_out.long_exp'), struct.pack('<6I', 8000, 2048, 1024, 500, 1500, 1100))
    h.ko.write(h.at('ae_out.current_y'), struct.pack('<2I', 130, 1250))
    h.ko.write(h.at('ae_out.aperture'), struct.pack('<H', 20))
    h.ko.write(h.at('plane.gain_ctrl_num'), struct.pack('<2I', 1, 2))
    h.state['fps'] = 45
    h.state['hdr_mode'] = 1
    h.ko.write(h.buf, b'\xaa' * 65)
    h.events.clear()
    r = upper(h, 'AeState', 0, h.buf)
    record('cus3a/ae_cur', (r, h.ko.read(h.buf, 65), list(h.events)))

    # AE Set Param (realtime chg=1, realtime chg=0, frame mode, ctrl off, cus3a off)
    for mode, ctrl, cus3a, chg in (
        (0, 0x7f, 0x1a, 1),
        (0, 0x7f, 0x1a, 0),
        (2, 0x7f, 0x1a, 1),
        (0, 0x6f, 0x1a, 1),
        (0, 0x7f, 0x0, 1),
    ):
        h.ko.write(h.at('mode'), struct.pack('<I', mode))
        h.ko.write(h.at('ctrl'), struct.pack('<I', ctrl))
        h.ko.write(h.at('cus3a'), struct.pack('<I', cus3a))
        h.ko.write(h.at('ae_out'), bytes(0x90))
        h.ko.write(h.buf, struct.pack('<2I6Ii5I', 56, chg, 9000, 3072, 1024, 400, 1400, 1024, 55, 115, 16, 18, 25, 122))
        h.events.clear()
        r = upper(h, 'AeApply', 0, h.buf)
        record(f'cus3a/ae_set_m{mode}_c{ctrl:#x}_u{cus3a:#x}_g{chg}',
               (r, h.ko.read(h.at('ae_out'), 0x90), list(h.events)))
    h.ko.write(h.at('mode'), struct.pack('<I', 0))
    h.ko.write(h.at('ctrl'), struct.pack('<I', 0x7f))
    h.ko.write(h.at('cus3a'), struct.pack('<I', 0x1a))

    # AWB Cur Status & Set Param
    h.ko.write(h.at('awb_out.gains'), struct.pack('<5H', 0x510, 0x400, 0x400, 0x620, 4900))
    h.ko.write(h.at('ae_out.bv'), struct.pack('<i', -300))
    h.ko.write(h.at('ae_out.current_y'), struct.pack('<I', 140))
    h.state['hdr_pipe'] = 1
    h.ko.write(h.buf, b'\xaa' * 41)
    r = upper(h, 'AwbState', 0, h.buf)
    record('cus3a/awb_cur', (r, h.ko.read(h.buf, 41)))

    for ctrl, cus3a, chg in ((0x7f, 0x1a, 1), (0x7f, 0x1a, 0), (0x5f, 0x1a, 1), (0x7f, 0x0, 1)):
        h.ko.write(h.at('ctrl'), struct.pack('<I', ctrl))
        h.ko.write(h.at('cus3a'), struct.pack('<I', cus3a))
        h.ko.write(h.at('awb_out.gains'), struct.pack('<5H', 1, 2, 3, 4, 5))
        h.ko.write(h.buf, struct.pack('<6I', 24, chg, 0x520, 0x410, 0x640, 5100))
        r = upper(h, 'AwbApply', 0, h.buf)
        record(f'cus3a/awb_set_c{ctrl:#x}_u{cus3a:#x}_g{chg}', (r, h.ko.read(h.at('awb_out.gains'), 10)))
    h.ko.write(h.at('ctrl'), struct.pack('<I', 0x7f))
    h.ko.write(h.at('cus3a'), struct.pack('<I', 0x1a))

    # The stock branches of a user AE or AWB result: the queue offsets, ctrl bit 0, the debug freeze, a channel
    # not open; the fields the result clears, the channel's mark of a taken result
    for label, ctrl, freeze, opened in (
        ('offsets', 0x7f, 0, 1), ('no_dgain', 0x7e, 0, 1), ('freeze', 0x7f, 0xdb, 1), ('closed', 0x7f, 0, 0),
    ):
        h.ko.write(h.at('ctrl'), struct.pack('<I', ctrl))
        h.ko.write(h.at('shutter_offset'), struct.pack('<3I', 3, 4, 2))
        h.ko.write(h.at('debug_freeze'), struct.pack('<h', freeze))
        h.ko.write(h.at('opened'), bytes([opened]))
        h.ko.write(h.at('ae_out'), b'\x5a' * 0x90)
        h.ko.write(h.at('cus3a_taken'), b'\0')
        h.ko.write(h.buf, struct.pack('<2I6Ii5I', 56, 1, 9000, 3072, 1024, 400, 1400, 1024, 55, 115, 16, 18, 25, 122))
        h.events.clear()
        r = upper(h, 'AeApply', 0, h.buf)
        record(f'cus3a/ae_set_rt_{label}', (r, h.ko.read(h.at('ae_out'), 0x90), h.ko.read(h.at('cus3a_taken'), 1),
                                            list(h.events)))
    h.ko.write(h.at('ctrl'), struct.pack('<I', 0x7f))
    h.ko.write(h.at('shutter_offset'), struct.pack('<3I', 0, 0, 2))
    h.ko.write(h.at('debug_freeze'), struct.pack('<h', 0))
    h.ko.write(h.at('opened'), b'\x01')
    h.ko.write(h.at('cus3a_taken'), b'\0')
    h.ko.write(h.buf, struct.pack('<6I', 24, 1, 0x520, 0x410, 0x640, 5100))
    record('cus3a/awb_set_taken', (upper(h, 'AwbApply', 0, h.buf), h.ko.read(h.at('cus3a_taken'), 1)))

    # Calls without data: the Cus3A enable with no request clears the user bits, the AWB grid read gives 0
    h.ko.write(mid_at(h.ko, 'cus3a'), struct.pack('<I', 0x5a))
    h.events.clear()
    r_en = h.world.call('MHalIspApiSet', (0, 0, 0x2e08, 3, 0))
    flags = h.ko.read(mid_at(h.ko, 'cus3a'), 4)
    r_smp = h.world.call('MHalIspApiGet', (0, 0, 0x2e0c, 12, 0))
    record('cus3a/no_data', (r_en, flags, r_smp, list(h.events)))
    h.ko.write(mid_at(h.ko, 'cus3a'), struct.pack('<I', 0))

    # AF Cur Status & Set Param
    for cur_rc, mm_rc in ((0, 0), (-1, 0), (0, -1)):
        h.state['vcm_cur_rc'] = cur_rc
        h.state['vcm_mm_rc'] = mm_rc
        h.ko.write(h.buf, b'\xaa' * 16)
        h.events.clear()
        r = upper(h, 'AfState', 0, h.buf)
        record(f'cus3a/af_cur_{cur_rc}_{mm_rc}', (r, h.ko.read(h.buf, 16)))
    h.state['vcm_cur_rc'] = 0
    h.state['vcm_mm_rc'] = 0

    for cus3a, chg in ((0x10, 1), (0x10, 0), (0x0, 1)):
        h.ko.write(h.at('cus3a'), struct.pack('<I', cus3a))
        h.ko.write(h.buf, struct.pack('<3I', 12, chg, 456))
        h.events.clear()
        r = upper(h, 'AfApply', 0, h.buf)
        record(f'cus3a/af_set_u{cus3a:#x}_g{chg}', (r, list(h.events)))
    h.ko.write(h.at('cus3a'), struct.pack('<I', 0x1a))

    # Sensor I2C Read/Write (bound & unbound)
    for bind in (1, 0):
        h.state['sensor_bind'] = bind
        h.events.clear()
        h.ko.write(h.buf, struct.pack('<6I', 0x6e, 2, 1, 200000, 0x300a, 0x12))
        r_rd = upper(h, 'I2cRead', 0, h.buf)
        out_rd = h.ko.read(h.buf, 24)
        h.ko.write(h.buf, struct.pack('<6I', 0x6e, 2, 1, 200000, 0x300a, 0x99))
        r_wr = upper(h, 'I2cWrite', 0, h.buf)
        record(f'cus3a/i2c_bind{bind}', (r_rd, out_rd, r_wr, list(h.events)))
    h.state['sensor_bind'] = 1

    # Metadata PTS lookup & AssignMetadataBuffer & MHalVpeIspAssignMetadataBuffer
    pts_addr, meta_addr = h.pts_addrs()
    h.ko.write(pts_addr, bytes(16 * 16))
    h.ko.write(meta_addr, bytes(16 * 12))
    h.ko.write(pts_addr + 3 * 16, struct.pack('<QI', 0x1122334455667788, 7))
    h.ko.write(meta_addr + 7 * 12, struct.pack('<3I', 12345, 2048, 5300))
    h.ko.write(h.buf, struct.pack('<Q4I', 0x1122334455667788, 0, 0, 0, 0xee))
    r_hit = h.world.call('CameraIsp_GetFrameMetaDataInfo', (0, h.buf))
    hit_bytes = h.ko.read(h.buf, 24)
    h.ko.write(h.buf, struct.pack('<Q4I', 0x99887766, 0xaa, 0xbb, 0xcc, 0xdd))
    r_miss = h.world.call('CameraIsp_GetFrameMetaDataInfo', (0, h.buf))
    miss_bytes = h.ko.read(h.buf, 24)
    record('cus3a/frame_meta', (r_hit, hit_bytes, r_miss, miss_bytes))

    h.ko.write(h.buf, b'\xee' * 0x2000)
    r_amb = h.world.call('CameraIspAssignMetadataBuffer', (0, h.buf))
    amb_bytes = h.ko.read(h.buf, 0x1d00)
    h.ko.write(h.buf, b'\xee' * 0x2000)
    r_vpe = h.world.call('MHalVpeIspAssignMetadataBuffer', (h.inst, h.buf))
    vpe_bytes = h.ko.read(h.buf, 0x1d00)
    record('cus3a/assign_meta', (
        r_amb, amb_bytes, r_vpe, vpe_bytes,
        h.world.call('CameraIspAssignMetadataBuffer', (1, h.buf)),
        h.world.call('CameraIspAssignMetadataBuffer', (0, 0)),
        h.world.call('MHalVpeIspAssignMetadataBuffer', (0, h.buf)),
        h.world.call('MHalVpeIspAssignMetadataBuffer', (h.inst, 0)),
    ))

    # Stats & window wrappers
    for sb in (0, 128):
        h.state['stats_bytes'] = sb
        h.events.clear()
        res = (
            upper(h, 'AeAverages', 0, h.buf),
            upper(h, 'AwbAverages', 0, h.buf),
            upper(h, 'AwbAveragesShort', 0, h.buf),
            upper(h, 'Histo0', 0, h.buf),
            upper(h, 'Histo1', 0, h.buf),
            upper(h, 'RgbIrHisto', 0, h.buf),
            h.world.call('MS_CAM_ISP_GetAfHwStats', (0, h.buf)),
        )
        record(f'ms_cam/stats_{sb}', (res, list(h.events)))
    h.state['stats_bytes'] = 128

    ae_blk_res = []
    for mode in range(8):
        h.events.clear()
        h.ko.write(h.buf, struct.pack('<I', mode))
        ae_blk_res.append((upper(h, 'AeGrid', 0, h.buf), list(h.events)))
    record('ms_cam/ae_blocks', tuple(ae_blk_res))

    af_win_res = []
    for idx, x0, y0, x1, y1 in (
        (0, 10, 20, 500, 600),
        (2, 10, 20, 2000, 3000),
        (3, 500, 20, 500, 600),
        (4, 10, 600, 500, 500),
        (5, 2000, 2000, 3000, 3000),
    ):
        h.events.clear()
        h.ko.write(h.buf, struct.pack('<5I', idx, x0, y0, x1, y1))
        af_win_res.append((upper(h, 'AfWindow', 0, h.buf), list(h.events)))
    record('ms_cam/af_window', tuple(af_win_res))

    h.events.clear()
    h.ko.write(h.buf, struct.pack('<4H', 10, 20, 300, 400))
    r_aer = upper(h, 'AeCrop', 0, h.buf)
    r_awr = upper(h, 'AwbCrop', 0, h.buf)
    h.ko.write(h.buf, struct.pack('<3I', 128, 90, 2))
    r_aws = upper(h, 'AwbSamplingSet', 0, h.buf)
    h.ko.write(h.buf, bytes(12))
    r_awg = upper(h, 'AwbSamplingGet', 0, h.buf)
    awg_out = struct.unpack('<3I', h.ko.read(h.buf, 12))
    record('ms_cam/windows', (r_aer, r_awr, r_aws, r_awg, awg_out, list(h.events)))

    # 5. MHalIspApiSet / MHalIspApiGet (upper routing, 0x2e08 & 0x66 before channel check,
    #    lower status discard, skip bit 5, active IQ slot, 0x2Exx valid & wrong sizes, 0x3000..0x3003, unknown)
    h.reset_channel()
    # 0x2e08 and 0x66 on NULL channel 1
    h.events.clear()
    h.ko.write(h.buf, bytes([1, 1, 0]))
    r_2e08_ok = h.world.call('MHalIspApiSet', (0, 1, 0x2e08, 3, h.buf))
    r_2e08_bad = h.world.call('MHalIspApiSet', (0, 1, 0x2e08, 4, h.buf))
    h.ko.write(h.buf, bytes(64))
    r_66_ok = h.world.call('MHalIspApiGet', (0, 1, 0x66, 64, h.buf))
    root_str = h.ko.read(h.buf, 64).split(b'\x00', 1)[0]
    r_66_bad = h.world.call('MHalIspApiGet', (0, 1, 0x66, 32, h.buf))
    record('upper/pre_channel_checks', (r_2e08_ok, r_2e08_bad, r_66_ok, root_str, r_66_bad, list(h.events)))

    # Missing channel / missing IQ handle
    h.ko.write(h.at('iq[0].ctx'), struct.pack('<I', 0))
    r_noiq_s = h.world.call('MHalIspApiSet', (0, 0, 0x1005, 76, h.buf))
    r_noiq_g = h.world.call('MHalIspApiGet', (0, 0, 0x2e0b, 4, h.buf))
    h.ko.write(h.at('iq[0].ctx'), struct.pack('<I', h.ctx))
    record('upper/channel_guards', (
        h.world.call('MHalIspApiSet', (0, 1, 0x1005, 76, h.buf)),
        h.world.call('MHalIspApiGet', (0, 32, 0x1005, 76, h.buf)),
        r_noiq_s, r_noiq_g,
    ))

    # Lower status discarded on BOTH Set and Get + skip bit 5 + IQ slot 1 selection
    h.ko.write(h.at('iq_slot'), struct.pack('<I', 1))
    h.ko.write(h.buf, struct.pack('<I', 1))
    ctx_write(h.ko, h.ctx1, 0x4548c, struct.pack('<I', 0))
    r_slot1 = h.world.call('MHalIspApiSet', (0, 0, 0x1004, 4, h.buf))
    slot1_val = struct.unpack('<I', ctx_read(h.ko, h.ctx1, 0x4548c, 4))[0]
    h.ko.write(h.at('iq_slot'), struct.pack('<I', 0))

    h.ko.write(h.skip_addr, struct.pack('<I', 0x20))
    ctx_write(h.ko, h.ctx, 0x4548c, struct.pack('<I', 0))
    h.ko.write(h.buf, struct.pack('<I', 1))
    r_skip = h.world.call('MHalIspApiSet', (0, 0, 0x1004, 4, h.buf))
    skip_val = struct.unpack('<I', ctx_read(h.ko, h.ctx, 0x4548c, 4))[0]
    h.ko.write(h.skip_addr, struct.pack('<I', 0))

    record('upper/lower_routing', (
        h.world.call('MHalIspApiSet', (0, 0, 0x1001, 4, h.buf)),
        h.world.call('MHalIspApiGet', (0, 0, 0x1023, 1536, h.buf)),
        h.world.call('MHalIspApiSet', (0, 0, 0x1c01, 8, h.buf)),
        h.world.call('MHalIspApiGet', (0, 0, 0x1c01, 8, h.buf)),
        r_slot1, slot1_val, r_skip, skip_val,
    ))

    # Every CUS3A Set ID (valid & bad size)
    for cid, sz in CUS_SET_SIZES:
        h.events.clear()
        if cid == 0x2e0e:
            h.ko.write(h.buf, struct.pack('<5I', 1, 10, 20, 500, 600))
        elif cid == 0x2e0b:
            h.ko.write(h.buf, struct.pack('<I', 6))
        else:
            h.ko.write(h.buf, bytes(sz))
        r_ok = h.world.call('MHalIspApiSet', (0, 0, cid, sz, h.buf))
        r_bad = h.world.call('MHalIspApiSet', (0, 0, cid, sz + 1, h.buf))
        record(f'upper_set/{cid:#x}', (r_ok, r_bad, list(h.events)))

    # Every CUS3A Get ID (valid & bad size)
    for cid, sz in CUS_GET_SIZES:
        h.events.clear()
        if cid == 0x2e0e:
            h.ko.write(h.buf, struct.pack('<5I', 3, 0, 0, 0, 0))
        elif cid == 0x2e17:
            h.ko.write(h.buf, struct.pack('<Q4I', 0x1122334455667788, 0, 0, 0, 0))
        else:
            h.ko.write(h.buf, bytes(min(sz, 128)))
        r_ok = h.world.call('MHalIspApiGet', (0, 0, cid, sz, h.buf))
        ev = sorted(h.events) if cid == 0x2e20 else list(h.events)
        r_bad = h.world.call('MHalIspApiGet', (0, 0, cid, sz + 1, h.buf))
        record(f'upper_get/{cid:#x}', (r_ok, r_bad, ev))

    # 0x3000..0x3003 (Set & Get, clamp at 100, arbitrary size)
    for cid, val in ((0x3000, 123), (0x3001, 456), (0x3002, 250), (0x3002, 42), (0x3003, 789)):
        h.ko.write(h.buf, struct.pack('<I', val))
        rs = h.world.call('MHalIspApiSet', (0, 0, cid, 4, h.buf))
        h.ko.write(h.buf, bytes(4))
        rg = h.world.call('MHalIspApiGet', (0, 0, cid, 100, h.buf))
        got = struct.unpack('<I', h.ko.read(h.buf, 4))[0]
        record(f'upper_30xx/{cid:#x}_{val}', (rs, rg, got))

    # Unknown upper IDs
    for cid in (0x2e00, 0x2e06, 0x2e1b, 0x2e1f, 0x3004):
        record(f'upper_unknown_get/{cid:#x}', h.world.call('MHalIspApiGet', (0, 0, cid, 4, h.buf)))
    for cid in (0x66, 0x2e01, 0x2e07, 0x2e1b, 0x2e1f, 0x3004):
        record(f'upper_unknown_set/{cid:#x}', h.world.call('MHalIspApiSet', (0, 0, cid, 4, h.buf)))

    return out


def compare_target(label, ko_path, vendor_results):
    got = run_suite(ko_path)
    check(set(got.keys()), set(vendor_results.keys()), f'{label} keys')
    for k in sorted(vendor_results):
        check(got[k], vendor_results[k], f'{label} {k}')
    return len(got)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--ours', type=Path, default=OURS, help='our full mhal.ko')
    parser.add_argument('--vendor', type=Path, default=VENDOR)
    args = parser.parse_args()
    vendor_results = run_suite(args.vendor)
    print(f'  vendor sha256: {sha256_file(args.vendor)}')
    n_ours = compare_target('ours', args.ours, vendor_results)
    print(f'ours: {n_ours}/{len(vendor_results)} checks passed')

if __name__ == '__main__':
    main()
