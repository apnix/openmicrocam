#!/usr/bin/env python3
"""Run the ISP, ISPSCL and MLOAD reference scenarios under ARM32 emulation.

Usage: isp_world.py [--vendor KO] [--iq-file IQ] [--trace OUT.json]
"""

import argparse
import gzip
import json
import math
import os
import re
import struct
import subprocess
import tempfile
from collections import deque
from pathlib import Path

from elftools.elf.elffile import ELFFile
from unicorn import UC_HOOK_CODE, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE
from unicorn.arm_const import UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_SP

from koload import ARGS, RET, STACK, STACK_SZ, STUBS_SZ
from mhal_emu import MhalEmu, RIU_VA, elf_section_bounds, read_elf_params, riu_va, s32
from cmdq_engine import BANKS, IDLE, Engines, Executor, engine_of
import sys  # noqa: E402
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
import hostconf  # noqa: E402

DUMP = Path(hostconf.get('MICROCAM_SYSROOT')) / 'miservice'
VENDOR = DUMP / 'modules/4.9.227/mhal.ko'
OURS = Path(__file__).resolve().parents[3] / 'kmods/microcam-mhal/mhal.ko'   # our full module
IQ_FILE = DUMP / 'iqfile/imx307_iqfile.bin'
BOOT_IQ = DUMP.parent / 'customer/iq_file_gc8613.bin'
ISP = 0x1302
MLOAD = 0x130d
VSYNC = 0x1e
FENCE = (ISP << 8) | (0x72 << 1)
FRAME_US = 33333
VIF_COUNT = 0xabcd12345678
# A module that carries our SNR or VIF (their state's symbol) gets the world below the block: a sensor driver
# registered with SNR, VIF set up through its own calls, CMDQ given its pool, and the block's code answering the ISP.
OWN_BLOCK = {'SNR': 'snr_pad', 'VIF': 'vif', 'CMDQ': 'cq_hw_bank'}
VIF_CHANNEL_BANKS = range(0x1304, 0x1308)
CMDQ_POOL = 0x05000000, 0x40000    # the MIU address and size of the memory mi_sys gives CMDQ
VIF_GROUP = 1           # the sensor's pad 0 sits on group 1: VIF's device and channel 4, a nonzero channel
VIF_PIPE = 0            # the ISP pipe VIF routes that channel to
LINE_HIT = 2 << 3 * VIF_PIPE    # its WDMA line-hit in the ISP's interrupt group 5: the sensor's frame event
# The sensor handle's callbacks the world answers (snr.h, the stock ms_cus_sensor layout).
SENSOR_CALLS = {'ae_notify': 0x9c8, 'get_shutter': 0x9cc, 'set_shutter': 0x9d0, 'get_gain': 0x9d4,
                'set_gain': 0x9d8, 'get_gain_range': 0x9e0, 'get_fps': 0x9e4, 'set_fps': 0x9e8,
                'get_shutter_info': 0x9f4}
# The methods of a device file the tests call: their names in the module's kernel layout (mhal_emu's layout).
FOPS = {'read': 'FOPS_READ', 'write': 'FOPS_WRITE', 'poll': 'FOPS_POLL', 'ioctl': 'FOPS_IOCTL', 'open': 'FOPS_OPEN',
        'release': 'FOPS_RELEASE'}


# The channel (mid/channel.h): the fields the tests address, by their C path. STOCK_CHANNEL is stock's (offset, size)
# of each [R: the header's asserts against the stock module until the channel took its own layout]; ours come from the
# header, built with the kernel tree's compiler.
CHANNEL_H = Path(__file__).resolve().parents[3] / 'kmods/microcam-mhal/blocks/isp/mid/channel.h'
STOCK_CHANNEL = {
    'size': (0x0, 0x1c320), 'owner': (0x0, 0x4), 'ctrl': (0x4, 0x4), 'frame': (0x8, 0x8), 'mode': (0x10, 0x4),
    'vif_frame': (0x18, 0x8), 'vif_frame_done': (0x20, 0x8), 'ae': (0x28, 0x4), 'ae_init': (0x2c, 0x5c),
    'ae_out': (0x88, 0x90), 'ae_out.long_exp': (0x90, 0xc), 'ae_out.bv': (0xa8, 0x4),
    'ae_out.current_y': (0xac, 0x4), 'ae_out.aperture': (0x110, 0x2), 'awb': (0x120, 0x4),
    'awb_out.gains': (0x146, 0x8), 'iq[0].ctx': (0x190, 0x4), 'iq[1].ctx': (0x88a0, 0x4), 'cus3a': (0x196c4, 0x4),
    'cus3a_taken': (0x196c8, 0x1), 'algo_period': (0x196cc, 0x4), 'ae_phases': (0x196d0, 0x4),
    'awb_phases': (0x196d4, 0x4), 'awb_settled': (0x196d8, 0x4), 'iq_phases': (0x196dc, 0x4),
    'shutter_offset': (0x196f0, 0x4), 'gain_offset': (0x196f4, 0x4), 'dgain_offset': (0x196f8, 0x4),
    'shadow_offset': (0x196fc, 0x4), 'plane': (0x19700, 0x70), 'plane.crop_w': (0x19704, 0x4),
    'plane.gain_delay': (0x1972c, 0x4), 'plane.shutter_delay': (0x19730, 0x4), 'plane.gain_ctrl_num': (0x19734, 0x4),
    'sensor': (0x19770, 0x4), 'vif': (0x19774, 0x4), 'opened': (0x19778, 0x1), 'inout': (0x1977c, 0x288),
    'stats.region': (0x19a28, 0x28),
    'stats.region[STAT_AF]': (0x19a3c, 0x4), 'dnr_cfg': (0x19a50, 0x48), 'dnr_rot': (0x19a98, 0x2c),
    'dnr_motion': (0x19ac4, 0x34), 'dnr_level': (0x19b68, 0x4), 'work': (0x19b74, 0x34), 'done': (0x19bb8, 0x4),
    'ctx_count': (0x19bbc, 0x4), 'history_slot': (0x19bdc, 0x4), 'shutter_history[3]': (0x19bec, 0x4),
    'gain_history[3]': (0x19c04, 0x4), 'ct_history': (0x19c10, 0x18), 'stats_get': (0x19c28, 0x4),
    'stats_put': (0x19c2c, 0x4), 'hdr_awb': (0x19c30, 0x4), 'hdr_stats_frame': (0x19c34, 0x4),
    'hdr_histogram': (0x19c38, 0x4), 'vif_snap': (0x19c40, 0x8), 'debug_freeze': (0x19e7c, 0x2),
    'iq_slot': (0x19eb0, 0x4), 'iq_history': (0x19eb4, 0x4), 'tool_ext_req': (0x1c2c0, 0x1),
    'tool_ext_addr': (0x1c2c4, 0x4), 'imi': (0x1c2f0, 0x4), 'index.count': (0x1c2fc, 0x4),
    'index.commands': (0x1c304, 0x4),
}
# The channel's in/out mode record (struct isp_attr, isp.h), each field (offset, size) in stock's record; the tests
# build it, read it and compare it field by field. Subfields the tests address alone follow ATTR_FIELDS.
STOCK_ATTR = {
    'mode': (0x0, 4), 'hdr': (0x4, 4), 'plane_w': (0x8, 2), 'plane_h': (0xa, 2), 'crop_w': (0xc, 2),
    'crop_h': (0xe, 2), 'in': (0x10, 16), 'ae_window': (0x20, 16), 'awb_window': (0x30, 16),
    'ae_bounds': (0x40, 16), 'awb_bounds': (0x50, 16), 'bayer_phase': (0x60, 4), 'bayer_order': (0x64, 4),
    'yuv_order': (0x68, 4), 'depth': (0x6c, 4), 'ae': (0x70, 8), 'awb.blocks_x': (0x7c, 2),
    'awb.blocks_y': (0x7e, 2), 'awb.sample': (0x80, 4), 'awb.sample_low': (0x84, 4), 'awb.ratio': (0x88, 1),
    'af': (0x8c, 0x10c), 'af_filter': (0x198, 84), 'af_filter_sq': (0x1ec, 52), 'af_y': (0x220, 3),
    'af_source': (0x223, 1), 'af_prefilter': (0x224, 12), 'af_y_map': (0x230, 28), 'af_ldg': (0x24c, 40),
    'rotation': (0x274, 4), 'frame_mode': (0x278, 1), 'hdr_pipe': (0x279, 1), 'post_3dnr': (0x27a, 1),
    'yuv': (0x27b, 1), 'ack_tie': (0x27c, 1), 'gamma_16to12': (0x27d, 1), 'ae_on': (0x27e, 1), 'awb_on': (0x27f, 1),
    'simple_bayer': (0x280, 4), 'af_dirty': (0x284, 1),
}
ATTR_FIELDS = tuple(STOCK_ATTR)
STOCK_ATTR.update({'ae.blocks_x': (0x74, 2), 'af.window': (0x98, 0x100)})
STOCK_CHANNEL.update({f'inout.{f}': (STOCK_CHANNEL['inout'][0] + at, size) for f, (at, size) in STOCK_ATTR.items()})


class AttrRecord(bytes):
    """An in/out mode record in one module's layout, as a call's buffer: read back field by field."""


def attr_record(ko, fields):
    """The module's in/out mode record holding fields {path: int or bytes}, zero elsewhere."""
    layout = channel_layout(ko)
    base, size = layout['inout']
    record = bytearray(size)
    for path, value in fields.items():
        at, width = layout[f'inout.{path}']
        data = value if isinstance(value, bytes) else (value & (1 << 8 * width) - 1).to_bytes(width, 'little')
        record[at - base:at - base + len(data)] = data
    return AttrRecord(record)


def attr_read(ko, address):
    """The in/out mode record at address, its fields one after the other."""
    layout = channel_layout(ko)
    base = layout['inout'][0]
    return b''.join(ko.read(address + layout[f'inout.{f}'][0] - base, layout[f'inout.{f}'][1]) for f in ATTR_FIELDS)


def buffer_read(ko, address, data):
    """What a call left in a buffer it got: an in/out mode record field by field, other bytes as they are."""
    return attr_read(ko, address) if isinstance(data, AttrRecord) else ko.read(address, len(data))


# The mid handler g_tIspMidHandler: the fields the tests address, as the channel's. STOCK_MID is stock's [R: the
# offsets the tests read in both modules while isp_abi.h kept stock's layout].
ISP_ABI_H = CHANNEL_H.parents[1] / 'isp_abi.h'
STOCK_MID = {
    'active_channel': (0x0, 0x4), 'target': (0x5c, 0x4), 'writer': (0x64, 0x14),
    'writer.write_multi': (0x6c, 0x4), 'channel': (0xf0, 0x80), 'cus3a': (0x170, 0x80),
    'ctrl_next': (0x1f0, 0x80), 'batches.slot': (0x294, 0x4), 'batches.items': (0x298, 0x8),
    'batches.count': (0x2a4, 0x8), 'simple_count': (0x2ac, 0x4),
}
_ours = {}


def channel_layout(ko):
    """{C path: (offset, size)} of the module's channel, 'size' the whole channel (0, sizeof); stock's for the vendor
    module, ours from the working copy's header, which must be the one the module was built from."""
    if 'isp_mid_chip' not in ko.syms:
        return STOCK_CHANNEL
    if 'channel' not in _ours:
        _ours['channel'] = probe_struct(CHANNEL_H, 'isp_channel', STOCK_CHANNEL)
    return _ours['channel']


# An IQ slot's shadow (iq.h struct iq_shadow), field by field. STOCK_SHADOW is stock's [R: iq.h while it kept stock's
# layout, isp-4-iq-engine.md §10.1]: the bank images by RIU bank code (1312 / 1313 the black level), the dirty bytes,
# their copies after the IQ run, the MLOAD staging. The rest of stock's 0x8700 bytes is no shadow field: the slot's
# white-balance record (+0x4600) and ISP gains (+0x4914), which ours keeps in the channel's slot, and gaps.
IQ_H = CHANNEL_H.parents[1] / 'iq.h'
IQ_BANK_CODES = (0x02, 0x11, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x20, 0x21, 0x22, 0x25, 0x26,
                 0x27, 0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x30, 0x31, 0x33, 0x34, 0x35, 0x38, 0x39, 0x3a, 0x3d, 0x3e)
_STOCK_BANK = {0x02: 0x0, 0x3d: 0x3400, 0x33: 0x3800, 0x34: 0x3a00, 0x35: 0x3c00, 0x38: 0x3e00, 0x39: 0x4000,
               0x3a: 0x4200, 0x3e: 0x4400}
_STOCK_BANK.update({code: 0x400 + 0x200 * i for i, code in enumerate(IQ_BANK_CODES[1:25])})
# MLOAD's frame buffer and the IQ's image of it (isp_abi.h struct iq_mload_tables): each table's place in stock's
# [R isp-2-ispmid-mload-ispscl.md §12], in the order of the IQ's table ids.
STOCK_MLOAD_TABLES = {
    'fpn': (0x0, 0x204), 'fpn_p1': (0x210, 0x204), 'alsc': (0x420, 0xe58), 'gamma_yuv': (0x1280, 0x800),
    'gamma_16_to_16': (0x1a90, 0x800), 'sdc': (0x22a0, 0x400), 'wdr_nonlinear': (0x26b0, 0x44),
    'wdr_linear': (0x2700, 0x44), 'wdr_hw': (0x2750, 0x800), 'wdr_curve': (0x2f60, 0x40),
    'wdr_curve_prev': (0x2fb0, 0x40), 'wdr_alpha': (0x3000, 0x44), 'wdr_sat': (0x3050, 0x44),
    'gamma_rgb': (0x30a0, 0x800),
}
STOCK_MLOAD_SIZE = 0x38b0
STOCK_SHADOW = {
    **{f'bank[IQ_BANK_{code:02x}]': (_STOCK_BANK[code], 0x200) for code in IQ_BANK_CODES},
    'black_level[0]': (0x4920, 0x200), 'black_level[1]': (0x4b20, 0x200), 'dirty': (0x4d20, 0x2e),
    'changed': (0x4d4e, 0x2e), 'flags': (0x4d7c, 4),
    **{f'mload.table.{name}': (0x4d80 + at, size) for name, (at, size) in STOCK_MLOAD_TABLES.items()},
    'mload.dirty': (0x8630, 0xe),
    'mload_changed': (0x863e, 0xe), 'wdr_enabled': (0x8650, 1), 'hdr_enabled': (0x8651, 1), 'hdr_ratio': (0x8652, 2),
    'debug': (0x8660, 0x98),
}
STOCK_SHADOW_SIZE = 0x8700
# Places the tests pass as addresses, not compared, found before the fields in them: the MLOAD image whole.
STOCK_SHADOW_WHOLE = {'mload': (0x4d80, 0x38be)}
SHADOW_FIELDS = tuple(STOCK_SHADOW)


def shadow_layout(ko):
    """{C path: (offset, size)} of the module's IQ shadow, 'size' the whole one (0, sizeof): stock's, or ours from the
    working copy's iq.h."""
    if 'isp_mid_chip' not in ko.syms:
        return {'size': (0, STOCK_SHADOW_SIZE), **STOCK_SHADOW_WHOLE, **STOCK_SHADOW}
    if 'shadow' not in _ours:
        _ours['shadow'] = probe_struct(IQ_H, 'iq_shadow', {**STOCK_SHADOW_WHOLE, **STOCK_SHADOW})
    return _ours['shadow']


def mload_size(ko):
    """The size of the module's MLOAD frame buffer: stock's, or ours from isp_abi.h."""
    if 'isp_mid_chip' not in ko.syms:
        return STOCK_MLOAD_SIZE
    if 'mload' not in _ours:
        _ours['mload'] = probe_struct(ISP_ABI_H, 'iq_mload_tables', STOCK_MLOAD_TABLES)
    return _ours['mload']['size'][1]


def shadow_at(ko, path):
    """The offset of a field of the module's IQ shadow."""
    return shadow_layout(ko)[path][0]


def shadow_size(ko):
    return shadow_layout(ko)['size'][1]


def shadow_fields(ko, image):
    """A shadow's bytes (image, in the module's layout) as its fields, one after the other."""
    layout = shadow_layout(ko)
    return tuple(bytes(image[layout[f][0]:layout[f][0] + layout[f][1]]) for f in SHADOW_FIELDS)


def shadow_read(ko, address):
    """The module's IQ shadow at address, field by field."""
    return shadow_fields(ko, ko.read(address, shadow_size(ko)))


def shadow_image(ko, stock):
    """Stock's shadow bytes in the module's layout: field by field, zero elsewhere."""
    layout = shadow_layout(ko)
    image = bytearray(layout['size'][1])
    for f in SHADOW_FIELDS:
        at, size = STOCK_SHADOW[f]
        image[layout[f][0]:layout[f][0] + size] = stock[at:at + size]
    return bytes(image)


def shadow_offset(ko, stock_offset):
    """A byte of stock's shadow at its place in the module's layout."""
    layout = shadow_layout(ko)
    for f in SHADOW_FIELDS:
        at, size = STOCK_SHADOW[f]
        if at <= stock_offset < at + size:
            return layout[f][0] + stock_offset - at
    raise AssertionError(f'stock shadow byte {stock_offset:#x} is in no field')


def _stock_payloads():
    """Stock's API parameter blocks in its order from ctx+0x36d54: (name, offset, size); None is spacing."""
    at = 0x36d54
    for name, size in (('demosaic', 416), ('nrdespike', 588), ('nrluma', 588), ('nrluma_adv', 2492), ('nr3d', 2116),
                       ('nr3d_ex', 36), ('nr3d_p1', 4), ('ccm', 488), ('saturation', 416), ('blacklevel', 144),
                       ('blacklevel_p1', 144), ('antifalsecolor', 144), ('crosstalk', 348), ('sharpness', 4904),
                       ('sharpness_ex', 1572), ('brightness', 76), ('lightness', 76), ('contrast', 76),
                       ('gamma', 26120), ('yuvgamma', 17416), ('adaptivegamma', 1028), ('colortogray', 4),
                       ('dynamicdp', 756), ('dynamicdp_cluster', 1164), ('hsv', 4940), ('wdr', 1640),
                       ('wdrcurveadv', 4), ('wdrcurvefull', 3900), (None, 0x1000), ('rgbir', 756), ('fpn', 4),
                       ('pfc', 400), ('pfc_ex', 32), ('defog', 28), ('nrchroma', 280), ('nrchroma_adv', 776),
                       ('nrchroma_pre', 416), ('r2y', 24), ('colortrans', 28), ('hdr', 960), ('hdr_ex', 28),
                       ('lsc', 592), ('lsc_ctrl', 148), ('alsc', 8336), ('alsc_ctrl', 148), ('effect', 12),
                       (None, 0xc), ('dummy', 26192), ('dummy_ex', 1548), ('temperature', 264), (None, 4),
                       ('alsc_adj', 152)):
        if name:
            yield name, at, size
        at += size


# The IQ context's method slots in stock's order (stock's iq_ctx +0x53b9c, one word each).
IQ_METHOD_SLOTS = ('get_version', 'set_version', 'get_init_status', 'get_iso_index', 'trigger', 'set_mode', 'get_mode',
                   'set_fast', 'get_fast', 'set_mirror_flip', 'calibrate_obc', 'calibrate_alsc', 'calibrate_lsc',
                   'calibrate_sdc')
# Stock's names of module-internal ISP functions and objects the tests call or read, and ours.
OWN_NAMES = {
    '_exp': 'iq_ipow', 'Callocate2dArray': 'iq_grid_alloc', 'cfg_getcfg_info_byenum': 'iq_item_lookup',
    'cfg_getcfgbyenum': 'iq_item_read', 'cfg_getcfgbyenum_ptr': 'iq_item_data', 'Decallocate2dArray': 'iq_grid_free',
    'g_IspAlgoInput': 'isp_algo_in', 'hal_IQ_API20_InitFuncPtr': 'iq_api_bind_setters',
    'hal_IQ_API20_InitParameters': 'iq_api_defaults', 'hal_IQ_API20_SET_ALL': 'iq_api_apply',
    'hal_IQ_Set_ALL': 'iq_run_ip', 'hal_IQ_Set_INIT': 'iq_set_initial',
    'int_to_twos_complement': 'iq_to_signed_field', 'Interp': 'iq_lerp', 'Interp_LUT': 'ae_curve_at',
    'Interp_LUT_IQ': 'ae_curve_at', 'InterpU64': 'iq_lerp_u64', 'interto_twos_complement': 'iq_to_s13',
    'IQ_API20_IPMode_Update': 'iq_api_modes', 'IQ_API20_SET_ALSC': 'iq_api_set_alsc',
    'IQ_API20_SET_LSC': 'iq_api_set_lsc', 'IQ_API20_SET_OBC': 'iq_api_set_obc',
    'IQ_API20_Trigger_CHK': 'iq_api_triggers', 'IQ_DoEffect': 'iq_apply_style', 'IQ_Get_cfgcnt': 'iq_item_count',
    'IQ_Get_cfgdata': 'iq_item_copy', 'IQ_IP_Bypass_ALL': 'iq_bypass_all', 'IQ_para_inter': 'iq_param_blend',
    'IQ_PARAMETER_TYPE': 'iq_item_width', 'IQ_Patch_ALSC': 'iq_adjust_alsc', 'IQ_Patch_ANTICT': 'iq_adjust_antict',
    'IQ_Patch_BNR': 'iq_adjust_bnr', 'IQ_Patch_DPC': 'iq_adjust_dpc', 'IQ_Patch_LSC': 'iq_adjust_lsc',
    'IQ_Patch_NR3D': 'iq_adjust_nr3d', 'IQ_Patch_NR3D_bAEAccControlMdThGain': 'iq_nr3d_ae_rerun',
    'IQ_Patch_OBC': 'iq_adjust_obc', 'IQ_Patch_OBC_P1': 'iq_adjust_obc_p1', 'IQ_Patch_RGBIR': 'iq_adjust_rgbir',
    'IQ_Patch_SpikeNR': 'iq_adjust_spike_nr', 'IQ_Patch_WDRLOC': 'iq_adjust_wdr_local',
    'IQ_Patch_YCUVM10': 'iq_adjust_ycuvm10', 'IQ_Patch_YEE': 'iq_adjust_yee', 'IQ_SET_CCM': 'iq_set_ccm',
    'IQ_SET_HSV': 'iq_set_hsv', 'IQ_Temp_Index_Check': 'iq_temperature_step',
    'IQ_Yuv2Bayer_Init': 'iq_init_yuv2bayer', 'IQ_Yuv_Init': 'iq_init_yuv',
    'ISP_Gamma16to12_Enable': 'isp_gamma16to12_enable', 'ISP_SenRGBIRFmt': 'isp_rgbir_format',
    'IspRegSetADJUV': 'iq_write_adjuv', 'IspRegSetALSC': 'iq_write_alsc', 'IspRegSetANTICT': 'iq_write_antict',
    'IspRegSetBNR': 'iq_write_bnr', 'IspRegSetCCM': 'iq_write_ccm', 'IspRegSetCOLORTRANS': 'iq_write_colortrans',
    'IspRegSetDECOMP': 'iq_write_decomp', 'IspRegSetDM': 'iq_write_dm', 'IspRegSetDPC': 'iq_write_dpc',
    'IspRegSetGAMA_16to12': 'iq_write_gamma_16_to_12', 'IspRegSetGAMA_C2A_ISP': 'iq_write_gamma_rgb',
    'IspRegSetGNR': 'iq_write_gnr', 'IspRegSetHDR': 'iq_write_hdr', 'IspRegSetHSV': 'iq_write_hsv',
    'IspRegSetINIT': 'iq_write_initial', 'IspRegSetLSC': 'iq_write_lsc', 'IspRegSetMXNR': 'iq_write_mxnr',
    'IspRegSetNR3D': 'iq_write_nr3d', 'IspRegSetOBC': 'iq_write_obc', 'IspRegSetOBC_P1': 'iq_write_obc_p1',
    'IspRegSetPFC': 'iq_write_pfc', 'IspRegSetR2Y': 'iq_write_r2y', 'IspRegSetRGBIR': 'iq_write_rgbir',
    'IspRegSetSDC': 'iq_write_sdc', 'IspRegSetSIIR': 'iq_write_siir', 'IspRegSetSpikeNR': 'iq_write_spike_nr',
    'IspRegSetUVM': 'iq_write_uvm', 'IspRegSetWDRLOC': 'iq_write_wdr_local', 'IspRegSetXNR': 'iq_write_xnr',
    'IspRegSetYCUVM10': 'iq_write_ycuvm10', 'IspRegSetYEE': 'iq_write_yee', 'IspRegSetYUVGAMA': 'iq_write_gamma_yuv',
    'LutGen_GAMA_EFFECT': 'iq_gamma_effect_lut', 'pIQ_Cali_ALSC_Apply': 'iq_calibrate_alsc',
    'pIQ_Cali_LSC_Apply': 'iq_calibrate_lsc', 'pIQ_Cali_OBC_Apply': 'iq_calibrate_obc',
    'pIQ_Cali_SDC_Apply': 'iq_calibrate_sdc', 'pIQ_IQTrigger': 'iq_trigger', 'roundRSl': 'iq_round_shift',
    'TwoComp2Int': 'iq_sign_extend_10', 'twos_complement_to_int': 'iq_from_signed_field',
    # 3a
    'AVXBASE2FNX10': 'isp_apex_fnumber_x10',
    'DrvAlgo_IF_AE_GetAEHDR': 'ae_api_get_hdr',
    'DrvAlgo_IF_AE_GetConverge': 'ae_api_get_convergence',
    'DrvAlgo_IF_AE_GetDayNightDetection': 'ae_api_get_day_night',
    'DrvAlgo_IF_AE_GetDayNightInfo': 'ae_api_get_day_night_state',
    'DrvAlgo_IF_AE_GetEVComp': 'ae_api_get_ev_bias',
    'DrvAlgo_IF_AE_GetExpMode': 'ae_api_get_mode',
    'DrvAlgo_IF_AE_GetExposureLimit': 'ae_api_get_limits',
    'DrvAlgo_IF_AE_GetFlicker': 'ae_api_get_flicker_mode',
    'DrvAlgo_IF_AE_GetFlickerEX': 'ae_api_get_flicker_ranges',
    'DrvAlgo_IF_AE_GetFlickerInfo': 'ae_api_get_flicker_state',
    'DrvAlgo_IF_AE_GetHistWghtY': 'ae_api_get_weighted_luma',
    'DrvAlgo_IF_AE_GetManualExpo': 'ae_api_get_manual_long',
    'DrvAlgo_IF_AE_GetManualExpoShort': 'ae_api_get_manual_short',
    'DrvAlgo_IF_AE_GetPlainExpTbl': 'ae_api_get_exposure_table',
    'DrvAlgo_IF_AE_GetPlainShortExpTbl': 'ae_api_get_short_exposure_table',
    'DrvAlgo_IF_AE_GetRGBIRAE': 'ae_api_get_rgbir',
    'DrvAlgo_IF_AE_GetStabilizer': 'ae_api_get_stabilizer',
    'DrvAlgo_IF_AE_GetState': 'ae_api_get_run_state',
    'DrvAlgo_IF_AE_GetStrategy': 'ae_api_get_strategy',
    'DrvAlgo_IF_AE_GetStrategyEX': 'ae_api_get_strategy_extra',
    'DrvAlgo_IF_AE_GetStrategyEXInfo': 'ae_api_get_strategy_state',
    'DrvAlgo_IF_AE_GetTarget': 'ae_api_get_target',
    'DrvAlgo_IF_AE_GetWinWgt': 'ae_api_get_weights',
    'DrvAlgo_IF_AE_GetWinWgtType': 'ae_api_get_weight_mode',
    'DrvAlgo_IF_AE_QueryExposureInfo': 'ae_api_read_exposure',
    'DrvAlgo_IF_AE_SetAEHDR': 'ae_api_set_hdr',
    'DrvAlgo_IF_AE_SetConverge': 'ae_api_set_convergence',
    'DrvAlgo_IF_AE_SetDayNightDetection': 'ae_api_set_day_night',
    'DrvAlgo_IF_AE_SetEVComp': 'ae_api_set_ev_bias',
    'DrvAlgo_IF_AE_SetExpMode': 'ae_api_set_mode',
    'DrvAlgo_IF_AE_SetExposureLimit': 'ae_api_set_limits',
    'DrvAlgo_IF_AE_SetFlickerEX': 'ae_api_set_flicker_ranges',
    'DrvAlgo_IF_AE_SetManualExpo': 'ae_api_set_manual_long',
    'DrvAlgo_IF_AE_SetManualExpoShort': 'ae_api_set_manual_short',
    'DrvAlgo_IF_AE_SetPlainExpTbl': 'ae_api_set_exposure_table',
    'DrvAlgo_IF_AE_SetPlainShortExpTbl': 'ae_api_set_short_exposure_table',
    'DrvAlgo_IF_AE_SetRGBIRAE': 'ae_api_set_rgbir',
    'DrvAlgo_IF_AE_SetStabilizer': 'ae_api_set_stabilizer',
    'DrvAlgo_IF_AE_SetState': 'ae_api_set_run_state',
    'DrvAlgo_IF_AE_SetStrategy': 'ae_api_set_strategy',
    'DrvAlgo_IF_AE_SetStrategyEX': 'ae_api_set_strategy_extra',
    'DrvAlgo_IF_AE_SetTarget': 'ae_api_set_target',
    'DrvAlgo_IF_AE_SetWinWgt': 'ae_api_set_weights',
    'DrvAlgo_IF_AE_SetWinWgtType': 'ae_api_set_weight_mode',
    'DrvAlgo_IF_AWB_GetAttr': 'awb_api_get_attributes',
    'DrvAlgo_IF_AWB_GetAttrEx': 'awb_api_get_extra_lights',
    'DrvAlgo_IF_AWB_GetCTMwb': 'awb_api_get_manual_ct',
    'DrvAlgo_IF_AWB_GetCTStats': 'awb_api_get_ct_grid',
    'DrvAlgo_IF_AWB_GetCurLightArea': 'awb_api_get_light_areas',
    'DrvAlgo_IF_AWB_GetDayNightDetection': 'awb_api_get_day_night',
    'DrvAlgo_IF_AWB_GetDayNightInfo': 'awb_api_get_day_night_state',
    'DrvAlgo_IF_AWB_GetGoldenLightArea': 'awb_api_get_golden_area',
    'DrvAlgo_IF_AWB_GetHWStats': 'awb_api_get_sensor_grid',
    'DrvAlgo_IF_AWB_GetMultiLSAttr': 'awb_api_get_multi_light',
    'DrvAlgo_IF_AWB_GetStabilizer': 'awb_api_get_stabilizer',
    'DrvAlgo_IF_AWB_QueryInfo': 'awb_api_read_state',
    'DrvAlgo_IF_AWB_SetAttr': 'awb_api_set_attributes',
    'DrvAlgo_IF_AWB_SetAttrEx': 'awb_api_set_extra_lights',
    'DrvAlgo_IF_AWB_SetCTMwb': 'awb_api_set_manual_ct',
    'DrvAlgo_IF_AWB_SetDayNightDetection': 'awb_api_set_day_night',
    'DrvAlgo_IF_AWB_SetGoldenLightArea': 'awb_api_set_golden_area',
    'DrvAlgo_IF_AWB_SetMultiLSAttr': 'awb_api_set_multi_light',
    'DrvAlgo_IF_AWB_SetStabilizer': 'awb_api_set_stabilizer',
    'DrvAlgo_IF_CALIv30_AWB_CaliApply': 'awb_apply_calibration',
    'GAIN2SVXBASE': 'isp_apex_gain_to_sv',
    'SV2GAIN': 'isp_apex_sv_to_gain',
    'TV2USEC': 'isp_apex_tv_to_usec',
    'USEC2TVXBASE': 'isp_apex_usec_to_tv',
    'compare': 'ae_grid_cell_compare',
    # api
    'CameraIspSetCus3ABypass': 'isp_api_set_3a_bypass',
    'CameraIsp_GetStatusCus3A': 'isp_api_get_custom_3a_status',
    'MS_CAM_ISP_GetAfHwStats': 'isp_api_read_af_grid',
    # dbg
    'CameraConfig_ISP_to_SC_interface': 'isp_dbg_configure_scaler_link',
    'MS_CAM_CaptureHdrRawImage': 'isp_dbg_request_hdr',
    'MS_CAM_CaptureRawImage': 'isp_dbg_request_raw',
    'MS_CAM_EnableISPOutImage': 'isp_dbg_enable_output_capture',
    'MS_CAM_GetImageResolution': 'isp_dbg_capture_size',
    '_MHalIspCheckExtDmaRequestFromTool': 'isp_dbg_query_dma',
    # dma
    'HalIsp_ExtWdmaGetLineCnt': 'isp_dma_output_lines',
    'ISP_DmaFbdEnable': 'isp_dma_fbd_enable',
    'ISP_GetDbg3DNRRingIndex': 'isp_dma_nr3d_slot',
    'ISP_GetRdmaFenceID': 'isp_dma_read_fence',
    'ISP_IsExtWdam420': 'isp_dma_output_is_420',
    'ISP_NE_SetStatsBuf': 'isp_dma_set_noise_stats_address',
    'ISP_RDMAEnable': 'isp_dma_read_enable',
    'ISP_RDMAReqBlank': 'isp_dma_read_request_gap',
    'ISP_RDMAReqBustNum': 'isp_dma_read_burst_length',
    'ISP_RDMAReqThd': 'isp_dma_read_request_threshold',
    'ISP_RDMAReset': 'isp_dma_read_reset',
    'ISP_ROTGetOutputLineCnt': 'isp_dma_rotator_lines',
    'ISP_RdmaAutoTriggerModeSelect': 'isp_dma_read_trigger_source',
    'ISP_RotationSWReset': 'isp_dma_rotator_reset',
    # fmode
    'Camera3DNR_BlockWidth': 'isp_nr3d_block_width',
    'Camera3DNR_GetConfigByLevel': 'isp_nr3d_config_at_level',
    'CameraISP_ImageGetResolution': 'isp_fmode_capture_size',
    'CameraISP_ImageStoreGetCounter': 'isp_fmode_capture_count',
    'CameraIspAlgo_DoHdrLinearAeConversion': 'isp_fmode_convert_hdr_exposure',
    'CameraIspAlgo_DoHdrLinearAeConversionParam': 'isp_fmode_convert_exposure_values',
    'CameraIspAlgo_GetAeHdrModeBySensorGainShutter': 'isp_fmode_exposure_hdr_mode',
    'CameraIspAlgo_IQProcFrame': 'isp_fmode_process_iq',
    'IspFrameCtxtRingBufCreate': 'isp_fmode_ring_init',
    'IspFrameCtxtRingBufFlush': 'isp_fmode_ring_flush',
    'IspFrameCtxtRingBufPop': 'isp_fmode_ring_pop',
    'IspFrameCtxtRingBufPush': 'isp_fmode_ring_push',
    'IspFrameCtxtRingBufRelease': 'isp_fmode_ring_free',
    'IspFrameCtxtRingBufStatus': 'isp_fmode_ring_status',
    'MHalVpeIspIrDmaPortConfig': 'isp_fmode_configure_ir_port',
    # frame
    'CameraCmdqBufModeRegW': 'isp_cmdq_write',
    'CameraCmdqBufModeRegWM': 'isp_cmdq_write_mask',
    'CameraIspAlgo_RefreshIqGainData': 'isp_frame_refresh_iq_gains',
    'CameraIspCmdqBuffer_GetNextWrBufPtr': 'isp_cmdq_next_buffer',
    'CameraIspCmdqBuffer_IndexMode_DeInit': 'isp_index_cmdq_stop',
    'CameraIspCmdqBuffer_IndexMode_Enable': 'isp_index_cmdq_enable',
    'CameraIspCmdqBuffer_IndexMode_Init': 'isp_index_cmdq_start',
    'CameraIspCmdqBuffer_IndexMode_KickoffSlave': 'isp_index_cmdq_start_slave',
    'CameraIspCmdqBuffer_IndexMode_RegWM': 'isp_index_cmdq_write_mask',
    'CameraIsp_3A_FrameCntInit': 'isp_frame_reset_3a_counts',
    'CameraIsp_AddDGainWorkQueue': 'isp_frame_queue_digital_gain',
    'CameraIsp_AddSensorShutterGainWorkQueue': 'isp_frame_queue_sensor_exposure',
    'CameraIsp_GetFrameMetaDataInfo': 'isp_frame_read_metadata',
    'CameraIsp_SaveFrameMetaDataInfoToPool': 'isp_frame_save_metadata',
    'CameraIsp_SensorAeNotify': 'isp_frame_notify_sensor_ae',
    'CameraIsp_SensorShutterGainCompensation': 'isp_frame_compensate_sensor_exposure',
    'CameraIsp_WorkQueueDeInit': 'isp_frame_stop_workers',
    'CameraIsp_WorkQueueInit': 'isp_frame_start_workers',
    'FrameDoneProc': 'isp_frame_output_done',
    'FrameStartProc': 'isp_frame_start',
    'IspMidWorkAdd': 'isp_frame_enqueue_work',
    'IspMidWorkCreate': 'isp_frame_create_work',
    'IspMidWorkDestroy': 'isp_frame_destroy_work',
    'IspMidWorkExecute': 'isp_frame_run_work',
    'IspMidWorkFlush': 'isp_frame_flush_work',
    'SensorFrameDoneISR': 'isp_frame_sensor_done_irq',
    'SensorFrameDoneProc': 'isp_frame_sensor_done',
    # hal
    'DrvIspISR': 'isp_drv_handle_irq',
    'DrvIspModuleClkInit': 'isp_clock_probe',
    'DrvIspModuleGetClkIndex': 'isp_clock_parent_index',
    'DrvIspModuleGetClkRate': 'isp_clock_read_rate',
    'DrvIspModuleSetClkByIndex': 'isp_clock_select_parent',
    'DrvIsp_GetDefaultClock': 'isp_drv_default_clock',
    'DrvIsp_GetSupportClockNum': 'isp_drv_clock_count',
    'DrvIsp_Open': 'isp_drv_acquire',
    'DrvIsp_SetClockRate': 'isp_drv_set_clock_rate',
    'HalClkgenCtrl': 'isp_clkgen_set',
    'HalClkgenGetFreq': 'isp_clkgen_read',
    'HalIspGetDefaultClock': 'isp_hal_default_clock',
    'HalIspGetInputMask': 'isp_hal_read_input_mask',
    'HalIspGetSupportClockNum': 'isp_hal_clock_count',
    'HalIspInputMask': 'isp_hal_set_input_mask',
    'HalIspSetClockRate': 'isp_hal_set_clock_rate',
    'HalIspVif_GetSensorMask': 'isp_hal_read_vif_mask',
    'HalIspVif_SensorMask': 'isp_hal_set_vif_mask',
    'HalIsp_ApplyIspBypassMode': 'isp_hal_bypass_iq',
    'HalIsp_Init': 'isp_hal_alloc',
    'HalIsp_InitReg': 'isp_hal_init_registers',
    'ISP_BayerTopClkEnable': 'isp_hal_gate_bayer_clock',
    'ISP_ConfigIspPipeSrcMux': 'isp_hal_select_pipe_source',
    'ISP_DisableISPDPClk': 'isp_hal_disable_ispdp_clock',
    'ISP_DisableRawDNClk': 'isp_hal_disable_raw_denoise_clock',
    'ISP_DpcClkEnable': 'isp_hal_gate_dpc_clock',
    'ISP_EnableDblBuf': 'isp_hal_set_double_buffering',
    'ISP_EnableISP': 'isp_hal_enable_pipe',
    'ISP_EnableISP_HDR': 'isp_hal_enable_hdr',
    'ISP_EnableRawDNWDMAClk': 'isp_hal_enable_raw_denoise_wdma_clock',
    'ISP_GetISPCrop': 'isp_hal_read_crop',
    'ISP_GetIrqResetIpStatus': 'isp_hal_read_reset_status',
    'ISP_ICPASync': 'isp_hal_set_icpa_sync',
    'ISP_IQEnable': 'isp_hal_enable_iq_block',
    'ISP_IQ_Init_Cfg': 'isp_hal_init_iq',
    'ISP_IQ_Init_Cfg_CameraOpen': 'isp_hal_init_open_iq',
    'ISP_IQ_WBG_Cfg': 'isp_hal_set_white_balance',
    'ISP_IQ_WBG_LSC_ALSC_SrcSel': 'isp_hal_select_shading_source',
    'ISP_ISPDP_GatedClk': 'isp_hal_gate_ispdp_clock',
    'ISP_InputImageResolution': 'isp_hal_set_input_size',
    'ISP_InterfaceClkEnable': 'isp_hal_gate_interface_clock',
    'ISP_IrqResetIp': 'isp_hal_reset_blocks',
    'ISP_IrqResetIpFlag': 'isp_hal_read_reset_request',
    'ISP_IrqResetSwIf': 'isp_hal_reset_interface',
    'ISP_Isp2SclEnable': 'isp_hal_enable_scaler_link',
    'ISP_Kernel_GatedClk': 'isp_hal_gate_kernel_clock',
    'ISP_LatchMode': 'isp_hal_set_latch_mode',
    'ISP_PixelTopClkEnable': 'isp_hal_gate_pixel_clock',
    'ISP_RMUXSrc': 'isp_hal_select_read_mux',
    'ISP_Raw_GatedClk': 'isp_hal_gate_raw_clock',
    'ISP_RegWM': 'isp_hal_write_mask',
    'ISP_SWReset': 'isp_hal_reset_pipe',
    'ISP_SaveDebugValue': 'isp_hal_write_debug_value',
    'ISP_SenBayerFmt': 'isp_hal_set_bayer_order',
    'ISP_SenDataPrecision': 'isp_hal_set_input_depth',
    'ISP_SenDataType': 'isp_hal_set_input_type',
    'ISP_SenFmtConv': 'isp_hal_set_input_conversion',
    'ISP_SenYCOrder': 'isp_hal_set_yuv_order',
    'ISP_SetBayerScaler': 'isp_hal_set_bayer_scaler',
    'ISP_SetHDRBufLineCountY': 'isp_hal_set_hdr_buffer_lines',
    'ISP_SetHDRCoreLineCountY': 'isp_hal_set_hdr_core_lines',
    'ISP_SetISPCrop': 'isp_hal_set_crop',
    'ISP_SetIspOutputLineCountInt': 'isp_hal_set_output_line_irq',
    'ISP_SetLineCountInt0': 'isp_hal_set_input_line_irq',
    'ISP_SetWDMACrop': 'isp_hal_set_wdma_crop',
    'ISP_WMUXSrc': 'isp_hal_select_write_mux',
    'ISP_WdrClkEnable': 'isp_hal_gate_wdr_clock',
    'IspSysGetRegBase': 'isp_hal_riu_base',
    'IspSysRegV2R': 'isp_hal_riu_offset',
    'Isp_Clock_Resume': 'isp_clock_resume',
    'Isp_Clock_Suspend': 'isp_clock_suspend',
    'Isp_Driver_Exit': 'isp_hal_driver_stop',
    'Isp_Driver_Init': 'isp_hal_driver_start',
    '_DrvIsp_IsFrameMode': 'isp_drv_is_frame_mode',
    'gIspDrvHandle': 'isp_drv_current',
    'gIspIrqLineCntStats': 'isp_irq_line_history',
    'g_nIspResetIpFlag': 'isp_irq_reset_flags',
    'g_pIspHalHandler': 'isp_hal_current',
    'gtIspFrameIntervalInfo': 'isp_irq_state',
    # iq
    'pIQ_GetFastMode': 'iq_read_fast_mode',
    'pIQ_GetIQParaInitStatus': 'iq_parameters_ready',
    'pIQ_GetIQVersion': 'iq_read_version',
    'pIQ_GetIsoInd': 'iq_read_iso_band',
    'pIQ_GetParaMode': 'iq_read_parameter_mode',
    'pIQ_SetFastMode': 'iq_set_fast_mode',
    'pIQ_SetIQVersion': 'iq_set_version',
    'pIQ_SetMirrorFlip': 'iq_set_orientation',
    'pIQ_SetParaMode': 'iq_set_parameter_mode',
    # iqapi
    'IQ_API20_SET_ADJUV': 'iq_api_set_adjuv',
    'IQ_API20_SET_CCM': 'iq_api_set_ccm',
    'IQ_API20_SET_COLORTRANS': 'iq_api_set_colortrans',
    'IQ_API20_SET_CTG': 'iq_api_set_ctg',
    'IQ_API20_SET_EFFECT': 'iq_api_set_effect',
    'IQ_API20_SET_FCOLOR': 'iq_api_set_false_color',
    'IQ_API20_SET_GAMA_C2A_ISP': 'iq_api_set_gamma_rgb',
    'IQ_API20_SET_HSV': 'iq_api_set_hsv',
    'IQ_API20_SET_R2Y': 'iq_api_set_r2y',
    'IQ_API20_SET_TEMP': 'iq_api_set_temperature',
    'IQ_API20_SET_YCUVM10': 'iq_api_set_ycuvm10',
    'IQ_API20_SET_YUVGAMA': 'iq_api_set_gamma_yuv',
    'hal_IQ_API20_EnGet': 'iq_api_read_enabled',
    # iqcolor
    'IQ_CCM_smooth': 'iq_smooth_ccm',
    # iqconv
    'IQ_API20_SET_DEFOG': 'iq_api_set_defog',
    'IQ_API20_SET_DEMOSAIC': 'iq_api_set_demosaic',
    'IQ_API20_SET_DPC': 'iq_api_set_dpc',
    'IQ_API20_SET_DPC_CLUSTER': 'iq_api_set_dpc_cluster',
    'IQ_API20_SET_DUMMY': 'iq_api_set_test_pattern',
    'IQ_API20_SET_DUMMY_EX': 'iq_api_set_test_pattern_extra',
    'IQ_API20_SET_GE': 'iq_api_set_ge',
    'IQ_API20_SET_GNR': 'iq_api_set_gnr',
    'IQ_API20_SET_HDR': 'iq_api_set_hdr',
    'IQ_API20_SET_HDR_EX': 'iq_api_set_hdr_extra',
    'IQ_API20_SET_MXNR': 'iq_api_set_mxnr',
    'IQ_API20_SET_NLM': 'iq_api_set_nlm',
    'IQ_API20_SET_NR3D': 'iq_api_set_nr3d',
    'IQ_API20_SET_NR3D_EX': 'iq_api_set_nr3d_extra',
    'IQ_API20_SET_OBC_P1': 'iq_api_set_obc_p1',
    'IQ_API20_SET_PFC': 'iq_api_set_pfc',
    'IQ_API20_SET_PFC_EX': 'iq_api_set_pfc_extra',
    'IQ_API20_SET_RGBIR': 'iq_api_set_rgbir',
    'IQ_API20_SET_SIIR': 'iq_api_set_siir',
    'IQ_API20_SET_SpikeNR': 'iq_api_set_spike_nr',
    'IQ_API20_SET_WDRCurveFull': 'iq_api_set_wdr_curve',
    'IQ_API20_SET_WDR_LOC': 'iq_api_set_wdr_local',
    'IQ_API20_SET_XNR': 'iq_api_set_xnr',
    'IQ_API20_SET_YEE': 'iq_api_set_yee',
    'IQ_API20_SET_YEE_EX': 'iq_api_set_yee_extra',
    # iqreg
    'WriteRegs': 'iq_write_shadow_fields',
    # mid
    'BufGetMiuAddr': 'isp_pool_buffer_miu',
    'BufGetVirtAddr': 'isp_pool_buffer_cpu',
    'BufPoolGet': 'isp_pool_take',
    'BufPoolGetElmSize': 'isp_pool_buffer_size',
    'BufPoolGetMaxUsed': 'isp_pool_high_water',
    'BufPoolInit': 'isp_pool_create',
    'BufPoolPut': 'isp_pool_return',
    'BufPoolRelease': 'isp_pool_destroy',
    'CameraCheckExtWdma420': 'isp_mid_ext_wdma_is_420',
    'CameraGetCurTime': 'isp_mid_time_now',
    'CameraIspScl_Yuv2B_Settle': 'isp_mid_configure_scaler_yuv_to_bayer',
    'CameraIsp_ChDataOpenedCounter': 'isp_mid_count_open_channels',
    'CameraIsp_CheckOpenAttrParamValid': 'isp_mid_check_open_args',
    'CameraIsp_EnableChannel3A': 'isp_mid_enable_channel_3a',
    'CameraIsp_GetMappingVifCh': 'isp_mid_channel_to_vif',
    'CameraIsp_GetVifChBySensorId': 'isp_mid_sensor_to_vif',
    'CameraIsp_InitChannelFmt': 'isp_mid_set_channel_formats',
    'CameraIsp_InitIspAttribute': 'isp_mid_build_mode',
    'CameraOS_MutexLock': 'isp_mid_lock',
    'CameraOS_MutexUnlock': 'isp_mid_unlock',
    'GetMiuSelBoundry': 'isp_mid_miu_boundary',
    'IspGetRiuAddrBase': 'isp_mid_riu_base',
    'IspLogGetEn': 'isp_mid_log_mask',
    'IspLogSetEn': 'isp_mid_set_log_mask',
    'IspMid_Driver_Exit': 'isp_mid_driver_stop',
    'IspMid_Driver_Init': 'isp_mid_driver_start',
    'IspMid_IsEnableHdrPipe': 'isp_mid_uses_hdr_pipe',
    'IspMid_IsFrameMode': 'isp_mid_is_frame_mode',
    'IspMid_IsGamma16to12Enable': 'isp_mid_uses_gamma_16_to_12',
    'IspMid_IsPost3DNR': 'isp_mid_uses_post_nr3d',
    'IspMid_IsRGBIRType': 'isp_mid_is_rgbir',
    'IspMid_IsSensorBindExist': 'isp_mid_sensor_is_bound',
    'IspMid_IsYUV': 'isp_mid_uses_yuv',
    'MhalCameraClose': 'isp_mid_close_channel',
    '_GetIspRootPath': 'isp_mid_iq_directory',
    '_MHalVpeIspPixelFormatToBPP': 'isp_mid_bits_per_pixel',
    '_MHalVpeIspPixelFormatToBayerID': 'isp_mid_bayer_order',
    '_MHalVpeIspPixelFormatToYuvOrder': 'isp_mid_yuv_order',
    # stats
    'CameraGetAFFilterAttr': 'isp_stats_read_af_filter',
    'CameraGetAFFilterSq': 'isp_stats_read_af_square_filter',
    'CameraGetAFLdg': 'isp_stats_read_af_ldg',
    'CameraGetAFPreFilter': 'isp_stats_read_af_prefilter',
    'CameraGetAFWindow': 'isp_stats_read_af_windows',
    'CameraGetAFYMap': 'isp_stats_read_af_luma_map',
    'CameraGetAF_ROI_Mode': 'isp_stats_read_af_roi_mode',
    'CameraGetAF_Source': 'isp_stats_read_af_source',
    'CameraGetAF_YParam': 'isp_stats_read_af_luma_weights',
    'CameraGetAeStats': 'isp_stats_read_ae',
    'CameraGetAfStats': 'isp_stats_get_channel_af',
    'CameraGetAwbStats': 'isp_stats_read_awb',
    'CameraGetAwbWinBlock': 'isp_stats_read_awb_grid',
    'CameraGetHistoStats': 'isp_stats_read_histogram',
    'CameraGetHistoWins': 'isp_stats_read_histogram_windows',
    'CameraGetRgbIrHistoStats': 'isp_stats_read_rgbir_histogram',
    'CameraIspAlgo_AWB_SwitchSourceHdrPipe': 'isp_stats_route_hdr_awb',
    'CameraIsp_ReopenEvent': 'isp_stats_reopen_events',
    'CameraIsp_StatisticsAllocateBuffer': 'isp_stats_alloc',
    'CameraIsp_TriggerAlgoEvent': 'isp_stats_signal_ready',
    'CameraSetAFFilterAttr': 'isp_stats_set_af_filter',
    'CameraSetAFFilterSq': 'isp_stats_set_af_square_filter',
    'CameraSetAFLdg': 'isp_stats_set_af_ldg',
    'CameraSetAFPreFilter': 'isp_stats_set_af_prefilter',
    'CameraSetAFWindow': 'isp_stats_set_af_windows',
    'CameraSetAFYMap': 'isp_stats_set_af_luma_map',
    'CameraSetAF_ROI_Mode': 'isp_stats_set_af_roi_mode',
    'CameraSetAF_Source': 'isp_stats_set_af_source',
    'CameraSetAF_YParam': 'isp_stats_set_af_luma_weights',
    'CameraSetAeWinBlock': 'isp_stats_set_ae_grid',
    'CameraSetAeWinBlockRange': 'isp_stats_set_ae_bounds',
    'CameraSetAwbWinBlock': 'isp_stats_set_awb_grid',
    'CameraSetAwbWinBlockRange': 'isp_stats_set_awb_bounds',
    'CameraSetHistoWins': 'isp_stats_set_histogram_windows',
    'ISP_AE_GetWin': 'isp_stats_hw_read_ae_window',
    'ISP_AE_SetDgain': 'isp_stats_hw_set_ae_digital_gain',
    'ISP_AE_SetDgain_P1': 'isp_stats_hw_set_ae_digital_gain_p1',
    'ISP_AE_SetDgain_Post': 'isp_stats_hw_set_ae_post_gain',
    'ISP_RGBIR_GetWins': 'isp_stats_hw_read_rgbir_windows',
    'ISP_RGBIR_SetAttr': 'isp_stats_hw_set_rgbir_config',
    'ISP_RGBIR_SetMonitorEnable': 'isp_stats_hw_enable_rgbir_monitor',
    'IspmidFrameEvent': 'isp_stats_signal_frame',
}


def item_info(world, ko, cfg, item, out):
    """An IQ file item's metadata, as (status, its four words in stock's order: columns, rows, type, offset); ours
    takes no reserved argument and keeps the words as offset, type, rows, columns."""
    if 'isp_mid_chip' in ko.syms:
        status = world.call('cfg_getcfg_info_byenum', (cfg, item, out))
        offset, type_, rows, columns = struct.unpack('<4I', ko.read(out, 16))
        return status, struct.pack('<4I', columns, rows, type_, offset)
    return world.call('cfg_getcfg_info_byenum', (cfg, item, 0, out)), ko.read(out, 16)


def own_names(ko):
    """Our module's symbols also under stock's names (OWN_NAMES), so a test names a function once for both."""
    if 'isp_mid_chip' in ko.syms:
        for stock, ours in OWN_NAMES.items():
            if ours in ko.syms:
                ko.syms.setdefault(stock, ko.syms[ours])


# A channel's IQ context (iq.h struct iq_ctx), field by field. STOCK_CTX is stock's [R: iq.h while it kept stock's
# layout]: each table-driven IP's IQ-file rows, API rows, output block, interpolation record and flags by IP name, the
# API's parameter blocks, the index and run state by name. STOCK_CTX_OWN is what only stock writes (a one-byte
# allocation's address, debug copies and selections, a print flag, a byte after Effect only its API init sets, a
# switch byte only its parameter init sets, the CCM's always-zero low row, 3DNR's unused bytes and its second set that
# only its parameter init writes): no field of ours, not compared. Stock's other bytes are spacing: no field, and zero.
STOCK_CTX = {
    'chip': (0x0, 0x2),
    'ir_iso': (0x2, 0x100),
    'gain_table': (0x104, 0x80),
    'extend_iso': (0x184, 0x1),
    'iso': (0x185, 0x1),
    'init': (0x186, 0x13c),
    'file.decomp': (0x2c2, 0x24),
    'file.bnr': (0x2e6, 0x380),
    'file.nr3d': (0x666, 0x2fa0),
    'file.obc': (0x3636, 0x160),
    'file.obc_p1': (0x3796, 0x160),
    'file.lsc': (0x3916, 0x276),
    'file.alsc': (0x3b8f, 0x212a),
    'file.hdr': (0x5cbc, 0xee0),
    'file.gamma_16_to_12': (0x6b9c, 0xa0),
    'file.dpc': (0x6c3c, 0xb00),
    'file.antict': (0x774c, 0x200),
    'file.rgbir': (0x794c, 0x3c0),
    'file.wdr_local': (0x7d0c, 0x2020),
    'file.spike_nr': (0x9d2c, 0x480),
    'file.sdc': (0xa1ac, 0x40e),
    'file.dm': (0xa5ba, 0x6c0),
    'file.ccm': (0xac7a, 0x3c0),
    'file.hsv': (0xb03a, 0x340),
    'file.gamma_rgb': (0xb37a, 0x6080),
    'file.r2y': (0x113fa, 0x18),
    'file.xnr': (0x11422, 0x260),
    'file.yee': (0x11682, 0x2900),
    'file.siir': (0x13f82, 0x600),
    'file.pfc': (0x14592, 0x660),
    'file.gnr': (0x14bf3, 0xc00),
    'file.uvm': (0x157f3, 0x160),
    'file.adjuv': (0x15953, 0x500),
    'file.mxnr': (0x15e53, 0x1a0),
    'file.gamma_yuv': (0x15ff3, 0x40e0),
    'file.ycuvm10': (0x1a0d3, 0xe0),
    'file.colortrans': (0x1a1b3, 0x20),
    'row_gain': (0x1a1d8, 0x4),
    'out.decomp': (0x1a1dc, 0x24),
    'out.bnr': (0x1a200, 0x38),
    'out.nr3d': (0x1a238, 0x2fa),
    'out.obc': (0x1a535, 0x16),
    'out.obc_p1': (0x1a54b, 0x16),
    'out.lsc': (0x1a563, 0xd2),
    'out.alsc': (0x1a636, 0xb0e),
    'out.hdr': (0x1b145, 0xee),
    'out.gamma_16_to_12': (0x1b233, 0xa0),
    'out.dpc': (0x1b2d3, 0xb0),
    'out.antict': (0x1b384, 0x20),
    'out.rgbir': (0x1b3a4, 0x3c),
    'out.wdr_local': (0x1b3e0, 0x202),
    'out.spike_nr': (0x1b5e2, 0x48),
    'out.sdc': (0x1b62a, 0x40e),
    'out.dm': (0x1ba38, 0x6c),
    'out.ccm': (0x1baa4, 0x3c),
    'out.hsv': (0x1bae0, 0x34),
    'out.gamma_rgb': (0x1bb14, 0x608),
    'out.r2y': (0x1c11c, 0x18),
    'out.xnr': (0x1c135, 0x26),
    'out.yee': (0x1c15b, 0x290),
    'out.siir': (0x1c3eb, 0x60),
    'out.pfc': (0x1c44c, 0x66),
    'out.gnr': (0x1c4b2, 0xc0),
    'out.uvm': (0x1c572, 0x16),
    'out.adjuv': (0x1c589, 0x50),
    'out.mxnr': (0x1c5d9, 0x1a),
    'out.gamma_yuv': (0x1c5f3, 0x40e),
    'out.ycuvm10': (0x1ca01, 0xe),
    'out.colortrans': (0x1ca0f, 0x20),
    'gamma_levels': (0x1ca30, 0xc0),
    'ccm_percent': (0x1caf0, 0x10),
    'hsv_neutral': (0x1cb00, 0x340),
    'api.decomp': (0x1ce40, 0x24),
    'api.bnr': (0x1ce64, 0x380),
    'api.nr3d': (0x1d1e4, 0x2fa0),
    'api.obc': (0x201b4, 0x160),
    'api.obc_p1': (0x20314, 0x160),
    'api.lsc': (0x20494, 0x276),
    'api.alsc': (0x2070d, 0x212a),
    'api.hdr': (0x2283a, 0xee0),
    'api.gamma_16_to_12': (0x2371a, 0xa0),
    'api.dpc': (0x237ba, 0xb00),
    'api.antict': (0x242ca, 0x200),
    'api.rgbir': (0x244ca, 0x3c0),
    'api.wdr_local': (0x2488a, 0x2020),
    'api.spike_nr': (0x268aa, 0x480),
    'api.sdc': (0x26d2a, 0x40e),
    'api.dm': (0x27138, 0x6c0),
    'api.ccm': (0x277f8, 0x3c0),
    'api.hsv': (0x27bb8, 0x340),
    'api.gamma_rgb': (0x27ef8, 0x6080),
    'api.r2y': (0x2df78, 0x18),
    'api.xnr': (0x2dfa0, 0x260),
    'api.yee': (0x2e200, 0x2900),
    'api.siir': (0x30b00, 0x600),
    'api.mxnr': (0x31100, 0x1a0),
    'api.pfc': (0x312b0, 0x660),
    'api.gnr': (0x31910, 0xc00),
    'api.uvm': (0x32510, 0x160),
    'api.adjuv': (0x32671, 0x500),
    'api.gamma_yuv': (0x32b71, 0x40e0),
    'api.ycuvm10': (0x36c51, 0xe0),
    'api.colortrans': (0x36d31, 0x20),
    **{f'api_payloads.{name}': (at, size) for name, at, size in _stock_payloads()},
    'run.temperature.now': (0x5351c, 0x1),
    'api_dirty': (0x535b8, 0xd4),
    'api_bypass': (0x5368c, 0xd4),
    'color_to_gray': (0x53762, 0x1),
    'index.ir_table': (0x53770, 0x4),
    'index.gain_table': (0x53774, 0x4),
    'index.index': (0x53778, 0x4),
    'index.gain': (0x5377c, 0x4),
    'index.previous_index': (0x53780, 0x4),
    'index.ir_block': (0x53784, 0x4),
    'index.plain_index': (0x53788, 0x4),
    'index.remapped_index': (0x5378c, 0x4),
    'index.ct_index': (0x53790, 0x4),
    'index.alsc_previous': (0x53794, 0x4),
    'index.alsc_target': (0x53798, 0x4),
    'index.last_ct': (0x5379c, 0x4),
    'index.target_ct': (0x537a0, 0x4),
    'index.ct': (0x537a4, 0x4),
    'index.raw_ct': (0x537a8, 0x4),
    'index.ct_threshold': (0x537ac, 0x40),
    'index.alsc_ct': (0x537ec, 0xc),
    'index.identity': (0x537f8, 0x40),
    'index.ccm_history': (0x5383c, 0x80),
    'index.ct_copy': (0x538bc, 0x1),
    'index.ct_copied': (0x538bd, 0x1),
    'index.last_trigger_gain': (0x538c0, 0x4),
    'index.total_gain': (0x538c4, 0x4),
    'index.ir': (0x538c8, 0x2),
    'index.first_run': (0x538cc, 0x4),
    'index.fast': (0x538d0, 0x1),
    'index.forced_iso': (0x538d1, 0x1),
    'index.force_index': (0x538d2, 0x1),
    'index.force_pending': (0x538d3, 0x1),
    'index.debug_ip': (0x538d4, 0x1),
    'index.mode': (0x538dc, 0x4),
    'index.init': (0x538e0, 0x4),
    'index.itp.decomp': (0x538e4, 0x12),
    'index.itp.bnr': (0x538f6, 0xc),
    'index.itp.nr3d': (0x53902, 0x4a),
    'index.itp.obc': (0x5394c, 0xc),
    'index.itp.obc_p1': (0x53958, 0xc),
    'index.itp.lsc': (0x53964, 0xc),
    'index.itp.alsc': (0x53970, 0x12),
    'index.itp.hdr': (0x53982, 0x46),
    'index.itp.gamma_16_to_12': (0x539c8, 0x6),
    'index.itp.dpc': (0x539ce, 0x2a),
    'index.itp.antict': (0x539f8, 0xa),
    'index.itp.rgbir': (0x53a02, 0xe),
    'index.itp.wdr_local': (0x53a10, 0x2c),
    'index.itp.spike_nr': (0x53a3c, 0x10),
    'index.itp.sdc': (0x53a4c, 0x8),
    'index.itp.dm': (0x53a54, 0x22),
    'index.itp.ccm': (0x53a76, 0x8),
    'index.itp.hsv': (0x53a7e, 0x4),
    'index.itp.gamma_rgb': (0x53a82, 0x8),
    'index.itp.r2y': (0x53a8a, 0x4),
    'index.itp.yee': (0x53a8e, 0x5a),
    'index.itp.xnr': (0x53ae8, 0x14),
    'index.itp.siir': (0x53afc, 0x14),
    'index.itp.pfc': (0x53b10, 0x20),
    'index.itp.gnr': (0x53b30, 0x18),
    'index.itp.uvm': (0x53b48, 0x4),
    'index.itp.adjuv': (0x53b4c, 0x12),
    'index.itp.mxnr': (0x53b5e, 0x8),
    'index.itp.gamma_yuv': (0x53b66, 0xa),
    'index.itp.ycuvm10': (0x53b70, 0x6),
    'index.itp.colortrans': (0x53b76, 0xa),
    'index.interpolating_ips': (0x53b80, 0x4),
    'index.gain_delta_threshold': (0x53b84, 0x4),
    'input': (0x53b88, 0x4),
    'shadow': (0x53b8c, 0x4),
    'shadow_flags': (0x53b90, 0x4),
    'mload': (0x53b94, 0x4),
    'cfg': (0x53b98, 0x4),
    **{f'run.methods.{name}': (0x53b9c + 4 * i, 4) for i, name in enumerate(IQ_METHOD_SLOTS)},
    'run.conv_state': (0x53bd4, 0x4),
    'run.nr3d.dimensions': (0x53bd8, 0x8),
    'run.nr3d.thresholds': (0x53bf4, 0xd8),
    'run.nr3d.profile': (0x53ccc, 0x180),
    'run.contrast_high': (0x540c0, 0x200),
    'run.contrast_low': (0x542c0, 0x200),
    'run.debug_trigger': (0x544ce, 0x1),
    'run.debug_override': (0x544cf, 0x1),
    'run.debug_selected_ip': (0x544d1, 0x1),
    'run.debug_reset': (0x544d6, 0x1),
    'run.trigger_class': (0x544d8, 0xc8),
    'run.trigger_list': (0x545a0, 0x96),
    'run.trigger_count': (0x54636, 0x3),
    'run.present': (0x5463c, 0xc8),
    'run.ran': (0x54704, 0x32),
    'run.mode': (0x54738, 0xc8),
    'run.forced': (0x54800, 0xc8),
    'run.trigger': (0x548c8, 0xc8),
    'run.last_run': (0x54990, 0xc8),
    'run.itp_flags.decomp': (0x54fec, 0x44),
    'run.itp_flags.bnr': (0x55038, 0x28),
    'run.itp_flags.nr3d': (0x55068, 0x120),
    'run.itp_flags.obc': (0x55190, 0x28),
    'run.itp_flags.obc_p1': (0x551c0, 0x28),
    'run.itp_flags.lsc': (0x551f0, 0x2c),
    'run.itp_flags.alsc': (0x55224, 0x40),
    'run.itp_flags.hdr': (0x5526c, 0x110),
    'run.itp_flags.gamma_16_to_12': (0x55384, 0x14),
    'run.itp_flags.dpc': (0x553a0, 0xa0),
    'run.itp_flags.antict': (0x55448, 0x20),
    'run.itp_flags.rgbir': (0x55470, 0x30),
    'run.itp_flags.wdr_local': (0x554a8, 0xa8),
    'run.itp_flags.spike_nr': (0x55558, 0x3c),
    'run.itp_flags.sdc': (0x5559c, 0x1c),
    'run.itp_flags.dm': (0x555c0, 0x84),
    'run.itp_flags.ccm': (0x5564c, 0x18),
    'run.itp_flags.hsv': (0x5566c, 0xc),
    'run.itp_flags.gamma_rgb': (0x55680, 0x18),
    'run.itp_flags.r2y': (0x556a0, 0xc),
    'run.itp_flags.yee': (0x556b4, 0x164),
    'run.itp_flags.xnr': (0x55820, 0x48),
    'run.itp_flags.siir': (0x55870, 0x48),
    'run.itp_flags.pfc': (0x558c0, 0x7c),
    'run.itp_flags.gnr': (0x55944, 0x58),
    'run.itp_flags.uvm': (0x559a4, 0xc),
    'run.itp_flags.adjuv': (0x559b8, 0x44),
    'run.itp_flags.mxnr': (0x55a04, 0x1c),
    'run.itp_flags.gamma_yuv': (0x55a28, 0x24),
    'run.itp_flags.ycuvm10': (0x55a54, 0x14),
    'run.itp_flags.colortrans': (0x55a70, 0x1c),
    'run.api_enabled': (0x55b18, 0xd4),
    'run.mirror': (0x55bec, 0x4),
    'run.flip': (0x55bf4, 0x4),
    'run.width': (0x55bf8, 0x2),
    'run.height': (0x55bfa, 0x2),
    'run.frame': (0x55bfc, 0x4),
    'run.exposure_gain': (0x55c00, 0x4),
    'run.exposure_shutter': (0x55c04, 0x4),
    'run.init_status': (0x55c08, 0x4),
    'run.wdr_enable': (0x55c0c, 0x4),
    'run.hdr_enable': (0x55c10, 0x4),
    'run.alsc_width': (0x55c14, 0x1),
    'run.alsc_height': (0x55c15, 0x1),
    'run.alsc_adj.gain': (0x55c18, 0x4),
    'run.alsc_adj.previous': (0x55c1c, 0x4),
    'run.alsc_adj.direction': (0x55c20, 0x2),
    'run.alsc_adj.window': (0x55c22, 0x1),
    'run.alsc_adj.converged': (0x55c23, 0x1),
    'run.alsc_adj.failed': (0x55c24, 0x1),
    'run.alsc_adj.retries': (0x55c25, 0x1),
    'run.alsc_adj.phase': (0x55c28, 0x4),
    'run.alsc_adj.started': (0x55c2c, 0x1),
    'run.alsc_adj.pause': (0x55c2d, 0x1),
    'run.alsc_lines': (0x55c30, 0x2000),
    'run.print_mode': (0x57c30, 0x2),
    'run.last_command': (0x57c32, 0x2),
    'run.temperature.previous': (0x57c34, 0x1),
    'run.temperature.upper': (0x57c35, 0x1),
    'run.temperature.lower': (0x57c36, 0x1),
    'run.defog_source': (0x57c38, 0x200),
    'run.defog_work': (0x57e38, 0x200),
    'run.bayer_path': (0x58038, 0x4),
    'run.version': (0x5803c, 0x4),
}
STOCK_CTX_OWN = {'run.allocation': (0x544c4, 4), 'run.debug_copies': (0x544cc, 2), 'run.debug_port': (0x544d0, 1),
                 'run.debug_dump': (0x544d2, 4), 'run.print_flag': (0x544d7, 1), 'effect_flag': (0x4c7b4, 1),
                 'switch_unused': (0x53763, 1),
                 'ccm_low_row': (0x53838, 4), 'nr3d_unused': (0x53be0, 0x14), 'nr3d_second': (0x53e4c, 0x274)}
# Places the tests pass as addresses, not compared, found before the fields in them: the API's parameter blocks whole.
STOCK_CTX_WHOLE = {'api_payloads': (0x36d54, 0x1c864)}
STOCK_CTX_SIZE = 0x58040
_STOCK_CTX_ALL = sorted([*STOCK_CTX.values(), *STOCK_CTX_OWN.values()])
_STOCK_CTX_SPACING = [(a + n, b) for (a, n), (b, _) in zip(_STOCK_CTX_ALL, _STOCK_CTX_ALL[1:] + [(STOCK_CTX_SIZE, 0)])
                      if a + n < b]
CTX_FIELDS = tuple(STOCK_CTX)


def ctx_layout(ko):
    """{C path: (offset, size)} of the module's IQ context, 'size' the whole one: stock's, or ours from iq.h."""
    if 'isp_mid_chip' not in ko.syms:
        return {'size': (0, STOCK_CTX_SIZE), **STOCK_CTX_WHOLE, **STOCK_CTX}
    if 'ctx' not in _ours:
        _ours['ctx'] = probe_struct(IQ_H, 'iq_ctx', {**STOCK_CTX_WHOLE, **STOCK_CTX})
    return _ours['ctx']


def ctx_at(ko, path):
    """The offset of a field of the module's IQ context."""
    return ctx_layout(ko)[path][0]


def ctx_size(ko):
    return ctx_layout(ko)['size'][1]


def ctx_fields(ko, image):
    """An IQ context's bytes (image, in the module's layout) as its fields, one after the other; stock's spacing must
    stay zero."""
    layout = ctx_layout(ko)
    if 'isp_mid_chip' not in ko.syms:
        for at, end in _STOCK_CTX_SPACING:
            check(bytes(image[at:end]), bytes(end - at), f'stock IQ context spacing at {at:#x}')
    return tuple(bytes(image[layout[f][0]:layout[f][0] + layout[f][1]]) for f in CTX_FIELDS)


def ctx_image(ko, stock):
    """Stock's IQ context bytes in the module's layout: field by field, zero elsewhere."""
    layout = ctx_layout(ko)
    image = bytearray(layout['size'][1])
    for f in CTX_FIELDS:
        at, size = STOCK_CTX[f]
        image[layout[f][0]:layout[f][0] + size] = stock[at:at + size]
    return bytes(image)


def ctx_spans(ko, stock_offset, size):
    """Stock's IQ context bytes [stock_offset, +size) at their places in the module's layout, field by field:
    (module offset, offset into the bytes, length); stock's spacing has no place."""
    layout, end = ctx_layout(ko), stock_offset + size
    for f in CTX_FIELDS:
        at, n = STOCK_CTX[f]
        low, high = max(at, stock_offset), min(at + n, end)
        if low < high:
            yield layout[f][0] + low - at, low - stock_offset, high - low


def ctx_write(ko, ctx, stock_offset, data):
    """data, placed at stock_offset in stock's IQ context, written into the module's context at ctx."""
    for at, i, n in ctx_spans(ko, stock_offset, len(data)):
        ko.write(ctx + at, bytes(data[i:i + n]))


def ctx_read(ko, ctx, stock_offset, size):
    """The module's context at ctx read as stock's bytes [stock_offset, +size); stock's spacing reads as zero."""
    data = bytearray(size)
    for at, i, n in ctx_spans(ko, stock_offset, size):
        data[i:i + n] = ko.read(ctx + at, n)
    return bytes(data)


def ctx_stock_own(ko, stock_offset):
    """A byte of stock's IQ context that only stock writes (STOCK_CTX_OWN), when the module is ours."""
    return 'isp_mid_chip' in ko.syms and any(at <= stock_offset < at + n for at, n in STOCK_CTX_OWN.values())


def ctx_offset(ko, stock_offset):
    """A byte of stock's IQ context at its place in the module's layout."""
    layout = ctx_layout(ko)
    for f in CTX_FIELDS:
        at, size = STOCK_CTX[f]
        if at <= stock_offset < at + size:
            return layout[f][0] + stock_offset - at
    raise AssertionError(f'stock IQ context byte {stock_offset:#x} is in no field')


def mid_at(ko, path):
    """The address of a field of the module's mid handler g_tIspMidHandler: stock's offset, or ours from isp_abi.h."""
    layout = STOCK_MID
    if 'isp_mid_chip' in ko.syms:
        if 'mid' not in _ours:
            _ours['mid'] = probe_struct(ISP_ABI_H, 'isp_mid_abi', STOCK_MID)
        layout = _ours['mid']
    return ko.syms['g_tIspMidHandler'] + layout[path][0]


def probe_struct(header, name, paths):
    """offsetof and sizeof of each path in our struct name, 'size' the whole struct, from an object the kernel tree
    builds."""
    names = [p for p in paths if p != 'size']
    body = ', '.join(f'offsetof(struct {name}, {p}), sizeof(((struct {name} *)0)->{p})' for p in names)
    with tempfile.TemporaryDirectory() as d:
        Path(d, 'probe.c').write_text(f'#include "{header}"\nconst unsigned int probe[] = '
                                      f'{{ 0, sizeof(struct {name}), {body} }};\n')
        include = CHANNEL_H.parents[3] / 'include'
        Path(d, 'Kbuild').write_text(f'obj-m := probe.o\nccflags-y += -march=armv7-a -I{include} -I{include.parents[1] / "include"}\n')
        subprocess.run(['make', '-s', '-C', os.environ['KTREE'], f'M={d}', 'ARCH=arm',
                        f'CROSS_COMPILE={os.environ.get("CROSS_COMPILE", "arm-linux-gnueabihf-")}', 'probe.o'],
                       check=True, capture_output=True)
        with open(Path(d, 'probe.o'), 'rb') as f:
            elf = ELFFile(f)
            sym = elf.get_section_by_name('.symtab').get_symbol_by_name('probe')[0]
            data = elf.get_section(sym['st_shndx']).data()[sym['st_value']:sym['st_value'] + sym['st_size']]
    values = struct.unpack(f'<{len(data) // 4}I', data)
    return dict(zip(['size'] + names, zip(values[::2], values[1::2])))


def channel_at(ko, path):
    """The offset of a field of the module's channel."""
    return channel_layout(ko)[path][0]


def channel_size(ko):
    """The size of the module's channel."""
    return channel_layout(ko)['size'][1]


def channel_read(ko, ch, *paths):
    """The bytes of the named fields of the channel at ch, one after the other; the in/out mode record field by
    field."""
    layout = channel_layout(ko)
    return b''.join(attr_read(ko, ch + layout[p][0]) if p == 'inout' else ko.read(ch + layout[p][0], layout[p][1])
                    for p in paths)


def words(*values):
    return struct.pack(f'<{len(values)}I', *(v & 0xffffffff for v in values))


def check(actual, expected, what):
    if actual != expected:
        raise AssertionError(f'{what}: got {actual!r}, expected {expected!r}')


def register(address):
    return address >> 8, (address & 0xff) >> 1


def cus3a_bypass(ko):
    """The debug CUS3A bypass word: ours is its own variable, stock's the word at g_tIspMidHandler + 0x33c."""
    return ko.syms.get('isp_cus3a_bypass', ko.syms['g_tIspMidHandler'] + 0x33c)


def skip_flags(ko):
    """The debug switches word dbg sets and the parts obey: ours isp_skip_flags, stock's g_nIspSkipFuncFlag."""
    return ko.syms['isp_skip_flags'] if 'isp_skip_flags' in ko.syms else ko.syms['g_nIspSkipFuncFlag']


# The ISP's register writes the hardware acts on, kept in their order (hardware_view, cmdq_view). In every bank's
# reg 0 and in each DMA engine's control (E.00): the on bit [0] and the reset bit [15]; the external writer's run bit
# 130C.20[15] and its crop line 133E.10[10]; the whole of every write to a DMA engine's trigger (E.10), to the reset
# lines 1302.08 and 1302.09 and, queued, to the fence. A write acts through these bits only; its other bits, and
# every other register, act through the value they hold at the next acting write.
RIU_BANKS = range(0x1300, 0x1400)
DMA_ENGINES = [(bank, base) for bank in (0x1308, 0x130b, 0x1348, 0x1349) for base in (0, 0x20, 0x40, 0x60)]
DMA_ENGINES += [(0x130a, 0), (0x130a, 0x20)]
FLIP_BITS = {(bank, base): 0x8001 for bank, base in DMA_ENGINES} | {(0x130c, 0x20): 0x8000, (0x133e, 0x10): 0x400}
ALWAYS = {(bank, base + 0x10) for bank, base in DMA_ENGINES} | {(0x1302, 0x08), (0x1302, 0x09), register(FENCE)}


# MLOAD's table address (130D.03 / .04) is a place in its frame buffer, the module's own layout: the world reads each
# table there when the load runs ('mload-end'), so the views keep the tables loaded, not the addresses.
MLOAD_ADDRESS = {(0x130d, 3), (0x130d, 4)}


def acting_bits(bank, reg):
    if (bank, reg) in ALWAYS:
        return 0xffff
    return FLIP_BITS.get((bank, reg), 0x8001 if reg == 0 else 0)


def riu_banks(w):
    """The ISP banks' registers before a step: hardware_view's starting values."""
    return w.u.mem_read(riu_va(RIU_BANKS.start, 0), len(RIU_BANKS) << 9)


def hardware_view(before, events):
    """The step as the hardware sees it: the acting writes and every other event in their order, each acting write
    as the acting bits it leaves; between two of them, the registers the writes changed, with the values they left,
    whatever the order and the number of the writes; MLOAD's table address is not kept (MLOAD_ADDRESS). VIF's channel banks are VIF's: reading a channel's settings opens
    its indirect window, a write that our VIF makes and the stand-in does not."""
    result, changed, start, value = [], {}, {}, {}

    def close():
        if changed:
            result.append(('state', sorted(changed.items())))
        changed.clear()
        start.clear()

    for event in events:
        if event[0] != 'riu':
            close()
            result.append(event)
            continue
        _, bank, reg, byte, size, data = event
        if bank in VIF_CHANNEL_BANKS or (bank, reg) in MLOAD_ADDRESS:
            continue
        key = (bank, reg)
        if key not in value:
            at = ((bank - RIU_BANKS.start) << 9) + (reg << 2)
            value[key] = struct.unpack_from('<H', before, at)[0] if bank in RIU_BANKS else 0
        old = value[key]
        mask = ((1 << (size * 8)) - 1) << (byte * 8) & 0xffff
        new = value[key] = (old & ~mask) | (data << (byte * 8) & mask)
        bits = acting_bits(bank, reg)
        if bits == 0xffff or (old ^ new) & bits:
            close()
            result.append(('act', bank, reg, new & bits))
            if bits == 0xffff:
                continue
        start.setdefault(key, old)
        changed[key] = new
        if new == start[key]:
            del changed[key], start[key]
    close()
    return result


def cmdq_view(commands):
    """A CMDQ command stream as the hardware runs it: every command but a write, and the acting bits of every write
    that covers some, in their order (what a queued write flips is not known when it is queued); between two of
    them, each register's other bits as one masked write: the bits written and the values they left, whatever the
    order and the number of the writes."""
    result, merged = [], {}

    def close():
        result.extend(('write', bank, reg, value, mask) for (bank, reg), (value, mask) in sorted(merged.items()))
        merged.clear()

    for command in commands:
        if command[0] != 'write':
            close()
            result.append(tuple(command))
            continue
        _, address, data, mask = command
        bank, reg = register(address)
        if (bank, reg) in MLOAD_ADDRESS:
            continue
        bits = acting_bits(bank, reg) & mask
        if bits:
            close()
            result.append(('write', bank, reg, data & bits, bits))
            mask &= ~bits
        if mask:
            value, had = merged.get((bank, reg), (0, 0))
            merged[(bank, reg)] = (value & ~mask | data & mask, had | mask)
    close()
    return result

class StockPanic(RuntimeError):
    pass


class CommandQueue(Executor):
    """A stand-in of the CMDQ block's service table: its calls become commands the engine's executor runs at the
    kick (cmdq_engine). Only the frame clock releases a wait."""

    def __init__(self, world, mutation=None):
        super().__init__(world, world.engines.command_write, world.engines.read)
        self.mutation = mutation
        self.commands = []

    def entry(self, offset):
        def invoke(m, a):
            addr, value, mask = a[1:]
            if offset == 0x0c:
                return 0x4000 - len(self.commands)
            if offset == 0x18:
                self.add(('write', addr, value & 0xffff, mask & 0xffff))
            elif offset in (0x1c, 0x28):
                for off in range(0, (value & 0xffff) * 8, 8):
                    reg, val, msk = struct.unpack('<IHH', m.read(addr + off, 8))
                    self.add(('write', reg, val, msk if offset == 0x1c else 0xffff))
            elif offset == 0x24:
                self.add(('write', addr, value & 0xffff, 0xffff))
            elif offset in (0x2c, 0x5c):
                self.add(('poll', addr, value & 0xffff, mask & 0xffff, m.stack_arg(0) & 0xff))
            elif offset == 0x30:
                self.add(('wait', addr))
            elif offset in (0x34, 0x38):
                self.world.rec('cmdq-discard', offset, len(self.pending))
                self.commands.clear()       # abort: the write pointer back to the last kick (§2.3)
                if offset == 0x38:          # reset: the engine's too
                    self.pending.clear()
            elif offset == 0x40:
                self.world.rec('cmdq-kick', len(self.commands))
                self.pending.extend(self.commands)
                self.commands.clear()
                self.run()
            elif offset == 0x48:
                m.write(addr, bytes([not self.pending]))
            elif offset == 0x54:
                self.add(('delay', addr))
            elif offset == 0x58:
                return len(self.commands)
            else:
                check(offset, 0x44, 'CMDQ service slot')
                self.world.rec('cmdq-clear-trigger')
            return 0
        return invoke

    def add(self, command):
        # The mutation runs prove the checks see a stand-in that loses the wait or the fence write.
        if (self.mutation, command[:2]) in (('wait', ('wait', VSYNC)), ('fence', ('write', FENCE))):
            self.world.rec('cmdq-dropped', *command)
            return
        self.commands.append(command)
        self.world.rec('cmdq-command', *command)


class IspWorld(MhalEmu):
    def __init__(self, ko, iq, *, mutation=None, block_cmdq=False):
        self.events = []
        self.boundary_calls = None
        self.threads = {}
        self.files = {}
        self.iq = iq
        self.dma = {}
        self.next_miu = 0x01000000
        self.fail_memory = None
        self._fail_sensor = None
        self.sram = {}
        self.loads = []
        self.transfer = []
        self.used_ids = set()
        self.cmdq_pool = 0, 0, 0
        self.sensor_us, self.sensor_gain = 333, 1024
        self._sensor_controls = (1, 1)
        self.vif_channel = 4 * VIF_GROUP
        self._vif_count = VIF_COUNT
        self.sensor = None      # our SNR's handle of the registered sensor
        self.sensor_calls = {}
        self.below = set(), set()   # VIF's own devices and sysfs files, registered by its setup
        self.watched = []       # (sp, lr, name, irq, args) of the block calls in flight, the outer one first
        self.in_worker = False
        self.platform = {}
        self.clock_parents = {}
        self.return_hooks = {}
        self.irq_imports = set()
        handlers = {
            'CamOsGetTimeOfDay': self._time,
            'CamOsGetMonotonicTime': self._time,
            'CamOsThreadCreate': self._thread_create,
            'CamOsTsemTimedDown': self._worker_wait,
            'CamOsThreadShouldStop': lambda m, a: not self.in_worker,
            'kthread_should_stop': self._should_stop,
            'sscanf': self._scan,
            'CamOsThreadSchedule': lambda m, a: 0,
            'CamOsPanic': self._panic,
            'CamOsIrqSetAffinityHint': lambda m, a: 0,
            'irq_set_affinity_hint': lambda m, a: 0,
            'cdev_init': lambda m, a: (m.write(a[0] + 0x28, words(a[1])), 0)[1],
            'CamOsMathDivU64': self._divide(False),
            'CamOsMathDivS64': self._divide(True),
            'div64_s64': self._divide(True, remainder=False),
            'div64_u64': self._divide(False, remainder=False),
            'sort': self._sort,
            'CamOsDramInfo': self._dram,
            'CamClkGetParentByIndex': self._clock_parent,
            'clk_hw_get_parent_by_index': self._clock_parent,
            '__clk_get_hw': lambda m, a: a[0],
            'CamOsChipId': lambda m, a: 0,
            # the chip's revision, as its operation and our 7.3 border read it: register 001E.67 bits 15:8, plus one
            'CamOsChipRevision': lambda m, a: (self.riu_rd16(0x1E, 0x67) >> 8) + 1,
            'CamOsDirectMemAlloc': self._direct_alloc,
            'CamOsDirectMemRelease': self._direct_free,
            'CamOsDirectMemMiuToPhys': lambda m, a: (a[0] + 0x20000000, a[1]),
            'CamOsDirectMemPhysToMiu': lambda m, a: (a[0] - 0x20000000, a[1]),
            'CamOsMemPhysToMiu': self._phys_to_miu,
            'CamOsMemMiuToPhys': self._miu_to_phys,
            'CamOsDirectMemPhysToVirt': self._phys_to_virt,
            'CamOsDirectMemFlush': lambda m, a: 0,
            'filp_open': self._file_open,
            'filp_close': self._file_close,
            'vfs_read': self._file_read,
            'arm_copy_from_user': self._memcpy_user,
            'arm_copy_to_user': self._memcpy_user,
            '_copy_from_user': self._memcpy_user,
            '_copy_to_user': self._memcpy_user,
            'sysfs_create_link': lambda m, a: 0,
            'CamSysfsCreateLink': lambda m, a: 0,
            'CamSysfsRemoveLink': lambda m, a: 0,
            'sysfs_remove_link': lambda m, a: 0,
            '__init_waitqueue_head': lambda m, a: 0,
            '__wake_up': self._wake,
            '_set_bit': self._set_bit,
            'Chip_Get_Package_Type': lambda m, a: 0,
        }
        super().__init__(ko, extra_handlers=handlers)
        own_names(self.ko)
        self.engines = Engines(self)
        self.cmdq = CommandQueue(self, mutation)
        self.mi_cmdq = CommandQueue(self)
        self.real = {block for block, symbol in OWN_BLOCK.items() if symbol in self.ko.syms}
        for address in range(STACK, STACK + STACK_SZ, 0x2000):
            self.ko.write(address + 8, words(0xbfffffff))
        self.mem = self.ko.alloc(words(*(self.callback('mi_' + name, self._memory(name))
                                          for name in ('alloc', 'free', 'map', 'unmap', 'flush'))))
        self.block_cmdq = block_cmdq or 'CMDQ' in self.real     # the module's CMDQ on the engines, no stand-in
        if self.block_cmdq:
            self._cmdq_setup()
        else:
            self.service = self.command_table('isp', self.cmdq)
            self.mi_service = self.command_table('mi', self.mi_cmdq)
            self.index_service = self.ko.alloc(bytes(0x98))
        for name, args, reply in (
            ('MHAL_CMDQ_GetFreeId', 0, self._cmdq_id),
            ('MHAL_CMDQ_GetSysCmdqService', 3, self._service),
            ('MHAL_CMDQ_GetSysCmdqServiceBufferDirectMode', 2, lambda m, a: self.index_service),
            ('MHAL_CMDQ_HostControlSlave', 5, self._cmdq_slave),
            ('MHAL_CMDQ_HostAddWaitSlaveIdle', 2, self._cmdq_slave_idle),
            ('MHAL_CMDQ_ReleaseSysCmdqService', 1, lambda m, a: 0),
            ('MHAL_CMDQ_ReleaseSysCmdqServiceBufferDirectMode', 1, lambda m, a: 0),
            ('MHAL_CMDQ_ReleaseId', 1, lambda m, a: self.used_ids.discard(a[0]) or 0),
            ('DrvSensorExist', 1, self._sensor_query('DrvSensorExist', lambda m, a: 0 if a[0] == 0 else -1)),
            ('DrvSensorGetPlaneInfoByChn', 2, self._sensor_query('DrvSensorGetPlaneInfoByChn', self._plane)),
            ('DrvSensorGetShutterInfo', 2, self._sensor_query('DrvSensorGetShutterInfo', self._shutter)),
            ('DrvSensorGetAEMinMaxGain', 3, self._sensor_query('DrvSensorGetAEMinMaxGain', self._gain_range)),
            ('DrvSensorTryShutter', 2, lambda m, a: a[1]),
            ('DrvSensorTryGain', 2, lambda m, a: a[1]),
            ('DrvSensorSetUs', 2, self._set_us),
            ('DrvSensorSetGain', 2, self._set_gain),
            ('DrvSensorGetFPS', 2, self._fps),
            ('DrvSensorSetFPS', 2, lambda m, a: 0),
            ('DrvSensorGetPlaneMode', 2, self._sensor_mode),
            ('DrvSensorAeNotify', 2, lambda m, a: 0),
            ('DrvVif_GetSensorInputFmt', 1, lambda m, a: 1),
            ('DrvVif_GetWdmaInputFmt', 1, lambda m, a: 1),
            ('DrvVif_SNRPad2GroupID', 3, self._vif_group),
            ('DrvVif_Group2DevID', 2, lambda m, a: (m.write(a[1], bytes((4 * a[0],))), 0)[1]),
            ('DrvVif_Dev2GroupID', 2, lambda m, a: (m.write(a[1], bytes((a[0] // 4,))), 0)[1]),
            ('DrvVif_ChnID2DevID', 1, lambda m, a: a[0]),
            ('DrvVif_GetDev2SNRPadID', 4, self._vif_pad),
            ('DrvVif_GetVifChnByPipe', 2, self._vif_ch_word),
            ('DrvVif_Dev2ChnID', 2, self._vif_ch_byte),
            ('DrvVif_GetSensorFrmCnt64', 1, lambda m, a: (self.vif_count & 0xffffffff, self.vif_count >> 32)),
        ):
            if name.startswith('MHAL_CMDQ_') and self.block_cmdq:
                continue
            if name.startswith('DrvSensor') and 'SNR' in self.real or name.startswith('DrvVif_') and 'VIF' in self.real:
                self.watch(name, args)
            else:
                self.replace(name, args, reply)
        for name, argc in (('ISRCB_Proc', 1), ('ISRCB_RegisterCallback', 3),
                           ('ISRCB_UnRegisterCallback', 1), ('DrvVifWdmaDoneCb', 1),
                           ('DrvVif_DoVifFifoFullEventCb', 1), ('DrvIspScl_Isr', 1), ('SensorFrameDoneISR', 2),
                           ('FrameStartProc', 2), ('FrameDoneProc', 2), ('SensorFrameDoneProc', 3),
                           ('IspMloadCombieSet', 4), ('DrvIspScl_YuvPipe_Settle', 4),
                           ('DrvIspScl_Yuv2B_Settle', 4), ('DrvIspScl_Yuv2B_H_DN', 4),
                           ('IspMLoadNextFrame', 1), ('IspMLoadFreeFrame', 2),
                           ('CameraCmdqBufModeRegW', 3), ('CameraCmdqBufModeRegWM', 4), ('DoIq', 3), ('DoIqPerFrame', 3),
                           ('AeInit', 3), ('AeInitParamConversion', 2), ('DoAe', 3),
                           ('AwbInit', 3), ('DoAwb', 3), ('hal_IQ_Set_INIT', 1), ('hal_IQ_Set_ALL', 4),
                           ('hal_IQ_API20_InitParameters', 2), ('Cfg_InitDbgBuf', 3)):
            self.observe(name, argc)
        self.on_mmio_write_range(riu_va(0x1302, 0), riu_va(0x1350, 0), self._riu_write)
        self.on_mmio_read(riu_va(MLOAD, 9), lambda *args: self.riu_wr16(MLOAD, 9, 0))
        self.u.hook_add(UC_HOOK_CODE, self._irq_import, begin=self.ko.stubs, end=self.ko.stubs + STUBS_SZ - 1)
        if 'VIF' in self.real:
            self._vif_setup()
        if 'SNR' in self.real:
            self.sensor_init = self.callback('sensor_init', self._sensor_init)
            self.call('DrvRegisterSensorDriver', (0, self.sensor_init))

    # ---- the world below our SNR and VIF ----

    @property
    def fail_sensor(self):
        """A sensor query that fails: no sensor, or a sensor that cannot answer."""
        return self._fail_sensor

    @fail_sensor.setter
    def fail_sensor(self, name):
        old, self._fail_sensor = self._fail_sensor, name
        if 'SNR' not in self.real:
            return
        if old == 'DrvSensorExist':
            self.call('DrvRegisterSensorDriver', (0, self.sensor_init))
        if name == 'DrvSensorExist':
            self.call('DrvSensorRelease', (0,))
        else:   # a sensor that cannot give its plane: no shutter read, which SNR reports
            shutter = 0 if name == 'DrvSensorGetPlaneInfoByChn' else self.sensor_calls['get_shutter']
            self.ko.write(self.sensor + SENSOR_CALLS['get_shutter'], words(shutter))

    @property
    def sensor_controls(self):
        """The sensor's gain and shutter controls: (1, 1) linear, (2, 2) HDR."""
        return self._sensor_controls

    @sensor_controls.setter
    def sensor_controls(self, controls):
        self._sensor_controls = controls
        if self.sensor:
            self.ko.write(self.sensor + 0x50, words(*controls))

    @property
    def vif_count(self):
        return self._vif_count

    @vif_count.setter
    def vif_count(self, count):
        """VIF's count of the sensor's frames; ours keeps it per channel, as its frame-start event left it."""
        self._vif_count = count
        if 'VIF' in self.real:
            self.ko.write(self.ko.syms['sensor_count'] + 8 * self.vif_channel, struct.pack('<Q', count))

    def _sensor_init(self, m, a):
        """The sensor driver's init: gc8613's handle in the one mode the world runs."""
        self.sensor = s = a[0]
        m.write(s + 4, b'gc8613'.ljust(32, b'\0'))
        m.write(s + 0x48, words(2, 2, *self._sensor_controls))     # gain and shutter delays, controls
        m.write(s + 0x78, words(1, 1))                              # MIPI, precision 1; Bayer 0, no RGB-IR
        m.write(s + 0x90, words(1, 0, 3840, 2160, 30, 5, 0, 0, 3840, 2160))
        replies = {
            'ae_notify': lambda m, a: 0,
            'get_shutter': lambda m, a: m.write(a[1], words(self.sensor_us)),
            'set_shutter': lambda m, a: self._set_us(m, a),
            'get_gain': lambda m, a: m.write(a[1], words(self.sensor_gain)),
            'set_gain': lambda m, a: self._set_gain(m, a),
            'get_gain_range': self._sensor_query('DrvSensorGetAEMinMaxGain', self._gain_range),
            'get_fps': lambda m, a: 30,
            'set_fps': lambda m, a: 0,
            'get_shutter_info': self._sensor_query('DrvSensorGetShutterInfo', self._shutter),
        }
        if not self.sensor_calls:
            self.sensor_calls = {name: self.callback('sensor_' + name, replies[name]) for name in SENSOR_CALLS}
        for name, offset in SENSOR_CALLS.items():
            m.write(s + offset, words(self.sensor_calls[name]))
        return 0

    def _vif_setup(self):
        """VIF as the kernel and mi_vif leave it: probed, pad 0 on VIF_GROUP, pipe 0 from its channel, the channel's
        input Bayer. MHal_VIF_Init stays out: it resets every pipe's route register, which the ISP's init writes too,
        and the tests compare what the ISP changed."""
        check(s32(self.call('DrvVif_Init')), 0, 'DrvVif_Init')
        self.vif_route()
        self.below = set(self.misc_devs), set(self.dev_files)

    def cmdq_kernel(self):
        """What a CMDQ block asks of the kernel beyond the world (mhal_cmdq_compare.py's environment): its caches,
        flushes and /proc files."""
        caches = {}

        def cache_create(m, a):                     # (cache, name, element size, ...): the cache is the caller's
            caches[a[0]] = a[2]
            m.write(a[0], words(a[0]))
            return 0
        self.ko.h.update({
            'CamOsMemCacheCreate': cache_create,
            'CamOsMemCacheAlloc': lambda m, a: m.alloc(bytes(caches[m.u32(a[0])])),
            'CamOsMemCacheFree': lambda m, a: 0,
            'CamOsMemCacheDestroy': lambda m, a: 0,
            'Chip_Flush_MIU_Pipe': lambda m, a: 0,
            'CamOsMiuPipeFlush': lambda m, a: 0,
            'CamOsMemFlush': lambda m, a: 0,
            'dump_stack': lambda m, a: 0,
            'do_gettimeofday': lambda m, a: m.write(a[0], words(*divmod(self.now_us, 1000000))),
            'proc_mkdir': lambda m, a: m.alloc(bytes(0x40)),
            'proc_create_data': lambda m, a: m.alloc(bytes(0x40)),
            'remove_proc_entry': lambda m, a: 0,
            'proc_remove': lambda m, a: 0,
        })

    def _cmdq_setup(self):
        """Our CMDQ on the engines: mi_sys hands it its pool before any user, then takes a service of its own (the
        queue the ISP's frame mode writes into); the ISP's own is the one it takes at its init."""
        self.cmdq_kernel()
        va = self.ko.alloc(bytes(CMDQ_POOL[1]))
        self.cmdq_pool = CMDQ_POOL[0], va, CMDQ_POOL[1]
        info = self.ko.alloc(struct.pack('<4B5I', 0, 0, 0, 0, CMDQ_POOL[0], va, CMDQ_POOL[1], 16, 0))
        check(s32(self.call('MHAL_CMDQ_InitCmdqMmapInfo', [info])), 0, 'CMDQ pool')
        engine = s32(self.call('MHAL_CMDQ_GetFreeId'))
        request = self.ko.alloc(struct.pack('<IH2x', 0x10000, 0x20))
        self.mi_service = self.call('MHAL_CMDQ_GetSysCmdqService', [engine, request, 0])
        check(bool(self.mi_service), True, "mi_sys's CMDQ service")
        self.mi_cmdq = self.engines.queues[engine]
        self.service = self.index_service = None

        def taken(u, address, size, _):
            self.cmdq = self.engines.queues[u.reg_read(UC_ARM_REG_R0)]
        start = self.ko.syms['MHAL_CMDQ_GetSysCmdqService'] & ~1
        self.u.hook_add(UC_HOOK_CODE, taken, begin=start, end=start)
        # The calls the stand-in records that leave nothing in the ring: abort, reset, clear the trigger bus.
        for offset in (0x34, 0x38, 0x44):
            def called(u, address, size, _, offset=offset):
                queue = self.mi_cmdq if u.reg_read(UC_ARM_REG_R0) == self.mi_service else self.cmdq
                if offset == 0x44:
                    self.rec('cmdq-clear-trigger')
                else:
                    ours = [c for c in queue.pending if c[0] == 'wait' or engine_of(c[1]) is None]  # not CMDQ's own
                    self.rec('cmdq-discard', offset, len(ours))
            start = self.ko.u32(self.mi_service + offset) & ~1
            self.u.hook_add(UC_HOOK_CODE, called, begin=start, end=start)

    def drop_mi(self):
        """Nothing left in mi_sys's queue from an earlier case."""
        if isinstance(self.mi_cmdq, CommandQueue):
            self.mi_cmdq.commands.clear()
        self.mi_cmdq.pending.clear()

    def kick_mi(self):
        """mi_sys kicks its queue: the commands the ISP's frame mode put in it."""
        if isinstance(self.mi_cmdq, CommandQueue):
            return self.mi_cmdq.entry(0x40)(self.ko, [self.mi_service, 0, 0, 0])
        return s32(self.call(self.ko.u32(self.mi_service + 0x40), [self.mi_service]))

    def mi_kicked(self):
        """Kick mi_sys's queue; the commands the kick handed over, as the hardware runs them."""
        queue = self.mi_cmdq
        before = len(queue.applied) + len(queue.pending)
        self.kick_mi()
        handed = (list(queue.applied) + list(queue.pending))[before:]
        return cmdq_view([c for c in handed if c[0] == 'wait' or engine_of(c[1]) is None])   # not CMDQ's own

    def vif_route(self):
        """The sensor's route through our VIF: pad 0 on VIF_GROUP, pipe 0 from its channel, the channel's input Bayer;
        again after a scenario sets VIF up its own way."""
        mux = lambda pad: self.ko.alloc(bytes((pad,)) + bytes(3) + bytes((0 if pad == 0 else 0xff,)) * 4)  # noqa
        for step in (*(('MHal_VIF_SetVIFDev2SensorPadMux', (g, mux(0 if g == VIF_GROUP else 0xff)))
                       for g in range(4)),
                     ('MHal_VIF_PipeSetConfig', (self.vif_channel, VIF_PIPE, self.ko.alloc(words(1, 0))))):
            check(s32(self.call(*step)), 0, step[0])
        bank = 0x1304 + self.vif_channel // 4
        self.riu_wr16(bank, 6, self.riu_rd16(bank, 6) | 1 << 12)
        self.vif_count = self._vif_count

    def watch(self, name, argc):
        """The ISP's call into our block, recorded as the stand-in's boundary is: name, args and result. A call the
        block makes inside another is the block's own."""
        address = self.ko.syms[name] & ~1
        returns = set()

        def entry(u, addr, size, _):
            args = [u.reg_read(r) for r in ARGS[:min(argc, 4)]]
            args += [self.ko.u32(u.reg_read(UC_ARM_REG_SP) + 4 * i) for i in range(argc - len(args))]
            lr = u.reg_read(UC_ARM_REG_LR) & ~1
            self.watched.append((u.reg_read(UC_ARM_REG_SP), lr, name, bool(self.irq_depth), args))
            if lr not in returns:
                returns.add(lr)
                u.hook_add(UC_HOOK_CODE, back, begin=lr, end=lr)

        def back(u, addr, size, _):
            if self.watched and self.watched[-1][:2] == (u.reg_read(UC_ARM_REG_SP), addr):
                _, _, called, irq, args = self.watched.pop()
                if not self.watched:
                    result = u.reg_read(UC_ARM_REG_R0)
                    if called == 'DrvVif_GetSensorFrmCnt64':
                        result = (result, u.reg_read(UC_ARM_REG_R1))
                    self.rec('boundary', called, irq, args, s32(result) if isinstance(result, int) else result)
        self.u.hook_add(UC_HOOK_CODE, entry, begin=address, end=address)

    def _irq_import(self, u, address, insn_size, _):
        if self.irq_depth and address in self.ko.imports:
            self.irq_imports.add(self.ko.imports[address])

    def check_irq_imports(self):
        self.rec('irq-imports', sorted(self.irq_imports))
        allowed = {'CamOsAtomicRead', 'CamOsAtomicIncReturn', 'CamOsAtomicDecReturn',
                   'CamOsSpinLockIrqSave', 'CamOsSpinUnlockIrqRestore', 'CamOsTsemUp',
                   '_raw_spin_lock_irqsave', '_raw_spin_unlock_irqrestore',
                   'CamOsGetMonotonicTime', 'CamOsGetTimeOfDay', 'CamOsPrintf', 'printk',
                   'CamOsChipRevision',
                   'memcpy', 'memset', '__aeabi_uidiv', '__aeabi_uldivmod', 'CamOsMathDivU64',
                   # ours: the kernel's own calls in CamOs's place (4.9 and 7.3 names)
                   'up', 'getnstimeofday64', 'ktime_get_real_ts64', 'ktime_get_raw', 'getrawmonotonic64',
                   'ktime_get_raw_ts64', '_printk', 'div64_u64', 'div64_u64_rem', '__do_div64'}
        check(self.irq_imports - allowed, set(), 'unclassified import from hard IRQ')
        check(self.irq_sleeps, [], 'sleeping import from hard IRQ')

    def _set_bit(self, m, a):
        bit, base = a[:2]
        addr = base + 4 * (bit // 32)
        m.write(addr, words(m.u32(addr) | 1 << (bit % 32)))
        return 0

    def _cdev_add(self, m, a):
        ptr, devt, count = a[:3]
        self.cdevs[devt] = (ptr, m.u32(ptr + 0x28), count)
        return 0

    def callback(self, name, handler):
        self.ko.h[name] = handler
        return self.ko.add_stub(name)

    def rec(self, kind, *args):
        self.events.append([kind, *args])

    def step(self, name, fn, args=(), *, expected=None, output=None):
        start, logs = len(self.events), len(self.logs)
        try:
            result = self.call(fn, args, limit=35_000_000) if isinstance(fn, (str, int)) else fn(*args)
            if expected is not None:
                check(result, expected, name)
            if output is not None:
                result = [result, output()]
        except Exception as exc:
            raise RuntimeError(f'{name}: {exc}') from exc
        return {'step': name, 'ret': result, 'events': self.events[start:], 'prints': self.logs[logs:]}

    def observe(self, name, argc):
        address = self.ko.syms.get(name, 0) & ~1
        if not address:
            return

        def entry(u, addr, size, _):
            args = [u.reg_read(r) for r in ARGS[:argc]]
            self.rec('entry', name, bool(self.irq_depth), args)
            if name in ('DoIq', 'DoIqPerFrame'):
                self.on_return(u, name, args[2], None)
            elif name == 'hal_IQ_API20_InitParameters':
                self.on_return(u, name, args[1], 0x1c864)
            elif name in ('DoAe', 'DoAwb'):
                self.on_return(u, name, args[2], 0x90 if name == 'DoAe' else 0x44)
        self.u.hook_add(UC_HOOK_CODE, entry, begin=address, end=address)

    def on_return(self, u, name, ptr, size):
        caller = u.reg_read(UC_ARM_REG_LR) & ~1
        if caller not in self.return_hooks:
            self.return_hooks[caller] = []

            def snapshot(uc, addr, insn_size, _):
                if self.return_hooks[addr]:
                    label, start, length = self.return_hooks[addr].pop()
                    # The shadow DoIq wrote, field by field.
                    data = b''.join(shadow_read(self.ko, start)) if length is None else self.ko.read(start, length)
                    self.rec('snapshot', label, start, data.hex())

            u.hook_add(UC_HOOK_CODE, snapshot, begin=caller, end=caller)
        self.return_hooks[caller].append((name, ptr, size))

    def replace(self, name, argc, handler):
        def boundary(m, a):
            args = a[:argc] + [m.stack_arg(i) for i in range(argc - len(a))]
            if self.boundary_calls is not None:
                expected = self.boundary_calls.popleft() if self.boundary_calls else None
                check((name, args), expected, 'boundary call')
            result = handler(m, args)
            self.rec('boundary', name, bool(self.irq_depth), args, result)
            return result

        self.ko.h[name] = boundary
        address = self.ko.syms.get(name, 0) & ~1
        if not address:
            return

        def entry(u, addr, size, _):
            result = boundary(self.ko, [u.reg_read(r) for r in ARGS])
            if isinstance(result, tuple):
                u.reg_write(UC_ARM_REG_R0, result[0] & 0xffffffff)
                u.reg_write(UC_ARM_REG_R1, result[1] & 0xffffffff)
            elif result is not None:
                u.reg_write(UC_ARM_REG_R0, result & 0xffffffff)
            u.reg_write(UC_ARM_REG_PC, u.reg_read(UC_ARM_REG_LR))
        self.u.hook_add(UC_HOOK_CODE, entry, begin=address, end=address)

    def expect_boundary(self, calls):
        self.boundary_calls = deque(calls)

    def check_boundary(self):
        check(list(self.boundary_calls), [], 'unconsumed boundary calls')
        self.boundary_calls = None

    def command_table(self, name, queue):
        table = [0] * (0x98 // 4)
        for off in (0x0c, 0x18, 0x1c, 0x24, 0x28, 0x2c, 0x30, 0x34, 0x38, 0x40, 0x44,
                    0x48, 0x54, 0x58, 0x5c):
            table[off // 4] = self.callback(f'{name}_cmdq_{off:02x}', queue.entry(off))
        return self.ko.alloc(words(*table))

    def _cmdq_id(self, m, a):
        id_ = min(set(range(len(BANKS))) - self.used_ids)     # the lowest free engine, as the block gives it
        self.used_ids.add(id_)
        return id_

    def _cmdq_slave(self, m, a):
        """HostControlSlave as the CMDQ block does it: nulls pad the slave's buffer to whole 16 bytes, then the
        host's queue programs the slave engine (start, end, soft reset) and starts it."""
        host, va, pa, count, id_ = a
        check(host, self.mi_service, 'index mode caller queue')
        check(self.dma[pa - 0x20000000]['va'], va, 'index mode slave DMA')
        pad = 1 if count & 1 else 2
        m.write(va + 8 * count, words(0xffff, 0) * pad)
        miu, bank = pa - 0x20000000, BANKS[id_] << 8
        start, end = miu >> 4, (miu + 8 * (count + pad)) >> 4
        for reg, value, mask in ((4, start & 0xffff, 0xffff), (5, start >> 16, 0xffff), (6, end & 0xffff, 0xffff),
                                 (7, end >> 16, 0xffff), (0x31, 0, 1), (0x31, 1, 1), (3, 2, 2)):
            self.mi_cmdq.add(('write', bank | reg << 1, value, mask))
        return 0

    def _cmdq_slave_idle(self, m, a):
        check(a[0], self.mi_service, 'index mode idle caller queue')
        self.mi_cmdq.add(('poll', BANKS[a[1]] << 8 | 0x45 << 1, IDLE, IDLE, 1))
        return 0

    def _service(self, m, a):
        check(a[2], 0, 'ISP service mode')
        check(m.u32(a[1]), 0x20000, 'ISP service buffer size')
        check(struct.unpack('<H', m.read(a[1] + 4, 2))[0], 0x20, 'ISP service alignment')
        return self.service

    def _clock_parent(self, m, a):
        parent = a[1]
        if parent not in self.clock_parents:
            rates = (480000000, 432000000, 384000000, 320000000,
                     240000000, 216000000, 172800000, 72000000)
            ptr = self._alloc_clk(f'CLK_isp parent {parent}')
            self._clks[ptr]['rate'] = rates[parent]
            self.clock_parents[parent] = m.alloc(words(0, ptr))
        return self.clock_parents[parent]

    def _divide(self, signed, *, remainder=True):
        def divide(m, a):
            high = s32 if signed else lambda word: word
            n = a[0] | high(a[1]) << 32
            d = a[2] | high(a[3]) << 32
            q = abs(n) // abs(d)
            if (n < 0) != (d < 0):
                q = -q
            if remainder and (out := m.stack_arg(0)):
                m.write(out, words(n - d * q, (n - d * q) >> 32))
            return q & 0xffffffff, q >> 32
        return divide

    def _sort(self, m, a):
        addr, count, size, compare = a
        check((size, compare, m.stack_arg(0)), (4, m.syms['compare'], 0), 'AE sort arguments')
        values = sorted(struct.unpack(f'<{count}i', m.read(addr, 4 * count)))
        m.write(addr, struct.pack(f'<{count}i', *values))
        self.rec('sort', count)
        return 0

    def _dram(self, m, a):
        m.write(a[0], struct.pack('<IHH', 128, 16, 0))
        return 0

    def _panic(self, m, a):
        raise StockPanic(m.cstr(a[0]).decode('latin1'))

    def _time(self, m, a):
        sec, usec = divmod(self.now_us, 1000000)
        m.write(a[0], words(sec, usec * 1000))
        return 0

    def _thread_create(self, m, a):
        name = m.cstr(m.u32(a[1] + 8)).decode()
        self.threads[name] = a[2], a[3]
        return super()._thread_create(m, a)

    def _should_stop(self, m, a):
        """Ours asks at the top of each pass, the vendor (CamOsThreadShouldStop) at its end: a worker run here makes
        one pass in both."""
        if not self.in_worker or self._pass_started:
            return 1
        self._pass_started = True
        return 0

    def _worker_wait(self, m, a):
        if self.in_worker and not self.sems.get(a[0], 0):
            # A blocked worker yields to the clock at the top of its dispatch loop.
            self.u.reg_write(UC_ARM_REG_PC, RET | 1)
            return None
        return self._tsem_timed_down(m, a)

    def _scan(self, m, a):
        """C sscanf for %s, %d and %*s: stops at the first number that does not parse."""
        text, fmt = (m.cstr(p).decode() for p in a[:2])
        fields = re.findall(r'%(\*?)\d*([sd])', fmt)
        check(len(fields), fmt.count('%'), 'ISP debug scanf format')
        stored = 0
        for token, (skip, spec) in zip(text.split(), fields):
            if spec == 'd':
                number = re.match(r'[+-]?\d+', token)
                if not number:
                    break
                value = words(int(number.group(), 10))
            else:
                value = token.encode() + b'\0'
            if skip:
                continue
            m.write(a[stored + 2] if stored < 2 else m.stack_arg(stored - 2), value)
            stored += 1
        return stored

    def _wake(self, m, a):
        self.rec('wake', a[0], bool(self.irq_depth))
        return 0

    def _memcpy_user(self, m, a):
        self._memcpy(m, a)
        return 0

    def _file_open(self, m, a):
        path = m.cstr(a[0]).decode()
        self.rec('file-open', path)
        if self.iq is None or path != '/config/iqfile/iqfile0.bin':
            return -2
        file = m.alloc(bytes(256))
        self.files[file] = path
        return file

    def _file_read(self, m, a):
        file, buf, size, pos = a
        path = self.files[file]
        off, = struct.unpack('<Q', m.read(pos, 8))
        data = self.iq[off:off + size]
        m.write(buf, data)
        m.write(pos, struct.pack('<Q', off + len(data)))
        self.rec('file-read', path, size, off, len(data))
        return len(data)

    def _file_close(self, m, a):
        self.rec('file-close', self.files.pop(a[0]))
        return 0

    def _alloc_dma(self, owner, name, size, *, direct=False):
        miu = self.next_miu
        self.next_miu = (miu + size + 0xfff) & ~0xfff
        # MLOAD's supplied allocator uses MIU, with its fallback using a CPU physical address.
        address = miu + 0x20000000 if direct else miu
        va = self.ko.alloc(bytes(size), align=64)
        self.dma[address] = {'owner': owner, 'name': name, 'size': size, 'miu': miu, 'va': va,
                             'mapped': direct, 'direct': direct}
        self.rec('alloc', owner, name, size, address)
        return address, va, miu

    def _free_dma(self, owner, address):
        block = self.dma[address]
        check(owner, block['owner'], 'DMA owner')
        check(block['mapped'], block['direct'], 'DMA mapped at free')
        self.rec('free', owner, block['name'], block['size'], address)
        del self.dma[address]
        return 0

    def _memory(self, name):
        def invoke(m, a):
            if name == 'alloc':
                owner, tag, size, out = a
                tag = m.cstr(tag).decode()
                if self.fail_memory == (tag, 'alloc'):
                    self.rec('alloc-failure', owner, tag, size)
                    return -1
                address, _, _ = self._alloc_dma(owner, tag, size)
                m.write(out, struct.pack('<Q', address))
            elif name == 'free':
                return self._free_dma(a[0], a[2] | a[3] << 32)
            elif name == 'map':
                low, high, size, cache = a
                addr = low | high << 32
                block = self.dma[addr]
                check(block['size'], size, 'map size')
                check(block['mapped'], False, 'duplicate DMA map')
                if self.fail_memory == (block['name'], 'map'):
                    self.rec('map-failure', addr, size, cache)
                    return 0
                block['mapped'] = True
                self.rec('map', addr, size, cache)
                return block['va']
            else:
                block = next(b for b in self.dma.values() if b['va'] <= a[0] < b['va'] + b['size'])
                check(block['mapped'], True, name)
                if name == 'unmap':
                    block['mapped'] = False
                    self.rec('unmap', block['miu'])
                else:
                    check(a[0] + a[1] <= block['va'] + block['size'], True, 'flush range')
                    self.rec('flush', block['miu'], a[0] - block['va'], a[1])
            return 0
        return invoke

    def _direct_alloc(self, m, a):
        name, size, va_out, pa_out = a
        pa, va, miu = self._alloc_dma(None, m.cstr(name).decode(), size, direct=True)
        for out, value in ((va_out, va), (pa_out, pa), (m.stack_arg(0), miu)):
            if out:
                m.write(out, words(value))
        return 0

    def _direct_free(self, m, a):
        for address, block in self.dma.items():
            if (block['va'], block['size']) == tuple(a[:2]):
                return self._free_dma(None, address)
        raise AssertionError(f'unknown direct DMA allocation {a[:2]}')

    def _phys_to_virt(self, m, a):
        return self.dma[a[0]]['va']

    def _sensor_query(self, name, reply):
        return lambda m, a: -1 if self.fail_sensor == name else reply(m, a)

    def _plane(self, m, a):
        data = words(0, 3840, 2160, 30, 5, 0, 0, 0, 8, 1, 0, 2, 2, *self.sensor_controls)
        # then the compensation gain, the YUV-order code and the data format SNR gives this sensor (mhal-csi-snr.md §3.9)
        m.write(a[1], data + b'gc8613\0'.ljust(32, b'\0') + words(self.sensor_us, self.sensor_gain, 1024, 2) + bytes(1))
        return 0

    def _shutter(self, m, a):
        m.write(a[1], words(0, 200000000, 14815, 14815))
        return 0

    def _gain_range(self, m, a):
        m.write(a[1], words(1024))
        m.write(a[2], words(65536))
        return 0

    def _set_us(self, m, a):
        self.sensor_us = a[1]
        return 0

    def _set_gain(self, m, a):
        self.sensor_gain = a[1]
        return 0

    def _sensor_mode(self, m, a):
        m.write(a[1], words(0))
        return 0

    def _fps(self, m, a):
        m.write(a[1], words(30))
        return 0

    # VIF's numbering as ours keeps it, the sensor's pad 0 on VIF_GROUP: device and channel 4 · group.
    def _vif_group(self, m, a):
        m.write(a[1], bytes((VIF_GROUP,)))
        if a[2]:
            m.write(a[2], b'\0')
        return 0

    def _vif_pad(self, m, a):
        m.write(a[2], b'\0')
        m.write(a[3], b'\0')
        return 0

    def _vif_ch_word(self, m, a):
        m.write(a[1], words(self.vif_channel))
        return 0

    def _vif_ch_byte(self, m, a):
        m.write(a[1], bytes([a[0]]))
        return 0

    def _riu_write(self, env, addr, size, value):
        offset = addr - RIU_VA
        bank, rem = divmod(offset, 0x200)
        reg, byte = divmod(rem, 4)
        self.rec('riu', bank, reg, byte, size, value)
        if ((bank == ISP and 0x2a <= reg <= 0x42 and (reg - 0x2a) % 4 == 0)
                or (bank == 0x1342 and reg in (2, 18, 22))):
            status = self.riu_rd16(bank, reg + 1)
            self.riu_wr16(bank, reg + 1, status & ~(value << (byte * 8)))
        if bank == MLOAD:
            self._mload_write(reg, value << (byte * 8))

    def miu_to_va(self, miu):
        """Where the world put the memory at a MIU address: a DMA block, or the CMDQ pool."""
        for base, block in (*self.dma.items(), (self.cmdq_pool[0], {'va': self.cmdq_pool[1], 'size': self.cmdq_pool[2]})):
            if base <= miu < base + block['size']:
                return block['va'] + miu - base
        raise AssertionError(f'MIU {miu:#x} outside every allocation')

    def command_write(self, address, value, mask):
        bank, reg = register(address)
        check(address & 1, 0, 'CMDQ halfword alignment')
        self.rec('cmdq-write', bank, reg, value, mask)
        new = (self.riu_rd16(bank, reg) & ~mask) | (value & mask)
        self.riu_wr16(bank, reg, new)
        if bank == MLOAD:
            self._mload_write(reg, new & mask)
            if reg == 9:
                self.riu_wr16(bank, reg, 0)

    def _mload_write(self, reg, value):
        if reg != 9:
            return
        if value & 1:
            sram = self.riu_rd16(MLOAD, 0) & 31
            width = 2 << (self.riu_rd16(MLOAD, 0x0b) & 3)
            size = (self.riu_rd16(MLOAD, 1) + 1) * width
            addr = self.riu_rd16(MLOAD, 3) << 4 | self.riu_rd16(MLOAD, 4) << 20
            self.loads.append((sram, addr, size))
        if value & 2:
            check(bool(self.loads), True, 'MLOAD start with no queued tables')
            check(self.transfer, [], 'overlapping MLOAD DMA')
            self.transfer, self.loads = self.loads, []
            self.riu_wr16(MLOAD, 0x0a, self.riu_rd16(MLOAD, 0x0a) | 2)
            self.rec('mload-start', self.now_us, [(table, size) for table, _, size in self.transfer])

    def mload_done(self):
        for table, addr, size in self.transfer:
            for block in self.dma.values():
                offset = addr - block['miu']
                if 0 <= offset <= block['size'] - size:
                    self.sram[table] = self.ko.read(block['va'] + offset, size)
                    self.rec('mload-end', self.now_us, table, self.sram[table].hex())
                    break
            else:
                raise AssertionError(f'MLOAD read outside live DMA at {addr:#x}, {size:#x} bytes')
        self.transfer = []
        self.riu_wr16(MLOAD, 0x0a, self.riu_rd16(MLOAD, 0x0a) & ~2)

    def irq(self, **groups):
        self.engines.expire()           # the engines' timeouts come first: their time has moved with the frame's
        self.rec('irq', groups, self.now_us)
        for group, bits in groups.items():
            reg = 0x2b + 4 * (int(group[1:]) - 1)
            self.riu_wr16(ISP, reg, self.riu_rd16(ISP, reg) | bits)
        result = self.call_in_irq('MHalVpeIspCheckIrq', (0, 1), limit=5_000_000)
        check(self.irq_sleeps, [], 'sleeping call from ISP IRQ')
        return result

    def statistics(self, frame):
        low, high = (self.riu_rd16(0x131b, reg) for reg in (8, 9))
        addr = (low | (high & 0xfff) << 16) << 4
        block = next((b for b in self.dma.values() if b['miu'] <= addr < b['miu'] + b['size']), None)
        if block is None:
            raise AssertionError(f'ISP stats address {addr:#x} outside the allocated pool')
        va = block['va'] + addr - block['miu']
        rgb = bytes((32 + frame % 64, 63, 82))
        self.ko.write(va, (rgb + bytes((44 + frame % 64,))) * 1024)
        self.ko.write(va + 0x1000, rgb * (128 * 90))
        self.ko.write(va + 0x9700, struct.pack('<128H', *(frame + i for i in range(128))))
        self.ko.write(va + 0x9900, struct.pack('<128H', *(2 * frame + i for i in range(128))))
        self.ko.write(va + 0x9b00, bytes((frame & 0x3f,)) * 0x1c00)
        self.ko.write(va + 0xb700, rgb * (128 * 90))
        self.ko.write(va + 0x14000, struct.pack('<256H', *(frame + i for i in range(256))))
        self.rec('statistics-dma', frame, addr)
        return va

    def workers(self):
        for name, (fn, data) in self.threads.items():
            if self.sems.get(data + 0x34, 0):
                self.rec('worker', name)
                self.in_worker, self._pass_started = True, False
                try:
                    self.call(fn, (data,), limit=35_000_000)
                finally:
                    self.in_worker = False

    def fops_table(self, name):
        if name in self.misc_devs:
            return self.misc_devs[name]['fops']
        devt, = [dev['devt'] for dev in self.devices.values() if dev['name'] == name]
        return self.cdevs[devt][1]

    def fops(self, name, op, *args):
        fn = self.ko.u32(self.fops_table(name) + self.layout[FOPS[op]])
        if not fn and op in ('open', 'release'):
            return 0  # the VFS treats a missing open or release as success
        return self.call(fn, args, limit=5_000_000)

    def sysfs_at_idle(self, name, text):
        """A store that waits for the ISP's next idle interrupt, as isp_reset does for its done bit: the store stops at
        its first poll of the bit, the idle interrupt runs on the stack the store left, the store goes on from the poll.
        Answers the store's result and the interrupt's."""
        poll = self.ko.syms['ISP_GetIrqResetIpStatus'] & ~1
        stopped = []

        def at_poll(u, address, size, _):
            if not stopped:
                stopped.append(address)
                u.emu_stop()
        hook = self.u.hook_add(UC_HOOK_CODE, at_poll, begin=poll, end=poll)
        try:
            self.sysfs(name, text)
        except RuntimeError:
            if not stopped or self.u.reg_read(UC_ARM_REG_PC) & ~1 != poll:
                raise
        finally:
            self.u.hook_del(hook)
        check(stopped, [poll], f'{name} store polls the reset\'s done bit')
        ctx, stack = self.u.context_save(), self.ko.read(STACK, STACK_SZ)
        idle = self.irq(g1=1 << 10)
        self.ko.write(STACK, stack)
        self.u.context_restore(ctx)
        self.u.emu_start(poll | 1, RET, count=5_000_000)
        check(self.u.reg_read(UC_ARM_REG_PC) & ~1, RET, f'{name} store returns after the idle interrupt')
        return s32(self.u.reg_read(UC_ARM_REG_R0)), idle

    def sysfs(self, name, text=None):
        dev, attr = next((d, a) for d, a in self.dev_files if self.ko.cstr(self.ko.u32(a)).decode() == name)
        fn = self.ko.u32(attr + (8 if text is None else 12))
        # Stock combie prints its full ring with sprintf. Capture all returned bytes.
        capacity = 8192 if name == 'combie' else 4096
        buf = self.ko.alloc(bytes(capacity))
        if text is not None:
            data = text.encode()
            self.ko.write(buf, data + b'\0')
            return s32(self.call(fn, [dev, attr, buf, len(data)], limit=5_000_000))
        size = s32(self.call(fn, [dev, attr, buf], limit=5_000_000))
        check(0 <= size <= capacity, True, f'{name} sysfs read size ({size})')
        self.rec('sysfs-read-size', name, size)
        return self.ko.read(buf, size).decode('latin1')

    def registrations(self):
        names = {a: n for n, a in self.ko.syms.items()}
        misc = set(self.misc_devs) - self.below[0]
        check(misc, {'isp', 'ispscl', 'ispmid', 'isp_fe', 'ispmid_cusapi'}, 'ISP misc devices')
        check(set(self.platform), {'isp', 'ispscl', 'ispmid'}, 'ISP platform drivers')
        for dev in (*sorted(misc, key=list(self.misc_devs).index), 'mload'):
            table = self.fops_table(dev)
            self.rec('fops', dev, [(off, names.get(self.ko.u32(table + off)))
                                   for off in range(4, 120, 4) if self.ko.u32(table + off)])
        attrs = {}
        for _, attr in (x for x in self.dev_files if x not in self.below[1]):
            name = self.ko.cstr(self.ko.u32(attr)).decode()
            attrs[name] = self.ko.u32(attr + 4) & 0xffff
            self.rec('sysfs', name, attrs[name], names.get(self.ko.u32(attr + 8)), names.get(self.ko.u32(attr + 12)))
        check(set(attrs), {'isp_ints', 'isp_info', 'isp_clk', 'isp_reset', 'ispscl_func', 'ispscl_ints',
                          'ispmid_info', 'ispmid_sclen', 'isproot', 'info', 'sram', 'combie'}, 'ISP sysfs names')
        parameters = {name: rec for name, rec in read_elf_params(self.ko_path).items()
                      if name.startswith(('drv_isp_module.', 'libcamera_module.'))}
        check(set(parameters), {'drv_isp_module.g_s32PreSetClkIdx', 'drv_isp_module.g_u32PreSetClkRate',
                                'libcamera_module.ispsclttl'}, 'ISP module parameter names')
        start, end, _ = elf_section_bounds(self.ko_path)['__param']
        args = {self.ko.cstr(self.ko.u32(e)).decode(): self.ko.u32(e + 16) for e in range(start, end, 20)}
        for name, record in parameters.items():
            check((record['ops'], record['perm']), ('param_ops_int', 0o660), name)
            current = s32(self.ko.u32(args[name]))	# through the entry, as the kernel: the storage's name is the module's own
            self.rec('parameter', name, record, current)

    def debug_write(self, name, file, text):
        buf = text.encode()
        return self.fops(name, 'write', file, self.ko.alloc(buf + b'\0'), len(buf), 0)

    def pm(self, name, off):
        driver, pdev = self.platform[name]
        return self.call(self.ko.u32(driver + off), [pdev, 0], limit=5_000_000)

    def api(self, operation, id_, data):
        addr = self.ko.alloc(data)
        result = self.call('MHalIspApi' + operation, (0, 0, id_, len(data), addr), limit=8_000_000)
        return result, self.ko.read(addr, len(data)).hex()

    def probe(self, name, compatible):
        driver = self.platform_drivers[-1]
        pdev = self.make_dt_pdev(compatible)
        self.platform[name] = driver, pdev
        fns = {a: n for n, a in self.ko.syms.items()}
        self.rec('platform', name, compatible, [fns.get(self.ko.u32(driver + off))
                                                for off in (0, 4, 12, 16)])
        return self.call(self.ko.u32(driver), [pdev], limit=5_000_000)

    def fe_open(self):
        file = self.ko.alloc(bytes(0x100))
        check(self.fops('isp_fe', 'open', 0, file), 0, 'open isp_fe')
        check(self.fops('isp_fe', 'write', file, self.ko.alloc(words(0, 0, 0, 0, 0)), 20, 0),
              0, 'write isp_fe mode 0')
        return file

    def fe_event(self, file, ready=True):
        poll = self.fops('isp_fe', 'poll', file, self.ko.alloc(bytes(8)))
        check(poll, 0x41 if ready else 0, 'isp_fe poll')
        out = self.ko.alloc(bytes(20))
        check(self.fops('isp_fe', 'read', file, out, 20, 0), 20, 'isp_fe event read')
        return struct.unpack('<5I', self.ko.read(out, 20))

    def new_instance(self):
        out = self.ko.alloc(bytes(4))
        check(self.call('MHalVpeCreateIspInstance', [self.mem, self.ko.alloc(words(0, 0)), out]),
              1, 'create ISP instance')
        return self.ko.u32(out)

    def input(self, inst, nr=0, fmt=0x2a, mode=3, hdr=0, width=3840, height=2160):
        imi = 0x02000000 if hdr else 0
        cfg = self.ko.alloc(words(4 if mode == 3 else 1, fmt, 1, 0, width, height, mode,
                                  hdr, nr, 0, int(mode == 3), 1, 0, 0, 0, 0, imi))
        return self.call('MHalVpeIspInputConfig', [inst, cfg], limit=35_000_000)

    def process(self, inst, frame, *, dma=False):
        pts = self.ko.alloc(struct.pack('<Q', 0x100000000 + frame * FRAME_US))
        check(self.call('MHalVpeIspNextFramePTS', [inst, 0, pts]), 1, 'set next PTS')
        desc = bytearray(0xf8)
        if dma:
            struct.pack_into('<3Q4IQ', desc, 0, 0x28000000, 0x28800000, 0, 1280, 1280, 0, 0, frame)
            struct.pack_into('<II3Q3I', desc, 0x78, 1, 0, 0x29000000, 0, 0, 1280, 0, 0)
        return self.call('MHalVpeIspProcess', [inst, self.mi_service if dma else 0, self.ko.alloc(desc)])

    def channel(self, id_=0):
        return self.ko.u32(mid_at(self.ko, 'channel') + id_ * 4)


def bringup(w):
    yield w.step('ISRCB init', 'ISRCB_EarlyInit', expected=0)
    for name, compatible, init in (
        ('isp', 'isp', 'Isp_Driver_Init'),
        ('ispscl', 'sstar,ispscl', 'IspScl_Driver_Init'),
        ('ispmid', 'sstar,ispmid', 'IspMid_Driver_Init'),
    ):
        yield w.step(name + ' driver init', init, expected=0)
        yield w.step(name + ' platform probe', w.probe, (name, compatible), expected=0)
    yield w.step('ISPSCL IRQ', 'IspScl_RegisterIsr', (0x71,))
    yield w.step('MLOAD init', 'mload_init', expected=0)
    yield w.step('registered owners', w.registrations)
    yield w.step('ISP MHAL init', 'MHalVpeIspInit', expected=1)


def api_step(w, name, operation, id_, data, expected=0):
    def call():
        status, payload = w.api(operation, id_, data)
        check(status, expected, name)
        return payload
    return w.step(name, call)


def selected_boot_iq(data):
    _, _, size, checksum, key = struct.unpack_from('<5I', data)
    check(len(data), 32 + size, 'boot IQ length')
    check(sum(data[32:]) & 0xffffffff, checksum, 'boot IQ checksum')
    offset = 32
    while offset < len(data):
        record_key, kind, size = struct.unpack_from('<3I', data, offset)
        check((record_key, kind), (key, 5), 'boot IQ record')
        header = offset + 12
        id_, pointers = struct.unpack_from('<HH', data, header)
        first, = struct.unpack_from('<I', data, header + 4)
        start = header + 4 + 4 * pointers + first
        end = header + size
        if 0x1001 <= id_ <= 0x103c and id_ != 0x103a:
            yield id_, data[start:end]
        offset = end


def kind_events(step, name):
    return [item for item in step['events'] if item[0] == name]


def fe_check(w, file, name, expected, ready=True):
    return w.step(name, w.fe_event, (file, ready), expected=expected)


def run_frame(w, inst, frame, *, event=True):
    w.vif_count = VIF_COUNT + frame
    w.now_us += FRAME_US
    yield w.step(f'frame {frame} process', w.process, (inst, frame), expected=1)
    if event:
        yield w.step(f'frame {frame} VSYNC', w.cmdq.run, (VSYNC,))
    yield w.step(f'frame {frame} MLOAD completion', w.mload_done)
    yield w.step(f'frame {frame} FS IRQ', lambda: w.irq(g1=1 << 12, g5=LINE_HIT), expected=4)
    yield w.step(f'frame {frame} FS work', w.workers)
    yield w.step(f'frame {frame} statistics DMA', w.statistics, (frame,))
    yield w.step(f'frame {frame} FE IRQ', lambda: w.irq(g1=1 << 10, g2=1 << 14), expected=1)
    yield w.step(f'frame {frame} FE work', w.workers)


def realtime(w, boot_iq):
    yield from bringup(w)
    inst = w.new_instance()
    fe = w.fe_open()
    yield fe_check(w, fe, 'isp_fe before open', (0, 0, 0, 0, 0), False)
    yield api_step(w, 'enable user 3A', 'Set', 0x2e08, bytes((1, 1, 1)))
    yield w.step('open 4K realtime', w.input, (inst,), expected=1)
    yield fe_check(w, fe, 'isp_fe algorithm mask at open', (0, 1, 1, 1, 0))
    yield w.step('enable ISP idle IRQ', 'MHalVpeIspEnableIrq', (0, 1, 1), expected=1)
    for id_, data in selected_boot_iq(boot_iq):
        yield api_step(w, f'boot IQ Set {id_:#06x}', 'Set', id_, data)

    sram_values = set()
    wb_values = set()
    fences = set()
    for frame in range(1, 14):
        wbg = 0x400 + frame * 64
        ct = 2450 + frame * 340
        ae = words(56, 1, 500 + 90 * frame, 1024 + frame * 420, 1024,
                   0, 1024, 1024, 0, 50, 0x400, 18, 30000, 50)
        yield api_step(w, f'frame {frame} AE Set', 'Set', 0x2e06, ae)
        yield api_step(w, f'frame {frame} AWB Set', 'Set', 0x2e0a, words(24, 1, wbg, 0x400, 0x600, ct))
        brightness = words(1, 1, *([20 + frame * 4] * 17))
        yield api_step(w, f'frame {frame} brightness Set', 'Set', 0x1006, brightness)
        expected_fence = next((item[2] for item in reversed(w.cmdq.pending)
                               if item[0] == 'write' and item[1] == FENCE), None)
        old_fence = w.riu_rd16(ISP, 0x72)
        for step in run_frame(w, inst, frame):
            if step['step'].endswith('FS work') and kind_events(step, 'cmdq-kick'):
                check(w.riu_rd16(ISP, 0x72), expected_fence or old_fence, 'fence before the queued VSYNC')
                check([e for e in kind_events(step, 'cmdq-write') if e[1] >= 0x1311], [], 'IQ before VSYNC')
                check(kind_events(step, 'mload-start'), [], 'MLOAD before VSYNC')
                check([c for c in w.cmdq.pending if c[0] == 'wait' and c[1] == VSYNC],
                      [('wait', VSYNC)], 'one pending ISP_VSYNC wait')
                check(any(c[0] == 'write' and c[1] == FENCE for c in w.cmdq.pending),
                      True, 'driver queued a fence write')
            if step['step'].endswith('VSYNC') and expected_fence is not None:
                check(w.riu_rd16(ISP, 0x72), expected_fence, 'queued fence after VSYNC')
                fences.add(expected_fence)
                wb_values.add(tuple((e[1], e[2], e[3]) for e in kind_events(step, 'cmdq-write')
                                    if e[1] >= 0x1311))
            if 17 in w.sram:
                sram_values.add(w.sram[17])
            yield step
        if frame >= 5:
            yield fe_check(w, fe, f'frame {frame} isp_fe event', (1, 1, 1, 1, 0))
            for id_, size in ((0x2e01, 46088), (0x2e02, 256), (0x2e03, 256), (0x2e1e, 512),
                              (0x2e05, 65), (0x2e07, 34568), (0x2e09, 41)):
                step = api_step(w, f'frame {frame} Get {id_:#06x}', 'Get', id_, bytes(size), expected=5 if id_ == 0x2e1e else 0)
                if id_ in (0x2e02, 0x2e03):
                    check(int.from_bytes(bytes.fromhex(step['ret'][:4]), 'little'),
                          frame * (1 if id_ == 0x2e02 else 2), 'completed histogram')
                yield step
    check(len(fences) >= 3, True, 'post-warm-up fences')
    check(len(wb_values - {()}) >= 2, True, 'post-warm-up IQ writes')
    check(len(sram_values) >= 2, True, 'post-warm-up gamma SRAM')
    yield w.step('isp_reset store, done at the next idle', w.sysfs_at_idle, ('isp_reset', '1'),
                 expected=(1, 1))
    check(w.call('ISP_GetIrqResetIpStatus'), 1, 'isp_reset done')
    yield w.step('close', 'MHalVpeIspInputClose', (inst,))
    yield fe_check(w, fe, 'isp_fe algorithm masks at close', (0, 0, 0, 0, 0))
    check(w.dma, {}, 'realtime DMA after close')
    yield w.step('close isp_fe', w.fops, ('isp_fe', 'release', 0, fe))
    yield w.step('destroy', 'MHalVpeDestroyIspInstance', (inst,), expected=1)
    yield w.step('MHAL deinit', 'MHalVpeIspDeInit', expected=1)
    yield w.step('IRQ import audit', w.check_irq_imports)


def close_channel(w, inst, kept=()):
    yield w.step('input close', 'MHalVpeIspInputClose', (inst,))
    check(sorted(w.dma), sorted(kept), 'all channel DMA released')
    check(w.channel(), 0, 'channel unpublished')
    yield w.step('instance destroy', 'MHalVpeDestroyIspInstance', (inst,), expected=1)
    yield w.step('MHAL deinit', 'MHalVpeIspDeInit', expected=1)


def nr3d(w, boot_iq):
    yield from bringup(w)
    inst = w.new_instance()
    sizes = {0: {}, 1: {'DNR_INFO1': 552960, 'DNR_INFO0': 8294400},
             2: {'DNR_INFO1': 552960, 'DNR_INFO0': 13271040}}
    live = {}
    peak = 0
    for previous, level in zip((0, 0, 1, 2, 1), (0, 1, 2, 1, 0)):
        if level == 2:
            yield w.step('mirror/flip configuration', 'MHalVpeIspRotationConfig',
                         (inst, w.ko.alloc(words(4))), expected=1)
        step = w.step(f'4K 3DNR {previous} to {level}', w.input, (inst, level), expected=1,
                      output=lambda: [w.riu_rd16(0x132b, r) for r in (0xd, 0x30)])
        for kind, owner, name, size, address in (e for e in step['events']
                                                 if e[0] in ('alloc', 'free') and e[2].startswith('DNR_')):
            check(owner, 0, '3DNR memory owner')
            if kind == 'alloc':
                check(name in live, False, 'old/new 3DNR allocation overlap')
                live[name] = size
                peak = max(peak, sum(live.values()))
            else:
                check(live.pop(name), size, '3DNR free')
        check(live, sizes[level], 'live 3DNR allocations at 4K')
        yield step
        yield w.step('retire MLOAD', w.mload_done)
    check(peak, sum(sizes[2].values()), '3DNR transition peak')
    yield from close_channel(w, inst)


def iq_files(w, boot_iq):
    good = w.iq
    corrupt = good[:12] + bytes((good[12] ^ 1,)) + good[13:]
    yield from bringup(w)
    for label, file, expected in (('missing', None, 0x7f), ('empty', b'', 0x7f),
                                  ('short positive read', good[:14], 0), ('bad checksum', corrupt, 0),
                                  ('valid after error', good, 0x7f)):
        w.iq = file
        inst = w.new_instance()
        def state():
            ch = w.channel()
            return [w.ko.u32(ch + off) for off in (4, 0x90, 0x94, 0x98, 0x190)]
        step = w.step(label, w.input, (inst,), expected=1, output=state)
        check(step['ret'][1][0], expected, f'{label} channel control')
        if not expected:
            check(step['ret'][1][1:], [5000, 3072, 1024, 0], f'{label} safe defaults')
        else:
            check(bool(step['ret'][1][-1]), True, f'{label} IQ context')
        yield step
        yield w.step('retire MLOAD', w.mload_done)
        yield w.step('input close', 'MHalVpeIspInputClose', (inst,))
        check(w.dma, {}, 'IQ loader case close')
        yield w.step('instance destroy', 'MHalVpeDestroyIspInstance', (inst,), expected=1)
    yield w.step('MHAL deinit', 'MHalVpeIspDeInit', expected=1)


def frame_mode(w, boot_iq):
    yield from bringup(w)
    for name, fmt, mode, hdr in (('Bayer', 0x2a, 2, 0), ('YUV', 0, 1, 0), ('HDR', 0x2a, 2, 1)):
        inst = w.new_instance()
        yield w.step(f'{name} open', w.input, (inst, 0, fmt, mode, hdr, 640, 480), expected=1)
        active = set()
        for frame in range(1, 6):
            w.now_us += FRAME_US
            w.vif_count = VIF_COUNT + frame
            yield w.step(f'{name} frame {frame} queue', lambda: w.process(inst, frame, dma=True), expected=1)
            step = w.step(f'{name} frame {frame} kick', w.kick_mi)
            check(bool(kind_events(step, 'cmdq-command')), True, 'frame mode has queued commands')
            yield step
            for event in (VSYNC, 0x19, VSYNC):
                yield w.step(f'{name} frame {frame} trigger {event:#x}', w.mi_cmdq.run, (event,))
            check(list(w.mi_cmdq.pending), [], 'frame mode executed all commands')
            yield w.step(f'{name} frame {frame} DMA end', w.mload_done)
            if name != 'YUV':
                yield w.step(f'{name} frame {frame} stats', w.statistics, (frame,))
            yield w.step(f'{name} frame {frame} IRQ', lambda: w.irq(g1=1 << 10, g2=1 << 14, g5=LINE_HIT))
            step = w.step(f'{name} frame {frame} workers', w.workers,
                          output=lambda: w.ko.u32(w.channel() + channel_at(w.ko, 'iq_slot')))
            active.add(step['ret'][1])
            yield step
        check(len(active) > 1, True, f'{name} context advanced the active slot')
        yield w.step(f'{name} active slots', lambda: sorted(active))
        yield w.step(f'{name} close', 'MHalVpeIspInputClose', (inst,))
        check(w.dma, {}, f'{name} DMA after close')
        yield w.step(f'{name} destroy', 'MHalVpeDestroyIspInstance', (inst,), expected=1)
    yield w.step('MHAL deinit', 'MHalVpeIspDeInit', expected=1)


def kernel_3a(w, boot_iq):
    yield from bringup(w)
    inst = w.new_instance()
    yield w.step('kernel 3A open', w.input, (inst,), expected=1)
    yield api_step(w, 'AE flicker Set', 'Set', 0x1404, words(1, 1))
    yield api_step(w, 'AE limits Get', 'Get', 0x2e04, bytes(108))
    yield api_step(w, 'AWB info Get', 'Get', 0x1801, bytes(24))
    do_ae = do_awb = False
    for frame in range(1, 9):
        for step in run_frame(w, inst, frame):
            snapshots = kind_events(step, 'snapshot')
            do_ae |= any(s[1] == 'DoAe' for s in snapshots)
            do_awb |= any(s[1] == 'DoAwb' for s in snapshots)
            yield step
    check(do_ae and do_awb, True, 'both stock 3A algorithms ran')
    yield w.step('complete last batch', w.cmdq.run, (VSYNC,))
    yield w.step('retire MLOAD', w.mload_done)
    step = w.step('reconfigure open Bayer', w.input, (inst, 0, 0x2a, 3, 0, 1920, 1080), expected=1)
    check(any(e[1] == 'AeInitParamConversion' for e in kind_events(step, 'entry')), True,
          'repeat open converted AE parameters')
    yield step
    yield w.step('retire MLOAD after reopen', w.mload_done)
    yield from close_channel(w, inst)


def af_dispatch(w, boot_iq):
    yield from bringup(w)
    inst = w.new_instance()
    yield w.step('AF dispatch open', w.input, (inst,), expected=1)
    raw = w.ko.alloc(words(1, 2))
    out = lambda: w.ko.read(raw, 8).hex()
    for op in ('Set', 'Get'):
        w.ko.write(raw, words(1, 2))
        yield w.step(f'lower AF {op} refuses wrong size', 'DrvAlgo_IF_Api' + op,
                     (0x1c01, 0, 0, 0, 0, 7, raw), expected=0xe, output=out)
        yield w.step(f'lower AF {op} without object', 'DrvAlgo_IF_Api' + op,
                     (0x1c01, 0, 0, 0, 0, 8, raw), expected=6, output=out)
        check(out(), '0000000000000000', 'no-object AF zeroes the payload')

    def method(m, a):
        check(a[:2], [af, raw], 'AF supplied object and payload')
        m.write(raw, words(0x1234, 0x5678))
        return 0x42
    callback = w.callback('provided_af', method)
    af = w.ko.alloc(words(0, 0, 0, callback, callback))
    for op in ('Set', 'Get'):
        yield w.step(f'lower AF {op} supplied object', 'DrvAlgo_IF_Api' + op,
                     (0x1c01, 0, 0, af, 0, 8, raw), expected=0x42, output=out)
        check(out(), '3412000078560000', 'AF method returned its output')
    yield api_step(w, 'MHAL AF Get drops dispatch status', 'Get', 0x1c01, words(1, 2))
    yield w.step('retire initial MLOAD', w.mload_done)
    yield from close_channel(w, inst)


def surfaces(w, boot_iq):
    yield from bringup(w)
    for name in ('isp_ints', 'isp_info', 'isp_clk', 'isp_reset', 'ispmid_info', 'ispmid_sclen', 'isproot',
                 'ispscl_func', 'ispscl_ints', 'info', 'sram', 'combie'):
        yield w.step(f'{name} sysfs show', w.sysfs, (name,))
    for name in ('isp', 'ispscl'):
        yield w.step(f'{name} suspend', w.pm, (name, 12), expected=0)
        yield w.step(f'{name} resume', w.pm, (name, 16), expected=0)
    for name in ('isp', 'ispscl', 'ispmid', 'ispmid_cusapi', 'mload'):
        file = w.ko.alloc(bytes(0x100))
        yield w.step(f'{name} fops open', w.fops, (name, 'open', 0, file))
        if name == 'isp':
            yield w.step('ISP debug mask', w.debug_write, (name, file, 'isp_irq_mask'))
            yield w.step('ISP debug IRQ request', w.debug_write, (name, file, 'isp_isr'))
            yield w.step('ISP debug IRQ', w.fire_irq, (0x39,), expected=1)
            yield w.step('ISP debug power off', w.fops, (name, 'ioctl', file, 0x4902, 0), expected=0)
        if name == 'ispmid':
            payload = bytearray(0x38)
            struct.pack_into('<2I', payload, 0x10, 640, 480)
            struct.pack_into('<H', payload, 0x36, 0x0800)
            step = w.step('ispmid open-ex ioctl', w.fops, (name, 'ioctl', file, 0x40384906,
                                                         w.ko.alloc(payload)), expected=0)
            check(any(e[1] == 'DrvIspScl_YuvPipe_Settle' for e in kind_events(step, 'entry')),
                  True, 'open-ex reached ISPSCL')
            yield step
        if name == 'ispscl':
            w.riu_wr16(0x1342, 3, 0x1111)
            yield w.step('ISPSCL dispatch', w.fire_irq, (0x71,), expected=1)
        if name == 'mload':
            yield w.step('MLOAD unit-test apply', w.debug_write, (name, file, 'mload_ut_set 0'))
            yield w.step('MLOAD unit-test end', w.mload_done)
            yield w.step('MLOAD handle info', w.sysfs, ('info',))
        yield w.step(f'{name} fops release', w.fops, (name, 'release', 0, file))
    yield w.step('MHAL deinit', 'MHalVpeIspDeInit', expected=1)


def irq_path(w, boot_iq):
    yield from bringup(w)
    for fence, code in ((1, 2), (0, 0), (0, 2)):
        w.riu_wr16(ISP, 0x76, fence)
        step = w.step(f'fence 6 sample {fence}', lambda: w.irq(g1=1 << 6), expected=code,
                      output=lambda: w.ko.read(w.ko.syms['gtIspFrameIntervalInfo'] + 0x700, 2).hex())
        check(int.from_bytes(bytes.fromhex(step['ret'][1]), 'little'), fence, 'current fence sample')
        yield step

    yield w.step('VIF probe', 'DrvVif_Init', expected=0)
    yield w.step('VIF MHAL init', 'MHal_VIF_Init', expected=0)
    group = w.ko.alloc(words(4, 3, 0, *([0] * 9)))
    yield w.step('VIF MIPI group config', 'MHal_VIF_GroupSetConfig', (0, group, w.mem), expected=0)
    yield w.step('VIF group enable', 'MHal_VIF_GroupEnable', (0,), expected=0)
    dev = w.ko.alloc(struct.pack('<4H8I', 0, 0, 640, 480, 0x2a, 1, 0, 0, 0, 0, 0, 0))
    yield w.step('VIF device config', 'MHal_VIF_DevSetConfig', (0, dev), expected=0)
    yield w.step('VIF device enable', 'MHal_VIF_DevEnable', (0,), expected=0)
    yield w.step('VIF pipe route', 'MHal_VIF_PipeSetConfig', (0, 1, w.ko.alloc(words(1, 0))), expected=0)
    if 'VIF' in w.real:     # MHal_VIF_Init above took the sensor's route down
        w.vif_route()
    port = w.ko.alloc(struct.pack('<2I4H6I', 1, 0, 0, 0, 640, 480, 480, 640, 1, 0x2a, 0, 0))
    step = w.step('VIF frame port enables real listener', 'MHal_VIF_PortSetConfig', (1, 0, port), expected=0)
    listener = [e[3][1] for e in w.events if e[:2] == ['entry', 'ISRCB_RegisterCallback'] and e[3][0] == 1][-1]
    w.u.hook_add(UC_HOOK_CODE, lambda u, *_: w.rec('vif-listener', bool(w.irq_depth), u.reg_read(UC_ARM_REG_LR) & ~1),
                 begin=listener & ~1, end=listener & ~1)
    yield step
    w.riu_wr16(0x1342, 3, 2)
    step = w.step('ISPSCL WDMA IRQ through VIF', w.fire_irq, (0x71,), expected=1)
    check([e[1] for e in kind_events(step, 'vif-listener')], [True], 'VIF ISR listener: the one VIF registered')
    check(w.irq_sleeps, [], 'ISPSCL and VIF hard IRQ calls')
    yield step

    inst = w.new_instance()
    yield w.step('open frame channel', w.input, (inst, 0, 0x2a, 2, 0, 640, 480), expected=1)
    step = w.step('ISP line-hit IRQ through ISRCB', lambda: w.irq(g5=LINE_HIT))
    check(any(e[1:3] == ['SensorFrameDoneISR', True] for e in kind_events(step, 'entry')),
          True, 'real ISP ISR listener')
    check(any(e[1] == 'DrvVif_ChnID2DevID' and e[3] == [w.vif_channel]
              for e in kind_events(step, 'boundary')), True, 'ISP consumed the VIF channel out-parameter')
    yield step
    step = w.step('run sensor worker', w.workers,
                  output=lambda: struct.unpack('<Q', w.ko.read(w.channel() + 0x18, 8))[0])
    check(step['ret'][1], VIF_COUNT, 'ISP consumed both VIF frame counter words')
    check(any(e[1:3] == ['SensorFrameDoneProc', False] for e in kind_events(step, 'entry')),
          True, 'sensor callback ran in process context')
    yield step
    yield w.step('IRQ import audit', w.check_irq_imports)
    yield from close_channel(w, inst)


def recover(w, boot_iq):
    yield from bringup(w)
    inst = w.new_instance()
    fe = w.fe_open()
    yield api_step(w, 'enable user 3A', 'Set', 0x2e08, bytes((1, 1, 1)))
    yield w.step('open for CMDQ recovery', w.input, (inst,), expected=1)
    for frame in range(1, 5):
        yield from run_frame(w, inst, frame)
    check(bool(w.cmdq.pending), True, 'owns pending batch after warm-up')
    fence = w.riu_rd16(ISP, 0x72)
    yield from run_frame(w, inst, 5, event=False)
    check(w.riu_rd16(ISP, 0x72), fence, 'delayed VSYNC did not advance fence')
    yield w.step('deliver delayed VSYNC', w.cmdq.run, (VSYNC,))
    check(w.riu_rd16(ISP, 0x72) > fence, True, 'delayed VSYNC completes the batch')
    yield w.step('retire delayed MLOAD', w.mload_done)
    yield from run_frame(w, inst, 6, event=False)
    check(bool(w.cmdq.pending), True, 'batch before loss')

    def lose_vsync():
        start_fence = w.riu_rd16(ISP, 0x72)
        for retry in range(1, 303):
            w.now_us += FRAME_US
            start = len(w.events)
            check(w.irq(g1=1 << 12), 4, 'frame start with missing VSYNC')
            w.workers()
            check(w.riu_rd16(ISP, 0x72), start_fence, 'missing VSYNC did not advance fence')
            if any(e[:2] == ['cmdq-discard', 0x38] for e in w.events[start:]):
                return retry
        raise AssertionError('stock CMDQ did not recover from the lost event')

    timeouts = len(w.events)
    yield w.step('lose VSYNC until CMDQ reset', lose_vsync, expected=301)
    if w.block_cmdq:        # the engines run the ISP's queue: its wait timed out once and held on (cmdq_engine.expire)
        check([list(e[1:]) for e in w.events[timeouts:] if e[0] == 'cmdq-timeout'],
              [[w.engines.queues.index(w.cmdq), 'wait', VSYNC]], 'the lost VSYNC\'s wait timed out once')
    yield w.step('retire recovery batch', w.cmdq.run, (VSYNC,))
    yield w.step('retire recovery MLOAD', w.mload_done)
    yield from run_frame(w, inst, 308)
    fence = w.riu_rd16(ISP, 0x72)
    yield w.step('new batch applies after recovery', w.cmdq.run, (VSYNC,))
    check(w.riu_rd16(ISP, 0x72) > fence, True, 'new fence after reset')
    yield w.step('finish active MLOAD before late-event test', w.mload_done)
    yield fe_check(w, fe, 'consume pending isp_fe event', (1, 1, 1, 1, 0))

    yield w.step('queue frame and FE before close', lambda: w.irq(g1=1 << 12, g2=1 << 14), expected=4)
    ch = w.channel()
    yield w.step('close with queued frame work', 'MHalVpeIspInputClose', (inst,))
    check(w.channel(), 0, 'close unpublishes channel before late events')
    check(w.dma, {}, 'close releases channel DMA')
    check(list(w.cmdq.pending), [], 'close aborts the owned CMDQ')
    check(w.ko.u32(mid_at(w.ko, 'target')), 0, 'no stale write target')
    def after_free(uc, access, addr, size, value, _):
        raise AssertionError(f'late event touches retired channel at {addr - ch:#x}')
    guard = w.u.hook_add(UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE, after_free, begin=ch,
                         end=ch + channel_layout(w.ko)['size'][1] - 1)
    yield w.step('late frame, FE and DMA IRQ', lambda: w.irq(g1=1 << 12, g2=1 << 14, g4=1, g5=LINE_HIT))
    yield w.step('drain late workers', w.workers)
    w.u.hook_del(guard)
    yield fe_check(w, fe, 'close clears isp_fe masks', (0, 0, 0, 0, 0))
    yield w.step('reopen after late events', w.input, (inst,), expected=1)
    yield fe_check(w, fe, 'reopen restores isp_fe masks', (0, 1, 1, 1, 0))
    yield w.step('retire reopen MLOAD', w.mload_done)
    yield w.step('release isp_fe', w.fops, ('isp_fe', 'release', 0, fe))
    yield from close_channel(w, inst)


def late_mload(w, boot_iq):
    yield from bringup(w)
    inst = w.new_instance()
    yield w.step('open and leave the MLOAD DMA busy', w.input, (inst,), expected=1)
    check(bool(w.transfer), True, 'initial IQ table DMA is pending')
    step = w.step('stock close while MLOAD is busy', 'MHalVpeIspInputClose', (inst,))
    check([e[2] for e in kind_events(step, 'free') if e[2] == 'ISP_MLOAD'],
          ['ISP_MLOAD'], 'MLOAD buffer freed')
    check(w.riu_rd16(MLOAD, 0x0a) & 2, 2, 'model DMA still reports busy on stock close')
    yield step

    def observe_late_dma():
        by_miu = {b['miu'] for b in w.dma.values()}
        for table, addr, size in w.transfer:
            check(any(base <= addr < base + w.dma[base]['size'] for base in by_miu), False,
                  'no live mapping for the deferred DMA')
            w.rec('mload-late-address-retired', table, size)
        # The world cannot decide whether the ISP power-off cancels this hardware transfer.
        w.transfer.clear()
        w.riu_wr16(MLOAD, 0x0a, w.riu_rd16(MLOAD, 0x0a) & ~2)

    yield w.step('deliver late completion notice', observe_late_dma)
    yield w.step('reopen after completion notice', w.input, (inst,), expected=1)
    yield w.step('retire reopened MLOAD', w.mload_done)
    yield from close_channel(w, inst)


def apex(w, boot_iq):
    lookup = [0, *(round(math.log2(i) * 16384) for i in range(1, 2561))]
    if 'isp_apex_log2' in w.ko.syms:
        actual = [w.call('isp_apex_log2', (i,)) for i in range(len(lookup))]
    else:
        with w.ko_path.open('rb') as file:
            data = ELFFile(file).get_section_by_name('.rodata').data()
        actual = list(struct.unpack_from('<2561I', data, 0x81b4))
    yield w.step('compare complete integer APEX lookup', lambda: actual == lookup, expected=True)
    for name, values in (
        ('USEC2TVXBASE', (1, 30, 999, 1000, 9999, 10000, 99999, 100000, 1000000)),
        ('GAIN2SVXBASE', (0, 1024, 10235, 10240, 102400, 1024000, 2621440)),
        ('TV2USEC', (0, 0xd49a, 0xd49b, 0x1a935, 0x1a936, 0x27dcf, 0x27dd0, 0x4fb9f)),
        ('SV2GAIN', (0, 1, 16383, 16384, 16385, 8 * 16384, 10 * 16384)),
    ):
        for value in values:
            yield w.step(f'{name} boundary {value}', lambda: s32(w.call(name, [value], limit=1_000_000)))


def writer_units(w, boot_iq):
    yield from bringup(w)
    calls = []

    def write(m, a):
        calls.append(a)
        w.rec('adapter-write', *a)
        return 0

    callback = w.callback('writer_mask', write)
    adapter = w.ko.alloc(words(0, callback, 0, 0, 0))
    drv = w.call('DrvIsp_GetHandle')
    yield w.step('install ISP writer adapter', 'DrvIsp_ChangeCmdqIF', (drv, adapter))
    yield w.step('ISP writer shifts the field', 'ISP_RegWM', (riu_va(MLOAD, 0), 2 * 0xb, 5, 0x70))
    yield w.step('MLOAD writer uses the positioned value', 'MloadRegW', (adapter, MLOAD, 0xb, 0x50, 0x70))
    addr = MLOAD * 0x100 + 2 * 0xb
    check(calls, [[adapter, addr, 0x50, 0x70]] * 2, 'MLOAD and ISP write the same byte address and value')
    yield w.step('restore direct target', 'DrvIsp_ChangeCmdqIF', (drv, 0))
    yield w.step('MHAL deinit', 'MHalVpeIspDeInit', expected=1)


def dma_unwind(w, boot_iq):
    yield from bringup(w)
    inst = w.new_instance()
    w.fail_memory = ('ISP_WDR', 'map')
    step = w.step('ISP_WDR map failure', w.input, (inst,))
    failed, = kind_events(step, 'map-failure')
    # A decided difference : stock keeps the unmapped allocation past close, ours frees it at once.
    freed = sorted(e[2] for e in kind_events(step, 'free'))
    check(freed in (['ISP_MLOAD', 'ISP_STATIS'], ['ISP_MLOAD', 'ISP_STATIS', 'ISP_WDR']), True,
          'open unwinds the earlier allocations, and the unmapped one either stays (stock) or goes (ours)')
    yield step
    yield w.step('finish programmed MLOAD', w.mload_done)
    yield from close_channel(w, inst, kept=[] if 'ISP_WDR' in freed else [failed[1]])


def dma_panic(w, boot_iq):
    yield from bringup(w)
    inst = w.new_instance()
    w.fail_memory = ('ISP_STATIS', 'alloc')

    def try_open():
        try:
            w.input(inst)
        except StockPanic as panic:
            return str(panic)
        raise AssertionError('stock open did not hit the statistics failure path')

    step = w.step('statistics allocation failure reaches stock BUG_ON', try_open)
    check('CameraIsp_StatisticsAllocateBuffer' in step['ret'], True, 'panic from the stock stats allocator')
    check(len(kind_events(step, 'alloc-failure')), 1, 'statistics allocation failure reached')
    yield step


def main():
    parser = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    parser.add_argument('--vendor', type=Path, default=VENDOR)
    parser.add_argument('--iq-file', type=Path, default=IQ_FILE)
    parser.add_argument('--trace', type=Path)
    parser.add_argument('--boot-iq', type=Path, default=BOOT_IQ)
    parser.add_argument('--drop-cmdq', choices=('wait', 'fence'))
    scenarios = (realtime, nr3d, iq_files, frame_mode, kernel_3a,
                 af_dispatch, surfaces, irq_path, recover, late_mload, apex, writer_units, dma_unwind, dma_panic)
    parser.add_argument('--scenario', choices=[scenario.__name__ for scenario in scenarios])
    args = parser.parse_args()
    steps = []
    iq, boot_iq = args.iq_file.read_bytes(), args.boot_iq.read_bytes()
    for scenario in scenarios:
        if args.scenario and args.scenario != scenario.__name__:
            continue
        w = IspWorld(args.vendor, iq, mutation=args.drop_cmdq)
        for step in scenario(w, boot_iq):
            steps.append({'scenario': scenario.__name__, **step})
            print(f"{scenario.__name__}/{step['step']}: {step['ret']!r}"[:200], flush=True)
    if args.trace:
        if args.trace.suffix == '.gz':
            with gzip.open(args.trace, 'wt') as out:
                json.dump(steps, out, separators=(',', ':'))
                out.write('\n')
        else:
            args.trace.write_text(json.dumps(steps, separators=(',', ':')) + '\n')
    print(f'{len(steps)} vendor steps passed')


if __name__ == '__main__':
    main()
