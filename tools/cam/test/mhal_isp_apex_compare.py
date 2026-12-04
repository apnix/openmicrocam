#!/usr/bin/env python3
"""Compare the kernel ISP numerical adapters against the stock ARM32 module.

Usage: python3 mhal_isp_apex_compare.py [--ours KO] [--vendor KO]
"""

import argparse
from itertools import pairwise, product
from pathlib import Path
import random
import struct

from elftools.elf.elffile import ELFFile

from isp_world import OURS, IspWorld, VENDOR, check, words

U32_MAX = 0xffffffff
EV = 1 << 14
STOCK_LOG_OFFSET = 0x81b4
# The helpers whose names are ours.
OUR_NAMES = {'LumxBASE2Log': 'isp_apex_exp2', 'ISO2SVXBASE': 'isp_apex_iso_to_sv', 'AE_Plain2Apex': 'isp_apex_from_plain'}


def nearby(points):
    return {n & U32_MAX for point in points for n in range(point - 2, point + 3)}


def scalar_cases(log):
    random_words = random.Random(0x3a)
    sample = {random_words.getrandbits(32) for _ in range(128)}
    midpoints = [(left + right) // 2 for left, right in pairwise(log[:1001])]
    cases = {
        'LumxBASE2Log': nearby([*midpoints, log[1000], (1 << 31) + log[1000]]),
        'AVXBASE2FNX10': nearby(2 * (point - log[10]) for point in midpoints[9:]),
        'USEC2TVXBASE': nearby([0, 1000, 8333, 10000, 100000, 1000000, 200000000]),
        'TV2USEC': nearby([0, log[10], log[100], log[1000], 326559, (1 << 31) + 326559]),
        'GAIN2SVXBASE': nearby([(iso * 1024 - 512) // 100
                               for iso in (0, 1, 1000, 1001, 10000, 10001, 100000, 100001)]
                              + [(1 << 32) // 100]),
        'ISO2SVXBASE': nearby([0, 1000, 10000, 100000, 20000000, 200000000]),
        'SV2GAIN': nearby([0, EV, -26933, log[1000] - 26933, 217706 - 26933, 272132 - 26933]),
    }
    for name, values in cases.items():
        for value in sorted(values | sample):
            yield name, (value,)


def compare_module(stock, ours, log):
    checks = 0

    def equal(actual, expected, label):
        nonlocal checks
        check(actual, expected, label)
        checks += 1

    def invoke(world, name, args):
        return world.call(OUR_NAMES.get(name, name) if world is ours else name, args, limit=100_000)

    def compare_call(name, args):
        equal(invoke(ours, name, args), invoke(stock, name, args), f'{name}{args}')

    for index, value in enumerate(log):
        equal(invoke(ours, 'isp_apex_log2', (index,)), value, f'log table[{index}]')
    for name, args in scalar_cases(log):
        compare_call(name, args)

    pair = [world.ko.alloc(bytes(8)) for world in (stock, ours)]
    values = (-(1 << 31), -1, 0, 1, (1 << 31) - 1)
    for left, right in product(values, repeat=2):
        for world, ptr in zip((stock, ours), pair):
            world.ko.write(ptr, words(left, right))
        equal(invoke(ours, 'compare', (pair[1], pair[1] + 4)),
              invoke(stock, 'compare', (pair[0], pair[0] + 4)), f'compare({left}, {right})')

    record = [world.ko.alloc(bytes(48)) for world in (stock, ours)]

    def compare_record(name, data):
        results = []
        for world, ptr in zip((stock, ours), record):
            world.ko.write(ptr, data)
            status = invoke(world, name, (ptr,))
            payload = world.ko.read(ptr, len(data))
            results.append(payload if name == 'AE_Plain2Apex' else (status, payload))
        equal(results[1], results[0], f'{name}({data.hex()})')

    for i in range(1001):
        data = struct.pack('<HHIII', i, 0xa5a5, i * 133, i * 293, (i - 5) & U32_MAX)
        compare_record('AE_Plain2Apex', data + bytes([0x5a]) * 24)
    compare_record('AE_Plain2Apex', struct.pack('<HHIII', 65535, 0xa5a5, 0, 0, 100) + bytes(24))
    return checks


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--vendor', type=Path, default=VENDOR)
    parser.add_argument('--ours', type=Path, default=OURS, help='our full mhal.ko')
    args = parser.parse_args()

    with args.vendor.open('rb') as file:
        data = ELFFile(file).get_section_by_name('.rodata').data()
        log = struct.unpack_from('<2561I', data, STOCK_LOG_OFFSET)
    stock = IspWorld(args.vendor, b'')
    checks = compare_module(stock, IspWorld(args.ours, b''), log)
    print(f'{args.ours.name}: {checks}/{checks} differential checks passed')


if __name__ == '__main__':
    main()
