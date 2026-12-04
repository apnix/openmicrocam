//! Logging for development: every line into the camera's log (`/dev/microcam_log`, kmods/microcam-log: a ring in RAM
//! a reset keeps, the kernel's messages in it beside ours), the level changed live (`microcam log-level`), new lines
//! followed from the laptop (`microcam log follow`), where each thread stands written there when microcamd panics or
//! its watchdog stops feeding. Meant to go whole once the active phase is over: every line is a plain `log` macro (a
//! build with the `log` crate's `max_level_off` feature drops them all) and the rest lives in this file.

use std::fs::File;
use std::io::{Read, Seek, SeekFrom, Write};
use std::sync::{OnceLock, RwLock};
use std::thread;
use std::time::{SystemTime, UNIX_EPOCH};

use log::LevelFilter;

const LOG_DEV: &str = "/dev/microcam_log";

pub struct Logger {
    /// the camera's log; without it the lines reach only stderr, from warnings up
    dev: Option<File>,
    /// the level for everything, then per part of microcamd (the last segment of the target: `ui`, `pipeline`, `health` …)
    spec: RwLock<(LevelFilter, Vec<(String, LevelFilter)>)>,
}

static LOGGER: OnceLock<Logger> = OnceLock::new();

/// Start logging at `spec` (as `microcam log-level` takes it).
pub fn init(spec: &str) {
    let dev = std::fs::OpenOptions::new().write(true).open(LOG_DEV);
    if let Err(e) = &dev {
        eprintln!("microcamd: {LOG_DEV}: {e}; lines only here, from warnings up");
    }
    let logger = Logger { dev: dev.ok(), spec: RwLock::new((LevelFilter::Info, Vec::new())) };
    if LOGGER.set(logger).is_ok() {
        log::set_logger(LOGGER.get().unwrap()).ok();
        if let Err(e) = set_level(spec) {
            eprintln!("microcamd: log level {spec:?}: {e}; info");
            let _ = set_level("info");
        }
        std::panic::set_hook(Box::new(|p| {
            log::error!("panic: {p}");
            threads("panic");
        }));
    }
}

fn level(s: &str) -> Result<LevelFilter, String> {
    s.parse().map_err(|_| format!("{s:?} is not off, error, warn, info, debug or trace"))
}

/// `debug`, `off`, or a level then parts: `info,ui=debug,health=off`.
pub fn set_level(spec: &str) -> Result<(), String> {
    let mut all = LevelFilter::Info;
    let mut parts = Vec::new();
    for p in spec.split(',').map(str::trim).filter(|p| !p.is_empty()) {
        match p.split_once('=') {
            Some((name, l)) => parts.push((name.to_string(), level(l)?)),
            None => all = level(p)?,
        }
    }
    let max = parts.iter().map(|p| p.1).fold(all, std::cmp::max);
    let l = LOGGER.get().ok_or("no logger")?;
    *l.spec.write().unwrap() = (all, parts);
    log::set_max_level(max);
    Ok(())
}

/// The level as `set_level` takes it.
pub fn current() -> String {
    LOGGER
        .get()
        .map(|l| {
            let s = l.spec.read().unwrap();
            std::iter::once(s.0.to_string().to_lowercase()).chain(s.1.iter().map(|(n, v)| format!("{n}={}", v.to_string().to_lowercase()))).collect::<Vec<_>>().join(",")
        })
        .unwrap_or_default()
}

impl Logger {
    fn allows(&self, part: &str, l: log::Level) -> bool {
        let s = self.spec.read().unwrap();
        l <= s.1.iter().find(|(n, _)| n == part).map_or(s.0, |p| p.1)
    }

    fn push(&self, line: &str) {
        if let Some(mut d) = self.dev.as_ref() {
            let _ = d.write(line.as_bytes());
        }
    }
}

fn part(target: &str) -> &str {
    target.rsplit("::").next().unwrap_or("")
}

impl log::Log for Logger {
    fn enabled(&self, m: &log::Metadata) -> bool {
        self.allows(part(m.target()), m.level())
    }

    fn log(&self, r: &log::Record) {
        if !self.enabled(r.metadata()) {
            return;
        }
        let line = format!("{} {:5} {} {}", stamp(), r.level(), part(r.target()), r.args());
        // what goes wrong also reaches stderr (microcamd's boot log in RAM), for a camera without the log
        if r.level() <= log::Level::Warn {
            eprintln!("{line}");
        }
        self.push(&line);
    }

    fn flush(&self) {}
}

fn stamp() -> String {
    let d = SystemTime::now().duration_since(UNIX_EPOCH).unwrap_or_default();
    let s = d.as_secs();
    format!("{:02}:{:02}:{:02}.{:03}", (s / 3600) % 24, (s / 60) % 60, s % 60, d.subsec_millis())
}

/// The camera's log from record number `from` on (the oldest left when it is gone): its text and the next record's number.
fn read_from(from: u64) -> (String, u64) {
    let mut text = String::new();
    let Ok(mut f) = File::open(LOG_DEV) else {
        return (text, from);
    };
    // a number past any record (u64::MAX: `cam log mark`) asks only for the next one
    let at = if from > u64::from(u32::MAX) { SeekFrom::End(0) } else { SeekFrom::Start(from) };
    if f.seek(at).is_err() || f.read_to_string(&mut text).is_err() {
        return (String::new(), from);
    }
    let next = f.stream_position().unwrap_or(from);
    (text, next)
}

/// The last `n` lines.
pub fn tail(n: usize) -> Vec<String> {
    let (text, _) = read_from(0);
    let lines: Vec<&str> = text.lines().collect();
    lines[lines.len().saturating_sub(n)..].iter().map(|s| s.to_string()).collect()
}

/// The lines from record number `from` on (all the log holds when it has moved past it) and the number of the next one.
pub fn since(from: u64) -> (Vec<String>, u64) {
    let (text, next) = read_from(from);
    (text.lines().map(str::to_string).collect(), next)
}

/// Where each of microcamd's threads is in the kernel, into the log at error (`reason` heads it): name, state, wait
/// channel, the syscall line (number and arguments; for an ioctl, 54 on ARM, the second is the command) and, for an
/// ioctl, the device its fd is.
pub fn threads(reason: &str) {
    let Ok(tasks) = std::fs::read_dir("/proc/self/task") else {
        return;
    };
    log::error!("{reason}: threads (name state wchan | syscall | fd):");
    for t in tasks.flatten() {
        let p = t.path();
        let read = |n: &str| std::fs::read_to_string(p.join(n)).unwrap_or_default().trim().to_string();
        let stat = read("stat");
        let state = stat.rsplit(") ").next().and_then(|s| s.split(' ').next()).unwrap_or("?").to_string();
        let sys = read("syscall");
        let mut it = sys.split(' ');
        let fd = match (it.next(), it.next()) {
            (Some("54"), Some(fd)) => i64::from_str_radix(fd.trim_start_matches("0x"), 16)
                .ok()
                .and_then(|n| std::fs::read_link(format!("/proc/self/fd/{n}")).ok())
                .map(|l| l.display().to_string())
                .unwrap_or_default(),
            _ => String::new(),
        };
        log::error!("  {} {state} {} | {sys} | {fd}", read("comm"), read("wchan"));
    }
}

/// Every 10 s at debug, part `health`: the USB frames a second and those dropped (`usb()` counts both), memory, load,
/// and the memory-to-memory scaler's (SCL dev 3) busy time per user in ms a second.
pub fn health(usb: impl Fn() -> (u64, u64) + Send + 'static) {
    let _ = thread::Builder::new().name("health".into()).spawn(move || {
        let mut last = usb();
        let mut scl = mi::scl::busy_us();
        loop {
            thread::sleep(std::time::Duration::from_secs(10));
            let now = usb();
            let scl_now = mi::scl::busy_us();
            if !log::log_enabled!(target: "health", log::Level::Debug) {
                last = now;
                scl = scl_now;
                continue;
            }
            let busy: Vec<String> = mi::scl::User::ALL.iter().zip(scl_now.iter().zip(scl)).map(|(u, (n, l))| format!("{} {}", u.name(), n.saturating_sub(l) / 10_000)).collect();
            scl = scl_now;
            let mem = std::fs::read_to_string("/proc/meminfo").ok().and_then(|m| m.lines().find(|l| l.starts_with("MemAvailable")).map(|l| l.split_whitespace().nth(1).unwrap_or("?").to_string()));
            let load = std::fs::read_to_string("/proc/loadavg").ok().and_then(|l| l.split_whitespace().next().map(str::to_string));
            log::debug!(target: "health", "usb {:.1} fps, {} dropped; MemAvailable {} kB; load {}; SCL dev 3 ms/s: {}", now.0.saturating_sub(last.0) as f64 / 10.0, now.1.saturating_sub(last.1), mem.unwrap_or_default(), load.unwrap_or_default(), busy.join(", "));
            last = now;
        }
    });
}
