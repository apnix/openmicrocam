#!/usr/bin/env python3
"""The boot hook's trial set on the laptop: camera/boot-hook.sh, camera/app-start.sh and a demo.sh patched by
camera/install.sh boot in a sandbox (bwrap) whose /customer is the flash, /dev/watchdog0 a FIFO read by a model of the
hardware watchdog (armed at its first feed, a reset when nothing feeds it for its 10 s, single-open), and insmod, sleep
and reboot stubs; time runs at SCALE seconds a camera second.
Every boot loads the camera's log first. Cases: a trial with our early drivers that boots and is confirmed; one that is not confirmed; one that hangs in our
EHCI's load and one that hangs after the hand-over, each followed by the next power-on without SD card or laptop; our SD
driver that does not load; a watchdog that does not open; a card with MICROCAM-STOCK; a USB trial (usb.try) that the laptop
configures and one it does not.
usage: tools/cam/test/boottrial.py   (needs bwrap, busybox, dash; exit 1 on a failed check)
The shell is dash: this busybox runs its own applets before PATH, so `command insmod` would miss the stub; the
camera's busybox ash and dash share the syntax the hook uses.
"""
import lzma, os, select, shutil, stat, subprocess, sys, tempfile, threading, time
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
SCALE = 0.03            # wall seconds per camera second
HW_TIMEOUT = 10         # the driver's default timeout, camera seconds (kernel-drivers.md §2.5.2)
EARLY = {"ehci": "ehci-hcd.ko", "sdmmc": "kdrv_sdmmc.ko", "sata": "mdrv-sata-host.ko"}
MODS = "/config/modules/4.9.227"
DEMO = [f"insmod {MODS}/{m}" for m in ("usb-common.ko", "usbcore.ko", "ehci-hcd.ko", "mmc_core.ko", "kdrv_sdmmc.ko",
        "mdrv-sata-host.ko", "udc-msb250x.ko", "mhal.ko", "mi_common.ko", "mi_sys.ko cmdQBufSize=3072 logBufSize=256",
        "fbdev.ko default_config_path_file=/config/fbdev.ini", "gc8613_MIPI.ko chmap=1 lane_num=4")] + \
       ["mdev -s", "/etc/fw_setenv SdUpgradeImage H161X.bin", "./customer/prog_uvc -H -A 0 -a 0 -q &"]
STUBS = {
    "insmod": '''echo "@insmod $*" > /dev/kmsg; b=${1##*/}
[ -e /lab/hang.$b ] && while :; do /bin/busybox sleep 1000; done
[ -e /lab/fail.$b ] && exit 1; exit 0''',
    "sleep": 'exec /bin/busybox usleep $(( $1 * %d ))' % int(SCALE * 1e6),
    "usleep": 'exec /bin/busybox usleep $(( $1 * %d / 1000000 ))' % int(SCALE * 1e6),
    "reboot": 'echo "@reboot $*" > /dev/kmsg; while :; do /bin/busybox sleep 1000; done',
    "sync": "", "mdev": "", "rmmod": "", "ifconfig": "", "route": "", "mount": "", "lsmod": "",
}
MICROCAMD = '''#!/bin/sh
echo "@microcamd start" > /dev/kmsg
exec 3>/dev/watchdog0
while :; do echo M >&3; sleep 2; done
'''


class Machine:
    """One camera: the flash persists across its boots; RAM (/tmp) and the watchdog do not."""

    def __init__(self, root):
        self.root = Path(root)
        self.flash = self.root / "customer"
        self.lab = self.root / "lab"
        for d in ("customer/microcam/next", "customer/fast", "lab"):
            (self.root / d).mkdir(parents=True, exist_ok=True)
        mc = self.flash / "microcam"
        for f in ("boot-hook.sh", "app-start.sh", "udc-insmod.sh"):
            shutil.copy(REPO / "camera" / f, mc / f)
        (self.root / "demo.src").write_text("echo 4 > /proc/sys/kernel/printk\n" + "\n".join(DEMO) + "\n")
        subprocess.run(["sh", str(REPO / "camera/install.sh"), "patch-demo", str(self.root / "demo.src"),
                        str(self.flash / "demo.sh")], check=True, capture_output=True)
        (mc / "microcamd.xz").write_bytes(lzma.compress(MICROCAMD.encode(), check=lzma.CHECK_CRC32))
        for f in ("config.toml", "policy.toml", "microcam_log.ko", "microcam_common.ko", "microcam_sys.ko"):
            (mc / f).write_text("")
        self._exe(mc / "fbhide", "")
        (self.flash / "fast/microcam.ok").write_text("")

    @staticmethod
    def _exe(path, body):
        path.write_text("#!/bin/sh\n" + body + "\n")
        path.chmod(0o755)

    def trial(self, *early):
        for n in early:
            (self.flash / f"microcam/next/microcam_{n}.ko").write_text("")
        (self.flash / "fast/next.try").write_text("")

    def boot(self, until, wd_mode=0o600, confirm=False, stock_card=False, udc="configured"):
        """Power on and run until a reboot, a watchdog reset or `until` camera seconds; returns the boot's record.
        udc: the USB controller's state as the laptop leaves it (/sys/class/udc/*/state)."""
        r = self.root / "rootfs"
        shutil.rmtree(r, ignore_errors=True)
        for d in ("usr", "bin", "stub", "etc", "dev", "tmp", "mnt", "config/modules/4.9.227", "customer", "lab",
                  "proc/sys/kernel", "sys/devices/virtual/mstar/mscl", "sys/class/udc/soc:Sstar-udc"):
            (r / d).mkdir(parents=True)
        os.symlink("usr/lib", r / "lib"); os.symlink("usr/lib64", r / "lib64")
        shutil.copy(shutil.which("busybox"), r / "bin/busybox")
        for a in subprocess.run([r / "bin/busybox", "--list"], capture_output=True, text=True).stdout.split():
            if not (r / "bin" / a).exists():
                os.symlink("busybox", r / "bin" / a)
        (r / "bin/sh").unlink(); os.symlink("/usr/bin/dash", r / "bin/sh")
        for n, body in STUBS.items():
            self._exe(r / "stub" / n, body)
        self._exe(r / "etc/fw_printenv", "echo SdUpgradeImage=H161X.bin")
        self._exe(r / "etc/fw_setenv", "")
        for k in ("panic_on_oops", "softlockup_panic", "panic", "printk"):
            (r / "proc/sys/kernel" / k).write_text("0\n")
        (r / "proc/cmdline").write_text("console=ttyS0 LX_MEM=0xff00000\n")
        (r / "proc/mounts").write_text("/dev/mmcblk0p1 /mnt vfat rw 0 0\n" if stock_card else "")
        if stock_card:
            (r / "dev/mmcblk0").write_text(""); (r / "mnt/MICROCAM-STOCK").write_text("")
        (r / "sys/devices/virtual/mstar/mscl/clk").write_text("")
        (r / "sys/class/udc/soc:Sstar-udc/state").write_text(udc + "\n")
        os.mkfifo(r / "dev/kmsg"); os.mkfifo(r / "dev/watchdog0")
        # the readers open first: a writer's open blocks until a reader is there
        kmsg = os.open(r / "dev/kmsg", os.O_RDONLY | os.O_NONBLOCK)
        kmsg_w = os.open(r / "dev/kmsg", os.O_WRONLY)       # holds the FIFO open: no EOF between writers
        wd = os.open(r / "dev/watchdog0", os.O_RDONLY | os.O_NONBLOCK)
        os.chmod(r / "dev/watchdog0", wd_mode)
        cmd = ["bwrap", "--bind", r, "/", "--ro-bind", "/usr", "/usr", "--dev-bind", "/dev/null", "/dev/null",
               "--bind", self.flash, "/customer", "--ro-bind", self.lab, "/lab", "--unshare-pid", "--die-with-parent",
               "--clearenv", "--setenv", "PATH", "/stub:/bin", "--chdir", "/",
               # init goes on after demo.sh, as on the camera
               "/bin/sh", "-c", "/bin/sh /customer/demo.sh; while :; do /bin/busybox sleep 1000; done"]
        t0 = time.monotonic()
        p = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        out = []
        threading.Thread(target=lambda: out.extend(p.stdout), daemon=True).start()
        ev, buf = [], b""                 # (camera s, kind, text): log, feed, close
        writers, last_feed, end = 0, None, None
        while end is None:
            now = (time.monotonic() - t0) / SCALE
            rd, _, _ = select.select([wd, kmsg], [], [], 0.003)
            if wd in rd:                  # the watchdog's bytes first: they were written before any line read with them
                data = os.read(wd, 4096)
                if data:
                    for c in data.decode().replace("\n", ""):
                        kind = "feeder" if c == "." else "microcamd"
                        if writers == 0 or (ev and ev[-1][1] == "close"):
                            ev.append((now, "open", kind))
                        writers = 1
                        ev.append((now, "feed", kind)); last_feed = now
                elif writers:
                    ev.append((now, "close", "")); writers = 0
                else:
                    time.sleep(0.003)    # no writer: the FIFO reads as EOF until one opens
            if kmsg in rd:
                buf += os.read(kmsg, 65536)
                *lines, buf = buf.split(b"\n")
                for ln in lines:
                    ev.append((now, "log", ln.decode()))
                    if confirm and ln.startswith(b"@microcamd start"):
                        (r / "tmp/microcam-next.ok").write_text("")
                    if ln.startswith(b"@reboot"):
                        end = "reboot"
            if last_feed is not None and now - last_feed > HW_TIMEOUT:
                end = "reset"
            elif now > until:
                end = "running"
        p.kill(); p.wait()
        for fd in (kmsg, kmsg_w, wd):
            os.close(fd)
        return Boot(end, (time.monotonic() - t0) / SCALE, ev, b"".join(out).decode(errors="replace"))


class Boot:
    def __init__(self, end, length, ev, out):
        self.end, self.length, self.ev, self.out = end, length, ev, out

    def logs(self, pre=""):
        return [(t, x) for t, k, x in self.ev if k == "log" and x.startswith(pre)]

    def first(self, kind, data=None):
        return next((t for t, k, x in self.ev if k == kind and (data is None or x == data)), None)

    def insmods(self):
        return [x.split()[1] for _, x in self.logs("@insmod ")]

    def early(self):
        """The early drivers' files, in load order."""
        names = {v for v in EARLY.values()} | {f"microcam_{n}.ko" for n in EARLY}
        return [m for m in self.insmods() if m.rsplit("/", 1)[-1] in names]


class Checks:
    def __init__(self):
        self.n = self.ok = 0
        self.lock = threading.Lock()
        self.lines = {}

    def __call__(self, case, what, cond, detail=""):
        with self.lock:
            self.n += 1; self.ok += bool(cond)
            self.lines.setdefault(case, []).append(f"  {'ok  ' if cond else 'FAIL'} {what}" + (f" ({detail})" if detail else ""))


def ours(n):
    return f"/customer/microcam/next/microcam_{n}.ko"


def vendor(n):
    return f"{MODS}/{EARLY[n]}"


def log_first(c, case, b):
    """The camera's log is the boot's first module, before the vendor's and the early drivers."""
    m = b.insmods()
    c(case, "the camera's log loads first", bool(m) and m[0] == "/customer/microcam/microcam_log.ko", m[:2])


def handover(c, case, b):
    """The feeder closes the device before microcamd opens it, and microcamd's first feed comes within the timeout."""
    close = b.first("close")
    m_open = b.first("feed", "microcamd")
    c(case, "the feeder closes the watchdog before microcamd opens it (one opener at a time)",
      close is not None and m_open is not None and close <= m_open,
      f"close {close and round(close, 1)} s, microcamd {m_open and round(m_open, 1)} s")
    feeds = [t for t, k, x in b.ev if k == "feed" and x == "feeder"]
    gap = m_open - feeds[-1] if feeds and m_open else None
    c(case, "no feed missing longer than the timeout across the hand-over", gap is not None and gap < HW_TIMEOUT,
      f"{gap:.2f} s on the laptop" if gap is not None else "")


def next_power_on(c, case, m):
    """The power-on after a failed trial, with no SD card and no laptop: the usual set."""
    b = m.boot(until=260)
    log_first(c, case + " / next power-on", b)
    c(case, "next power-on: next.try gone", not (m.flash / "fast/next.try").exists())
    c(case, "next power-on: the vendor's early drivers", b.early() == [vendor(n) for n in ("ehci", "sdmmc", "sata")], b.early())
    c(case, "next power-on: no trial (no feeder, no step, no reboot timer)", b.first("open", "feeder") is None and b.end == "running",
      f"ended: {b.end}")
    c(case, "next power-on: microcamd runs and feeds", b.first("open", "microcamd") is not None)


def case_confirmed(c):
    k = "trial with ours, confirmed by the laptop"
    m = Machine(tempfile.mkdtemp(dir=WORK)); m.trial("ehci", "sdmmc", "sata")
    b = m.boot(until=270, confirm=True)
    c(k, "next.try consumed", not (m.flash / "fast/next.try").exists())
    c(k, "our three early drivers from the trial set", b.early() == [ours(n) for n in ("ehci", "sdmmc", "sata")], b.early())
    first_early = next((t for t, x in b.logs("@insmod ") if "microcam_ehci" in x), None)
    wd = b.first("open", "feeder")
    c(k, "the watchdog open before the first early driver", wd is not None and first_early is not None and wd <= first_early)
    log_first(c, k, b)
    log_at = next((t for t, x in b.logs("@insmod ") if "microcam_log" in x), None)
    c(k, "the watchdog open before the camera's log loads", wd is not None and log_at is not None and wd <= log_at)
    c(k, "the camera's log says ours loaded", all(b.logs(f"<6>microcam-boot: early {n} ours") for n in EARLY))
    handover(c, k, b)
    c(k, "no reboot and no reset past 240 s once confirmed", b.end == "running", f"ended: {b.end} at {b.length:.0f} s")


def case_unconfirmed(c):
    k = "trial with ours, not confirmed (no laptop)"
    m = Machine(tempfile.mkdtemp(dir=WORK)); m.trial("ehci", "sdmmc", "sata")
    b = m.boot(until=300)
    c(k, "reboot at 240 s", b.end == "reboot" and 235 < b.length < 255, f"{b.end} at {b.length:.0f} s")
    handover(c, k, b)
    next_power_on(c, k, m)


def case_hang_early(c):
    k = "trial hangs in our EHCI's load"
    m = Machine(tempfile.mkdtemp(dir=WORK)); m.trial("ehci", "sdmmc", "sata")
    (m.lab / "hang.microcam_ehci.ko").write_text("")
    b = m.boot(until=300)
    hang = next((t for t, x in b.logs("@insmod ") if "microcam_ehci" in x), None)
    feeds = [t for t, k_, x in b.ev if k_ == "feed"]
    c(k, "the watchdog resets the camera", b.end == "reset", f"{b.end} at {b.length:.0f} s")
    c(k, "feeding stops 30 s into the stuck step", hang is not None and feeds and 28 < feeds[-1] - hang < 40,
      f"{feeds[-1] - hang:.1f} s" if hang is not None and feeds else "")
    c(k, "the camera's log names the stuck step", any("ehci-hcd.ko stuck 30 s" in x for _, x in b.logs("<3>microcam-boot: step")))
    next_power_on(c, k, m)


def case_hang_handover(c):
    k = "trial hangs after the hand-over (the gadget's load)"
    m = Machine(tempfile.mkdtemp(dir=WORK)); m.trial("ehci", "sdmmc", "sata")
    (m.lab / "hang.usb_f_mass_storage.ko").write_text("")
    b = m.boot(until=300)
    close = b.first("close")
    fed = [t for t, k_, x in b.ev if k_ == "feed"]
    c(k, "the watchdog resets the camera 10 s after the feeder's last feed, microcamd never started",
      b.end == "reset" and close is not None and b.first("open", "microcamd") is None and fed and HW_TIMEOUT <= b.length - fed[-1] < HW_TIMEOUT + 2,
      f"{b.end} at {b.length:.1f} s, last feed {fed and round(fed[-1], 1)} s")
    (m.lab / "hang.usb_f_mass_storage.ko").unlink()   # the hang came with the trial set
    next_power_on(c, k, m)


def case_ours_fails(c):
    k = "our SD driver does not load"
    m = Machine(tempfile.mkdtemp(dir=WORK)); m.trial("ehci", "sdmmc", "sata")
    (m.lab / "fail.microcam_sdmmc.ko").write_text("")
    b = m.boot(until=30, confirm=True)
    c(k, "the vendor's SD driver loads after ours", b.early() == [ours("ehci"), ours("sdmmc"), vendor("sdmmc"), ours("sata")], b.early())
    c(k, "the camera's log says so", bool(b.logs("<3>microcam-boot: early sdmmc ours did not load")))
    c(k, "the boot goes on to microcamd", b.first("open", "microcamd") is not None and b.end == "running", b.end)


def case_no_watchdog(c):
    k = "the watchdog does not open"
    m = Machine(tempfile.mkdtemp(dir=WORK)); m.trial("ehci", "sdmmc", "sata")
    b = m.boot(until=30, wd_mode=0)
    c(k, "the vendor's early drivers", b.early() == [vendor(n) for n in ("ehci", "sdmmc", "sata")], b.early())
    c(k, "the camera's log says so", bool(b.logs("<3>microcam-boot: watchdog not open")))


def case_stock_card(c):
    k = "a card with MICROCAM-STOCK"
    m = Machine(tempfile.mkdtemp(dir=WORK))
    b = m.boot(until=30, stock_card=True)
    log_first(c, k, b)
    rest = b.insmods()[1:]
    c(k, "every other module the vendor's", rest and all(x.startswith(MODS + "/") for x in rest),
      [x for x in rest if not x.startswith(MODS + "/")])
    c(k, "no microcamd", b.first("open", "microcamd") is None and not b.logs("@microcamd"))


def case_usb_trial(c):
    """usb.try: the trial's late check counts USB as up only when the laptop configured the device; a gadget whose bind
    failed is loaded and usb0 has its address all the same (2026-12-03, the public branch on the vendor's controller)."""
    for udc, up in (("configured", True), ("not attached", False)):
        k = f"USB trial, the laptop {'configures the device' if up else 'does not see the device'}"
        m = Machine(tempfile.mkdtemp(dir=WORK))
        (m.flash / "fast/usb.try").write_text("")
        for f in ("udc-msb250x.try.ko", "g_webcam.try.ko"):
            (m.flash / "microcam" / f).write_text("")
        b = m.boot(until=160, udc=udc)
        log = m.flash / "fast/trial.log"
        c(k, "usb.try consumed, the trial modules loaded",
          not (m.flash / "fast/usb.try").exists() and {"/customer/microcam/udc-msb250x.try.ko",
                                                     "/customer/microcam/g_webcam.try.ko"} <= set(b.insmods()))
        start = b.first("feed", "microcamd")
        if up:
            c(k, "no reboot, the trial's check says ok", b.end == "running" and log.exists() and log.read_text() == "ok\n",
              f"{b.end}, {log.exists() and log.read_text().strip()}")
        else:
            c(k, "reboot 100 s after microcamd's start, the check names the cause",
              b.end == "reboot" and start is not None and 95 < b.length - start < 110 and log.exists()
              and "not configured" in log.read_text(),
              f"{b.end} at {b.length:.0f} s, microcamd at {start and round(start)} s, {log.exists() and log.read_text().strip()}")


WORK = None


def main():
    global WORK
    for tool in ("bwrap", "busybox", "dash"):
        if not shutil.which(tool):
            sys.exit(f"boottrial: needs {tool}")
    WORK = tempfile.mkdtemp(prefix="boottrial-", dir=os.environ.get("TMPDIR"))
    c = Checks()
    cases = (case_confirmed, case_unconfirmed, case_hang_early, case_hang_handover, case_ours_fails, case_no_watchdog, case_stock_card,
             case_usb_trial)
    th = [threading.Thread(target=f, args=(c,)) for f in cases]
    for t in th: t.start()
    for t in th: t.join()
    for case, lines in c.lines.items():
        print(case); print("\n".join(lines))
    print(f"boottrial: {c.ok} of {c.n} checks pass")
    shutil.rmtree(WORK, ignore_errors=True)
    sys.exit(0 if c.ok == c.n else 1)


if __name__ == "__main__":
    main()
