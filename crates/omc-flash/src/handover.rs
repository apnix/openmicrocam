//! The hand-over: the running system (4.9 stock or 0.9.x, or 1.0) leaves, and omc-flash becomes PID 1 with no flash
//! mounted, by busybox init's `restart` action.
//!
//! `prepare` takes the lock and the job's tmpfs; `handover` makes every other change through one record and, after the
//! acknowledgement, sends init SIGQUIT; init kills every process and execs `pid1`, which reopens the watchdog, reaps,
//! pivots into the tmpfs and unmounts the old tree, then runs the job named in the job's `pid1` file. An exit before
//! the first SIGHUP undoes the record in reverse; an exit after it ends in the restart, since nothing short of a new
//! boot proves init's reloaded table gone.
//!
//! The test options (the job's `test` file, words): no-sighup, sighup-late, fail-after-sighup, ack-silent,
//! fail-after-ack, pid1-no-watchdog, umount-fails; and OMC_FAULT=…, OMC_TRACE=… (step.rs) for the job PID 1 runs.

use crate::card::Card;
use crate::fsx;
use crate::set::Set;
use crate::step::{self, say};
use std::ffi::CString;
use std::io::Write;
use std::path::Path;
use std::time::{Duration, Instant};

pub const LOCK: &str = "/tmp/omc.lock";
pub const WORK: &str = "/tmp/omc";
pub const JOB: &str = "/tmp/omc/job";
const RECORD: &str = "/tmp/omc.lock/record";
/// The applications the system runs, each stopped before the watchdog is taken: microcamd holds it on 0.9.x and 1.0.
const APPS: [&str; 2] = ["microcamd", "prog_uvc"];
const ACK_WAIT: Duration = Duration::from_secs(10);
const APP_STOP: Duration = Duration::from_secs(20);
const CARD_WAIT: Duration = Duration::from_secs(120);
/// PID 1's bound for the watchdog's reopen, the reaping and each unmount.
const PID1_WAIT: Duration = Duration::from_secs(10);
const REFUSED: i32 = 10;

fn c(s: &str) -> CString {
    CString::new(s).expect("no NUL in a path")
}

fn os(r: libc::c_int, what: &str) -> Result<(), String> {
    if r == 0 {
        Ok(())
    } else {
        Err(format!("{what}: {}", std::io::Error::last_os_error()))
    }
}

pub fn test(opt: &str) -> bool {
    let jobs = [Path::new(JOB).join("test"), Path::new("/job/test").into()];
    jobs.iter()
        .any(|p| std::fs::read_to_string(p).is_ok_and(|t| t.split_whitespace().any(|w| w == opt)))
}

/// The job's `test` words OMC_FAULT=… and OMC_TRACE=… set for this process (step.rs reads them at its first call).
pub fn test_env() {
    for p in [Path::new(JOB).join("test"), Path::new("/job/test").into()] {
        for w in std::fs::read_to_string(p).unwrap_or_default().split_whitespace() {
            if let Some((k @ ("OMC_FAULT" | "OMC_TRACE"), v)) = w.split_once('=') {
                say(&format!("test: {k}={v}"));
                std::env::set_var(k, v);
            }
        }
    }
}

/// Seconds since boot, as the kernel log's stamps count them.
fn now() -> f64 {
    let mut t = libc::timespec {
        tv_sec: 0,
        tv_nsec: 0,
    };
    unsafe { libc::clock_gettime(libc::CLOCK_MONOTONIC, &mut t) };
    t.tv_sec as f64 + t.tv_nsec as f64 / 1e9
}

pub fn restart(why: &str) -> ! {
    say(&format!("restart: {why}"));
    unsafe {
        libc::sync();
        libc::reboot(libc::RB_AUTOBOOT);
    }
    loop {
        std::thread::sleep(Duration::from_secs(3600));
    }
}

fn record(line: &str) {
    let mut f = std::fs::OpenOptions::new()
        .create(true)
        .append(true)
        .open(RECORD)
        .expect("the record in the lock");
    writeln!(f, "{line}").expect("the record written");
}

fn is_mount_point(at: &str) -> bool {
    std::fs::read_to_string("/proc/mounts")
        .is_ok_and(|m| m.lines().any(|l| l.split(' ').nth(1) == Some(at)))
}

/// The record undone in reverse, the lock removed; after a SIGHUP, the restart.
pub fn undo() -> Result<(), String> {
    let text = std::fs::read_to_string(RECORD).unwrap_or_default();
    if text.lines().any(|l| l == "sighup") {
        restart("init may hold the job's table: only a new boot gives the system back");
    }
    let mut errors = Vec::new();
    let card = format!("{WORK}/card");
    if is_mount_point(&card) {
        if let Err(e) = os(unsafe { libc::umount2(c(&card).as_ptr(), 0) }, &card) {
            errors.push(e);
        }
    }
    for line in text.lines().rev() {
        let (kind, arg) = line.split_once(' ').unwrap_or((line, ""));
        let r = match kind {
            "bind" | "tmpfs" => os(unsafe { libc::umount2(c(arg).as_ptr(), 0) }, arg),
            "sysctl" => {
                let (path, old) = arg.split_once(' ').unwrap_or((arg, ""));
                std::fs::write(path, format!("{old}\n")).map_err(|e| format!("{path}: {e}"))
            }
            "dir" => std::fs::remove_dir(arg).map_err(|e| format!("{arg}: {e}")),
            _ => Err(format!("the record's line {line:?}")),
        };
        match r {
            Ok(()) => say(&format!("undone: {line}")),
            Err(e) => errors.push(e),
        }
    }
    if !errors.is_empty() {
        return Err(format!(
            "the undo left: {}; the lock stays",
            errors.join("; ")
        ));
    }
    std::fs::remove_dir_all(LOCK).map_err(|e| format!("{LOCK}: {e}"))?;
    say("the system is as it was: the lock removed");
    Ok(())
}

fn leave(why: String) -> ! {
    say(&why);
    if let Err(e) = undo() {
        say(&e);
    }
    std::process::exit(REFUSED)
}

/// The lock (a second job stops here), the program moved into it, the job's own tmpfs with the job's directory and a
/// copy of the program, from which init runs it.
pub fn prepare() -> ! {
    let exe = std::env::current_exe().expect("the program's path");
    if let Err(e) = std::fs::create_dir(LOCK) {
        let _ = std::fs::remove_file(&exe);
        say(&format!("{LOCK}: {e}: another job holds the camera"));
        std::process::exit(REFUSED)
    }
    let mine = Path::new(LOCK).join("omc-flash");
    if let Err(e) = std::fs::rename(&exe, &mine) {
        leave(format!("{}: {e}", exe.display()))
    }
    // the lock's owner: the name the laptop gave this program, read back when prepare's reply is lost
    let owner = exe.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
    if let Err(e) = std::fs::write(Path::new(LOCK).join("owner"), owner + "\n") {
        leave(format!("{LOCK}/owner: {e}"))
    }
    if !Path::new(WORK).exists() {
        if let Err(e) = std::fs::create_dir(WORK) {
            leave(format!("{WORK}: {e}"))
        }
        record(&format!("dir {WORK}"));
    }
    if let Err(e) = os(
        unsafe {
            libc::mount(
                c("omc").as_ptr(),
                c(WORK).as_ptr(),
                c("tmpfs").as_ptr(),
                0,
                c("mode=0700").as_ptr().cast(),
            )
        },
        WORK,
    ) {
        leave(e)
    }
    record(&format!("tmpfs {WORK}"));
    let copy = Path::new(JOB).join("omc-flash");
    let r = std::fs::create_dir(JOB)
        .and_then(|_| std::fs::copy(&mine, &copy))
        .and_then(|_| {
            use std::os::unix::fs::PermissionsExt;
            std::fs::set_permissions(&copy, std::fs::Permissions::from_mode(0o755))
        });
    if let Err(e) = r {
        leave(format!("{JOB}: {e}"))
    }
    say(&format!("prepared: the lock, {WORK}, {JOB}"));
    std::process::exit(0)
}

/// The processes but this one, init and the kernel's threads: (pid, name).
fn others() -> Vec<(i32, String)> {
    let me = std::process::id() as i32;
    let mut out = Vec::new();
    for e in std::fs::read_dir("/proc").into_iter().flatten().flatten() {
        let Ok(pid) = e.file_name().to_string_lossy().parse::<i32>() else {
            continue;
        };
        let stat = std::fs::read_to_string(e.path().join("stat")).unwrap_or_default();
        let after = stat.rsplit_once(") ").map(|(_, r)| r).unwrap_or("");
        let ppid: i32 = after
            .split(' ')
            .nth(1)
            .and_then(|s| s.parse().ok())
            .unwrap_or(0);
        if pid == me || pid == 1 || pid == 2 || ppid == 2 || stat.is_empty() {
            continue;
        }
        let name = stat
            .split_once(" (")
            .and_then(|(_, r)| r.rsplit_once(") "))
            .map(|(n, _)| n.to_string())
            .unwrap_or_default();
        out.push((pid, name));
    }
    out
}

fn wait_for(limit: Duration, mut done: impl FnMut() -> bool) -> bool {
    let until = Instant::now() + limit;
    loop {
        if done() {
            return true;
        }
        if Instant::now() > until {
            return false;
        }
        std::thread::sleep(Duration::from_millis(100));
    }
}

/// The card hook covered (the stock firmware's mdev runs it), the card's block device waited for, mounted read only
/// and checked inert with the job's set, unmounted again.
fn card_check(card: &Card, set: &Set) -> Result<(), String> {
    let hook = "/customer/sd_hotplug.sh";
    if Path::new(hook).exists() && !is_mount_point(hook) {
        let empty = format!("{JOB}/sd_hotplug.sh");
        fsx::write_file(Path::new(&empty), b"#!/bin/sh\n", 0o755)
            .map_err(|e| format!("{empty}: {e}"))?;
        os(
            unsafe {
                libc::mount(
                    c(&empty).as_ptr(),
                    c(hook).as_ptr(),
                    std::ptr::null(),
                    libc::MS_BIND,
                    std::ptr::null(),
                )
            },
            hook,
        )?;
        record(&format!("bind {hook}"));
        say("the stock card hook covered");
    }
    if !wait_for(CARD_WAIT, || Path::new(&card.dev).exists()) {
        return Err(format!(
            "no card: {} did not come within {} s",
            card.dev,
            CARD_WAIT.as_secs()
        ));
    }
    // the running system may hold the card mounted (0.9.x's microcamd, read-write): read through its mount
    let held = std::fs::read_to_string("/proc/mounts").ok().and_then(|m| {
        m.lines().find_map(|l| {
            let mut w = l.split(' ');
            (w.next() == Some(card.dev.as_str()))
                .then(|| w.next().map(str::to_string))
                .flatten()
        })
    });
    let r = match held {
        Some(at) => Card {
            dev: card.dev.clone(),
            at: at.into(),
        }
        .inert_set(set),
        None => {
            let r = card.check_inert_set(set);
            let _ = fsx::umount(&card.at);
            r
        }
    };
    r.map(|_| say("the card: inert, its RESCUE.IMG and set the job's"))
}

/// Before SIGQUIT, as a normal process detached from the laptop's session: the set checked, the card on the bench,
/// hotplug and modprobe emptied, init's table replaced, the acknowledgement, the application stopped, the watchdog
/// taken; then SIGQUIT. `pid1` is the command PID 1 runs after the unmounts, in the pivoted root's paths (the job
/// at /job, the work directory /).
pub fn handover(card: Option<&Card>, watchdog: &str, period: i32, pid1: &[String]) -> ! {
    unsafe {
        libc::signal(libc::SIGHUP, libc::SIG_IGN);
        libc::setsid();
    }
    if std::fs::metadata(RECORD).is_err() && !Path::new(LOCK).is_dir() {
        say("no lock: `prepare` first");
        std::process::exit(REFUSED)
    }
    let set = Set::read(Path::new(JOB))
        .and_then(|s| s.check().map(|_| s))
        .unwrap_or_else(|e| leave(e));
    // the job named by its lock's owner, so the laptop finds this job's lines in the camera's log after the boots
    let owner = std::fs::read_to_string(Path::new(LOCK).join("owner")).unwrap_or_default();
    say(&format!(
        "job {}: the set {} staged, its files as its manifest names",
        owner.trim(),
        set.id
    ));
    if let Some(card) = card {
        card_check(card, &set).unwrap_or_else(|e| leave(e));
    }
    for path in ["/proc/sys/kernel/hotplug", "/proc/sys/kernel/modprobe"] {
        let old = std::fs::read_to_string(path).unwrap_or_default();
        record(&format!("sysctl {path} {}", old.trim()));
        if let Err(e) = std::fs::write(path, "\n") {
            leave(format!("{path}: {e}"))
        }
    }
    let table = format!("{JOB}/inittab");
    let lines = format!("::respawn:{JOB}/omc-flash ack\n::restart:{JOB}/omc-flash pid1\n");
    if let Err(e) = std::fs::write(&table, lines) {
        leave(format!("{table}: {e}"))
    }
    if let Err(e) = std::fs::write(format!("{JOB}/pid1"), pid1.join("\n") + "\n") {
        leave(format!("{JOB}/pid1: {e}"))
    }
    let r = os(
        unsafe {
            libc::mount(
                c(&table).as_ptr(),
                c("/etc/inittab").as_ptr(),
                std::ptr::null(),
                libc::MS_BIND,
                std::ptr::null(),
            )
        },
        "/etc/inittab",
    );
    r.unwrap_or_else(|e| leave(e));
    record("bind /etc/inittab");

    if test("no-sighup") {
        say("test: the SIGHUP withheld");
    } else {
        record("sighup");
        if test("sighup-late") {
            say("test: the SIGHUP delivered 3 s late");
            if unsafe { libc::fork() } == 0 {
                std::thread::sleep(Duration::from_secs(3));
                unsafe {
                    libc::kill(1, libc::SIGHUP);
                    libc::_exit(0)
                }
            }
        } else if let Err(e) = os(unsafe { libc::kill(1, libc::SIGHUP) }, "SIGHUP to init") {
            leave(e)
        }
    }
    if test("fail-after-sighup") {
        leave("test: a failure right after the SIGHUP".into())
    }
    let ack = format!("{JOB}/ack");
    if !wait_for(ACK_WAIT, || Path::new(&ack).exists()) {
        leave(format!(
            "no acknowledgement from init within {} s",
            ACK_WAIT.as_secs()
        ))
    }
    say("init acknowledged its new table");

    let apps: Vec<_> = others()
        .into_iter()
        .filter(|(_, n)| APPS.contains(&n.as_str()))
        .collect();
    for (pid, name) in &apps {
        say(&format!("stopping {name} ({pid})"));
        unsafe { libc::kill(*pid, libc::SIGTERM) };
    }
    let alive = |pid: i32| Path::new(&format!("/proc/{pid}")).exists();
    if !wait_for(APP_STOP, || apps.iter().all(|(p, _)| !alive(*p))) {
        leave(format!(
            "the application did not stop within {} s",
            APP_STOP.as_secs()
        ))
    }
    if test("fail-after-ack") {
        leave("test: a failure after the acknowledgement, the application stopped".into())
    }
    let mut taken = Err(String::new());
    wait_for(Duration::from_secs(5), || {
        taken = step::take_watchdog(watchdog, period).map_err(|e| e.to_string());
        taken.is_ok()
    });
    match taken {
        Ok(p) => say(&format!("the watchdog taken, period {p} s")),
        Err(e) => leave(format!("the watchdog not taken: {e}")),
    }
    if let Err(e) = fsx::sync() {
        leave(format!("sync: {e}"))
    }
    step::feed();
    say(&format!("the last feed before SIGQUIT at {:.3} s", now()));
    if let Err(e) = os(unsafe { libc::kill(1, libc::SIGQUIT) }, "SIGQUIT to init") {
        leave(e)
    }
    loop {
        std::thread::sleep(Duration::from_secs(3600));
    }
}

/// init's `respawn` entry: the sign that init runs the job's table.
pub fn ack() -> ! {
    if !test("ack-silent") {
        let _ = std::fs::write(format!("{JOB}/ack"), format!("{}\n", std::process::id()));
    }
    loop {
        std::thread::sleep(Duration::from_secs(3600));
    }
}

fn move_mount(from: &str, to: &str) -> Result<(), String> {
    std::fs::create_dir_all(to).map_err(|e| format!("{to}: {e}"))?;
    os(
        unsafe {
            libc::mount(
                c(from).as_ptr(),
                c(to).as_ptr(),
                std::ptr::null(),
                libc::MS_MOVE,
                std::ptr::null(),
            )
        },
        &format!("{from} moved"),
    )
}

/// The mounts under the old root, in the order to unmount: the flash tree first (every mount at or under a mount of
/// an MTD device, deepest first), then every other one, the old root last.
fn old_mounts() -> Vec<String> {
    let m = std::fs::read_to_string("/proc/mounts").unwrap_or_default();
    let all: Vec<(String, String)> = m
        .lines()
        .filter_map(|l| {
            let mut w = l.split(' ');
            Some((w.next()?.to_string(), w.next()?.to_string()))
        })
        .filter(|(_, at)| at == "/old" || at.starts_with("/old/"))
        .collect();
    let flash: Vec<&String> = all
        .iter()
        .filter(|(s, _)| s.contains("mtd"))
        .map(|(_, at)| at)
        .collect();
    let under = |at: &String| {
        flash
            .iter()
            .any(|f| at == *f || at.starts_with(&format!("{f}/")))
    };
    let mut order: Vec<String> = all
        .iter()
        .rev()
        .filter(|(_, at)| under(at))
        .map(|(_, at)| at.clone())
        .collect();
    order.extend(
        all.iter()
            .rev()
            .filter(|(_, at)| !under(at))
            .map(|(_, at)| at.clone()),
    );
    order
}

/// PID 1 after init's exec: the watchdog reopened, every other process reaped, /proc, /sys and /dev moved into the
/// job's tmpfs, the pivot into it, the old tree unmounted; then the checks. Returns the command the job's `pid1`
/// file names. Any failure: the restart, nothing written.
pub fn pid1() -> Vec<String> {
    step::log_to_kmsg();
    if std::process::id() != 1 {
        say("pid1: not PID 1");
        std::process::exit(2)
    }
    say(&format!("PID 1 at {:.3} s", now()));
    let cmd: Vec<String> = std::fs::read_to_string(format!("{JOB}/pid1"))
        .unwrap_or_default()
        .lines()
        .map(str::to_string)
        .collect();
    let wd = cmd
        .iter()
        .position(|w| w == "--watchdog")
        .and_then(|i| cmd.get(i + 1).cloned())
        .unwrap_or("/dev/watchdog0".into());
    let period: i32 = cmd
        .iter()
        .position(|w| w == "--period")
        .and_then(|i| cmd.get(i + 1)?.parse().ok())
        .unwrap_or(60);
    let mut tries = 0;
    let mut taken = Err(String::new());
    wait_for(PID1_WAIT, || {
        tries += 1;
        taken = if test("pid1-no-watchdog") {
            Err("test: the reopen never obtained".into())
        } else {
            step::take_watchdog(&wd, period).map_err(|e| e.to_string())
        };
        taken.is_ok()
    });
    match taken {
        Ok(p) => say(&format!(
            "the first feed as PID 1 at {:.3} s: the watchdog reopened at try {tries}, period {p} s",
            now()
        )),
        Err(e) => restart(&format!("the watchdog not reopened within {} s ({e}): no erase", PID1_WAIT.as_secs())),
    }

    let reaped = wait_for(PID1_WAIT, || {
        while unsafe { libc::waitpid(-1, std::ptr::null_mut(), libc::WNOHANG) } > 0 {}
        let left = others();
        if !left.is_empty() {
            unsafe { libc::kill(-1, libc::SIGKILL) };
        }
        left.is_empty()
    });
    if !reaped {
        restart(&format!("processes left: {:?}", others()))
    }
    say("alone: every other process reaped");

    for d in ["proc", "sys", "dev"] {
        if let Err(e) = move_mount(&format!("/{d}"), &format!("{WORK}/{d}")) {
            restart(&e)
        }
    }
    let old = format!("{WORK}/old");
    let r = std::fs::create_dir_all(&old)
        .map_err(|e| e.to_string())
        .and_then(|_| {
            let r =
                unsafe { libc::syscall(libc::SYS_pivot_root, c(WORK).as_ptr(), c(&old).as_ptr()) };
            os(r as libc::c_int, "pivot_root")
        });
    if let Err(e) = r.and_then(|_| os(unsafe { libc::chdir(c("/").as_ptr()) }, "chdir")) {
        restart(&e)
    }
    say("pivoted into the job's tmpfs");

    for at in old_mounts() {
        let mut err = String::new();
        let done = wait_for(PID1_WAIT, || {
            let r = if test("umount-fails") {
                Err(format!("{at}: test: the unmount fails"))
            } else {
                os(unsafe { libc::umount2(c(&at).as_ptr(), 0) }, &at)
            };
            err = r.clone().err().unwrap_or_default();
            if r.is_ok() {
                step::feed();
            }
            r.is_ok()
        });
        if !done {
            restart(&format!("unmount: {err}"))
        }
        say(&format!("unmounted {at}"));
    }
    let mounts = std::fs::read_to_string("/proc/mounts").unwrap_or_default();
    if std::process::id() != 1 || !others().is_empty() || mounts.contains("mtd") {
        restart(&format!(
            "the checks after the unmounts: {:?}, mounts:\n{mounts}",
            others()
        ))
    }
    say(&format!(
        "PID 1, alone, no flash mounted: {}",
        mounts.lines().count()
    ));
    // the watchdog is taken already
    let mut out = Vec::new();
    let mut it = cmd.into_iter();
    while let Some(w) = it.next() {
        if w == "--watchdog" || w == "--period" {
            it.next();
        } else {
            out.push(w);
        }
    }
    out
}

/// `proven` moved to the release `current` names, when its directory is valid for R, under the job's lock.
pub fn confirm(set: &Path, customer: &Path) -> ! {
    let set = crate::set::Set::read(set).unwrap_or_else(|e| {
        say(&e);
        std::process::exit(REFUSED)
    });
    if let Err(e) = std::fs::create_dir(LOCK) {
        say(&format!("{LOCK}: {e}: a job holds the camera"));
        std::process::exit(REFUSED)
    }
    let r = crate::customer::confirm(customer, &set);
    let _ = std::fs::remove_dir(LOCK);
    match r {
        Ok(dir) => {
            say(&format!("confirmed: proven names {dir}"));
            std::process::exit(0)
        }
        Err(e) => {
            say(&e);
            std::process::exit(REFUSED)
        }
    }
}
