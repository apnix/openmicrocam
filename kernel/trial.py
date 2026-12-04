#!/usr/bin/env python3
"""The trial image of our kernel and the microSD card that boots it once.

usage: trial.py image ZIMAGE DTB SYSTEM_MAP OUT [KIND]   (run by kernel/build.sh; KIND: trial, release, rescue)
       trial.py card IMAGE [--watchdog S] [--mark HEX]
       trial.py rehearsal IMAGE SET [--watchdog S] [--mark HEX]
       trial.py log-region
       trial.py rehearsal-span
  image     OUT = the legacy uImage header the stock U-Boot's bootm reads, then the zImage with the DTB appended. The
            header says what the payload is: a kernel, not compressed (the zImage unpacks itself); U-Boot leaves it
            where the card's script loads it and enters it there. Checks the RAM the boot takes against the stock
            U-Boot's (below) and stops when it does not fit.
  card      into work/card/trial, emptied first, the files for the root of a FAT32 microSD card: TRIAL.IMG (the image),
            the script H161X.bin the stock U-Boot runs at power-on, DONE.BIN, and ATTEMPT.TXT with the attempt's mark.
            The script makes itself inert first (tools/install/install.py: DONE.BIN written over it), writes the
            attempt block, arms the watchdog for S seconds (default 60), loads TRIAL.IMG and boots it. A boot that
            does not start (no file, a bad CRC) comes back to the script, which disarms the watchdog, marks the attempt
            block and lets U-Boot boot the flash's kernel. The trial kernel feeds nothing, so the watchdog resets the
            camera S seconds after the script armed it and the stock kernel boots from the flash. Its camera log
            (`cam log --prev`) holds the trial's lines as the previous boot's: the trial kernel writes the log from
            its first line (the log built in, started from the command line), «trial: … at /init, attempt MARK» when
            it gets there; the attempt block (busybox devmem at the log's start + 0x800) holds the magic «OMCT», the
            mark and 0, or «BTMF» when the boot did not start.
  rehearsal the card of the release set's rehearsal, into
            work/card/rehearsal: as `card`, IMAGE the rehearsal image (build.sh DIR release), and the set's rootfs,
            miservice and customer images, which the script loads into RAM at the media heap's top before the kernel
  rehearsal-span  the defines of that span for the rehearsal's device tree (build.sh)
  log-region  the camera's log, BASE SIZE: from 0x20000000 + the LX_MEM camera/install.sh gives Linux to the DRAM's top
The RAM of a trial boot, as the stock U-Boot sets it up (docs/firmware/components/uboot.md §2.3): the ATAGs at
0x20000000 (the kernel ignores them), the image at 0x22000000, U-Boot itself at 0x23E00000 with its 4 MiB malloc arena
below it; the zImage unpacks the kernel to 0x20008000 (the start of the DRAM's first 128 MiB + 0x8000) in place.
"""
import os, re, secrets, shutil, struct, sys, time, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(REPO, 'tools', 'install'))
import install  # noqa: E402  the card's one-boot mechanism
import release  # noqa: E402  the regions' sizes

DRAM = 0x20000000
DRAM_TOP = 0x30000000            # 256 MiB
LOAD = 0x22000000                # where the script loads the image, as the stock bootcmd loads the KERNEL partition
KERNEL = DRAM + 0x8000           # where the zImage unpacks the kernel (AUTO_ZRELADDR)
UBOOT_FREE_END = 0x23E00000 - (4 << 20) - 0x1000  # U-Boot's code, below it its malloc arena and environment
HEADER = 64
WDT = 0x1F006000                 # the watchdog, PM bank 0x30: register n at WDT + 4n (kernel-drivers.md §2.5)
WDT_HZ = 12_000_000
ATTEMPT = 0x800                  # the attempt block's offset in the camera log's head block (unused by the ring)
MAGIC, FAILED = 0x4F4D4354, 0x42544D46  # "OMCT", "BTMF"
IMAGE_NAME = 'TRIAL.IMG'
# the rehearsal's images, each its region's size, from the bottom of the span up to the logo (camera.dts: 0x2F700000)
LOGO = 0x2F700000
REHEARSAL = [('rootfs', 'ROOTFS.IMG'), ('miservice', 'MISERVIC.IMG'), ('customer', 'CUSTOMER.IMG')]
CARD_DIR = os.path.join(install.CARD, 'trial')


def log_base():
    m = re.search(r'^LX_OURS=(0x[0-9a-fA-F]+)', open(os.path.join(REPO, 'camera', 'install.sh')).read(), re.M)
    return DRAM + int(m.group(1), 16)


def symbol(system_map, name):
    for line in open(system_map):
        addr, _, sym = line.split()
        if sym == name:
            return int(addr, 16)
    sys.exit(f'trial: no {name} in {system_map}')


def cmd_image(zimage, dtb, system_map, out, kind='trial'):
    payload = open(zimage, 'rb').read() + open(dtb, 'rb').read()
    version = re.search(rb'Linux version (\S+)', open(os.path.join(os.path.dirname(system_map), 'vmlinux'), 'rb').read())
    name = f'Linux {version.group(1).decode()} {kind}'.encode()[:31]
    entry = LOAD + HEADER        # U-Boot enters the zImage where it lies ("XIP"): load == the payload's address
    # the header's time: the source's date (build.sh), so the same sources give the same bytes
    stamp = int(os.environ.get('SOURCE_DATE_EPOCH', '0'))
    fields = [0x27051956, 0, stamp, len(payload), entry, entry, zlib.crc32(payload), 5, 2, 2, 0]  # Linux, ARM, kernel, none
    head = struct.pack('>7I4B32s', *fields, name)
    head = struct.pack('>7I4B32s', *fields[:1], zlib.crc32(head), *fields[2:], name)
    kernel_end = KERNEL + symbol(system_map, '_end') - symbol(system_map, '_text')
    image_end = LOAD + HEADER + len(payload)
    print(f'trial image {out}: {HEADER + len(payload)} B, header: kernel, not compressed, load = entry = {entry:#x}, '
          f'"{name.decode()}"')
    print(f'  RAM: kernel {KERNEL:#x}-{kernel_end:#x} (unpacked, with its bss), image {LOAD:#x}-{image_end:#x}, '
          f'U-Boot\'s own from {UBOOT_FREE_END:#x}; the DTB at {entry + len(payload) - os.path.getsize(dtb):#x}')
    if kernel_end > LOAD:
        sys.exit('trial: the unpacked kernel would reach the image: the zImage would move itself first')
    if image_end > UBOOT_FREE_END:
        sys.exit('trial: the image would reach U-Boot\'s memory')
    if log_base() > DRAM_TOP - (64 << 10):
        sys.exit('trial: the camera log has no room above Linux')
    with open(out, 'wb') as f:
        f.write(head + payload)
    return 0


def rehearsal_span():
    """(region, card name, base, length) of each rehearsal image; the span's base first."""
    base = LOGO - sum(release.REGIONS[r][1] for r, _ in REHEARSAL)
    out, at = [], base
    for r, name in REHEARSAL:
        out.append((r, name, at, release.REGIONS[r][1]))
        at += release.REGIONS[r][1]
    return base, out


def wdt(reg, v):
    return f'mw.w {WDT + 4 * reg:#x} {v:#x}'


def watchdog_arm(seconds):
    """U-Boot lines that arm the watchdog: stopped, the pre-reset period, cleared, then the period, its high half
    first: a period is live as soon as it is not 0, and the low half alone (a few ms) resets the camera before U-Boot
    reaches the next line."""
    ticks = seconds * WDT_HZ
    if not (10 <= seconds and ticks < 1 << 32):
        sys.exit('trial: the watchdog takes 10 to 357 s')
    return [wdt(0, 0), wdt(4, 0), wdt(5, 0), wdt(3, 0xFFFF), wdt(0, 1), wdt(5, ticks >> 16), wdt(4, ticks & 0xFFFF)]


def watchdog_stop():
    """Stopped, low half first (the period stays long until it is 0)."""
    return [wdt(0, 0), wdt(4, 0), wdt(5, 0)]


def cmd_card(image, watchdog, mark, set_dir=None):
    data = open(image, 'rb').read()
    if struct.unpack('>I', data[:4])[0] != 0x27051956:
        sys.exit(f'trial: {image} is not a uImage')
    at = log_base() + ATTEMPT
    # the rehearsal's images, each checked against its region, loaded before the kernel
    loads = []
    if set_dir:
        for r, name, base, length in rehearsal_span()[1]:
            if os.path.getsize(os.path.join(set_dir, f'{r}.img')) != length:
                sys.exit(f'trial: {set_dir}/{r}.img is not the {r} region\'s {length} bytes')
            loads.append((r, name, base))
    lines = install.CARD_INERT + [
        f'mw.l {at:#x} {MAGIC:#x}', f'mw.l {at + 4:#x} {mark:#x}', f'mw.l {at + 8:#x} 0x0'] + watchdog_arm(watchdog) + [
        f'fatload mmc 0 {base:#x} {name}' for _, name, base in loads] + [
        f'mw.l {LOAD:#x} 0x0',      # a missing file must not leave an older image in RAM bootable
        f'fatload mmc 0 {LOAD:#x} {IMAGE_NAME}', f'bootm {LOAD:#x}',
        # bootm came back: the trial did not start; the watchdog stopped, the flash's kernel boots
        ] + watchdog_stop() + [f'mw.l {at + 8:#x} {FAILED:#x}']
    d = install.card_folder('rehearsal' if set_dir else 'trial', lines)
    shutil.copy(image, os.path.join(d, IMAGE_NAME))
    for r, name, _ in loads:
        shutil.copy(os.path.join(set_dir, f'{r}.img'), os.path.join(d, name))
    with open(os.path.join(d, 'ATTEMPT.TXT'), 'w') as f:
        f.write(f'{mark:#010x} {time.strftime("%Y-%m-%d %H:%M:%S")} {os.path.basename(image)} watchdog {watchdog} s\n')
    print(f'in {install.rel(d)}: {IMAGE_NAME}, {"".join(n + ", " for _, n, _ in loads)}{install.CARD_TRIGGER}, '
          f'{install.CARD_DONE}, ATTEMPT.TXT; attempt '
          f'{mark:#010x}, the watchdog resets the camera {watchdog} s after the script arms it')
    print(f'copy {install.rel(d)} onto the card')
    return 0


def main():
    a = sys.argv[1:]
    if a[:1] == ['image'] and len(a) in (5, 6):
        return cmd_image(*a[1:])
    if a[:1] in (['card'], ['rehearsal']) and len(a) >= 2 + (a[0] == 'rehearsal'):
        watchdog, mark = 60, secrets.randbits(32) | 1
        set_dir = a[2] if a[0] == 'rehearsal' else None
        rest = a[2 + (a[0] == 'rehearsal'):]
        while rest:
            if rest[0] == '--watchdog' and len(rest) > 1:
                watchdog = int(rest[1])
            elif rest[0] == '--mark' and len(rest) > 1:
                mark = int(rest[1], 16)
            else:
                break
            rest = rest[2:]
        if not rest:
            return cmd_card(a[1], watchdog, mark, set_dir)
    if a == ['rehearsal-span']:
        base, images = rehearsal_span()
        print(' '.join([f'-DSPAN_BASE={base:#x}'] + [f'-D{r.upper()}_BASE={b:#x} -D{r.upper()}_LEN={n:#x}'
                                                     for r, _, b, n in images]))
        return 0
    if a == ['log-region']:
        print(f'{log_base():#x} {DRAM_TOP - log_base():#x}')
        return 0
    sys.exit(__doc__.split('\n  image')[0])


if __name__ == '__main__':
    sys.exit(main())
