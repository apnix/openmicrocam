//! Every call that moves the job on goes through `step`: it is logged, the watchdog is fed when it succeeds (a progress
//! event), and the laptop's model test stops or breaks the job at a chosen call.
//!
//! OMC_FAULT=SPEC[,SPEC…], SPEC = [PHASE.]N[+]:WHAT[:KIND] — at call N (or every call from N with `+`, only calls of
//! KIND when given) WHAT happens instead of the call: `cut` the process ends at once (the power is gone), `eio` the call
//! fails without running, `after` it runs and then fails, `stall` it never returns, `torn` a block write writes its
//! first half and the process ends. With PHASE, N counts from the start of that phase (`phase`; the arming is `arm`).
//! OMC_TRACE=1 logs every call with its number and kind; OMC_TRACE=PHASE logs that phase's calls as its log lines.
//! On the camera a job's `test` file carries these two as words (main.rs).

use std::fs::File;
use std::io::{self, Write};
use std::os::fd::AsRawFd;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Mutex, OnceLock};

static CALLS: AtomicU64 = AtomicU64::new(0);
/// The phase the job is in and the call count at its start.
static PHASE: Mutex<Option<(String, u64)>> = Mutex::new(None);
static TORN: AtomicBool = AtomicBool::new(false);
static KMSG: AtomicBool = AtomicBool::new(false);
static WATCHDOG: Mutex<Option<File>> = Mutex::new(None);

#[derive(Clone, Copy, PartialEq)]
enum What {
    Cut,
    Eio,
    After,
    Stall,
    Torn,
}

struct Fault {
    phase: Option<String>,
    at: u64,
    onward: bool,
    what: What,
    kind: Option<String>,
}

fn faults() -> &'static [Fault] {
    static F: OnceLock<Vec<Fault>> = OnceLock::new();
    F.get_or_init(|| {
        let spec = std::env::var("OMC_FAULT").unwrap_or_default();
        spec.split(',')
            .filter(|s| !s.is_empty())
            .map(|s| {
                let mut p = s.split(':');
                let n = p.next().unwrap_or("");
                let what = match p.next() {
                    Some("cut") => What::Cut,
                    Some("eio") => What::Eio,
                    Some("after") => What::After,
                    Some("stall") => What::Stall,
                    Some("torn") => What::Torn,
                    _ => panic!("OMC_FAULT: {s}"),
                };
                let (phase, n) = match n.split_once('.') {
                    Some((p, n)) => (Some(p.to_string()), n),
                    None => (None, n),
                };
                Fault {
                    phase,
                    at: n
                        .trim_end_matches('+')
                        .parse()
                        .expect("OMC_FAULT: the call's number"),
                    onward: n.ends_with('+'),
                    what,
                    kind: p.next().map(str::to_string),
                }
            })
            .collect()
    })
}

pub fn log_to_kmsg() {
    KMSG.store(true, Ordering::Relaxed);
}

pub fn say(msg: &str) {
    eprintln!("omc-flash: {msg}");
    if KMSG.load(Ordering::Relaxed) {
        if let Ok(mut k) = std::fs::OpenOptions::new().write(true).open("/dev/kmsg") {
            let _ = k.write_all(format!("omc-flash: {msg}\n").as_bytes());
        }
    }
}

/// The call being made is a torn block write: write the first half, then `cut_now`.
pub fn torn() -> bool {
    TORN.load(Ordering::Relaxed)
}

pub fn cut_now(n: u64) -> ! {
    say(&format!("cut at call {n}"));
    unsafe { libc::_exit(137) }
}

pub fn calls() -> u64 {
    CALLS.load(Ordering::Relaxed)
}

pub fn eio() -> io::Error {
    io::Error::from_raw_os_error(libc::EIO)
}

/// From here the calls count from 1 in the phase `name`, for OMC_FAULT and OMC_TRACE.
pub fn phase(name: &str) {
    *PHASE.lock().unwrap() = Some((name.to_string(), calls()));
}

pub fn step<T>(kind: &str, what: &str, f: impl FnOnce() -> io::Result<T>) -> io::Result<T> {
    let n = CALLS.fetch_add(1, Ordering::Relaxed) + 1;
    let phase = PHASE.lock().unwrap().clone();
    let in_phase = |p: &str| phase.as_ref().filter(|(name, _)| name == p).map(|(_, base)| n - base);
    match std::env::var("OMC_TRACE").as_deref() {
        Ok("1") => eprintln!("call {n} {kind} {what}"),
        Ok(p) => {
            if let Some(r) = in_phase(p) {
                say(&format!("call {p}.{r} {kind} {what}"))
            }
        }
        Err(_) => {}
    }
    let fault = faults()
        .iter()
        .find(|f| {
            let at = match &f.phase {
                Some(p) => in_phase(p),
                None => Some(n),
            };
            at.is_some_and(|at| at == f.at || (f.onward && at >= f.at))
                && f.kind.as_deref().map_or(true, |k| k == kind)
        })
        .map(|f| f.what);
    match fault {
        Some(What::Cut) => cut_now(n),
        Some(What::Eio) => return Err(eio()),
        Some(What::Stall) => {
            say(&format!("call {n} ({kind} {what}) stalls"));
            loop {
                std::thread::sleep(std::time::Duration::from_secs(3600));
            }
        }
        Some(What::Torn) => {
            TORN.store(true, Ordering::Relaxed);
            let _ = f();
            cut_now(n)
        }
        Some(What::After) => {
            f()?;
            return Err(eio());
        }
        None => {}
    }
    let r = f().inspect_err(|e| {
        if std::env::var_os("OMC_TRACE").is_some() {
            eprintln!("call {n} failed: {e}");
        }
    })?;
    feed();
    Ok(r)
}

// the Linux watchdog interface: _IOR('W', 5, int), _IOWR('W', 6, int), _IOR('W', 7, int)
const WDIOC_KEEPALIVE: u32 = 0x8004_5705;
const WDIOC_SETTIMEOUT: u32 = 0xC004_5706;
const WDIOC_GETTIMEOUT: u32 = 0x8004_5707;

/// Takes the watchdog with `period` s and reads the period back. `/dev/fd/N` is the descriptor N the parent opened
/// and passed on (the rescue's /init: the device admits one opener). A path that is not a character device (the
/// model test's) gets a line per feed instead.
pub fn take_watchdog(path: &str, period: i32) -> io::Result<i32> {
    let f = match path.strip_prefix("/dev/fd/").and_then(|n| n.parse().ok()) {
        Some(fd) => {
            use std::os::fd::FromRawFd;
            if unsafe { libc::fcntl(fd, libc::F_GETFD) } < 0 {
                return Err(io::Error::last_os_error());
            }
            unsafe { File::from_raw_fd(fd) }
        }
        None => std::fs::OpenOptions::new()
            .write(true)
            .create(false)
            .append(true)
            .open(path)?,
    };
    let is_dev = {
        use std::os::unix::fs::FileTypeExt;
        f.metadata()?.file_type().is_char_device()
    };
    let mut got = period;
    if is_dev {
        let mut p: libc::c_int = period;
        if unsafe { libc::ioctl(f.as_raw_fd(), WDIOC_SETTIMEOUT as _, &mut p) } != 0
            || unsafe { libc::ioctl(f.as_raw_fd(), WDIOC_GETTIMEOUT as _, &mut p) } != 0
        {
            return Err(io::Error::last_os_error());
        }
        got = p;
    }
    *WATCHDOG.lock().unwrap() = Some(f);
    feed();
    Ok(got)
}

pub fn feed() {
    if let Some(f) = WATCHDOG.lock().unwrap().as_mut() {
        if unsafe { libc::ioctl(f.as_raw_fd(), WDIOC_KEEPALIVE as _, 0) } != 0 {
            let _ = writeln!(f, "feed {}", calls());
        }
    }
}
