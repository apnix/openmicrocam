//! omc-flash: the one writer of the camera's system regions (KERNEL, rootfs, miservice, customer). Every job makes
//! the flash equal to a set S, checked whole before the first erase, each block read back.
//!
//! usage: omc-flash gate JOB [--card DEV]
//!        omc-flash write JOB [--card DEV] [--rescue --only 'REGION…'] [--restart] [--work DIR] [--hold S]
//!                            [--watchdog DEV] [--period S]
//!   gate   the read-only gate alone: the flash's map, the bytes nothing writes, U-Boot's environment, the set in
//!          the directory JOB against its manifest; with --card the card's RESCUE.IMG and set, and no trigger on it
//!   write  the gate, then the regions that differ from the set: /customer (by the set's form), miservice, KERNEL,
//!          rootfs. Only as PID 1 after the hand-over, or as the rescue's own job holding /tmp/omc.lock; no target
//!          region mounted or held open by another process; a region that differs and the set's `write` line does
//!          not name refuses the job before any change, and only the named regions are opened for writing. With --card (an install on the bench) the writer arms the card after the gate, as its last act
//!          before the first erase. --rescue: the job is the card's SET (the card at DEV, mounted by the writer), the
//!          owner's files of a whole /customer write are kept on the card, and the triggers are deleted at the end.
//!          --only: the regions the rescue image may write (its own, kernel/build.sh), whatever the card's set says.
//!   --work    where the writer mounts /customer and the card (default /tmp/omc)
//!   --hold    a failed rescue or a card in an unknown state stays up this long for the laptop (default 600 s)
//!   --restart end with sync and a reboot instead of the exit status
//!   --watchdog, --period  the watchdog the writer takes, with its period (default 60 s), fed at each progress event
//!        omc-flash prepare | handover gate|write [--card DEV] [--watchdog DEV] [--period S] | ack | pid1 | undo
//!        omc-flash confirm SETDIR [/customer]
//!        omc-flash inert DEV
//!   prepare   the lock /tmp/omc.lock (the program moves into it), the job's tmpfs /tmp/omc, the job's directory
//!             /tmp/omc/job with a copy of the program; the laptop then puts the set there
//!   handover  the hand-over to PID 1 (handover.rs): the set and the bench card checked, init's table replaced, the
//!             application stopped, the watchdog taken, SIGQUIT; PID 1 then runs `gate` or `write` on the job, ending
//!             in the restart. ack and pid1 are init's entries; undo gives the system back after a failed prepare
//!   confirm   `proven` moved to the release `current` names, when its directory is valid and holds exactly the
//!             release of the set whose manifest is in SETDIR
//!   inert     the card at DEV holds no trigger, its root directory read whole from the card after a sync (the
//!             laptop's check before it puts a set on the bench card, under the job's lock)
//! Exit status: 0 the flash equals the set, 10 refused with the flash as it was, 11 failed after the first change,
//! 12 the card's state unknown (the flash unchanged), 2 usage.

mod card;
mod customer;
mod fatdir;
mod fsx;
mod gate;
mod handover;
mod hash;
mod mtd;
mod set;
mod step;

use card::{Armed, Card};
use set::Set;
use std::path::{Path, PathBuf};
use step::say;

const REFUSED: i32 = 10;
const FAILED: i32 = 11;
const UNKNOWN: i32 = 12;

struct Opts {
    job: PathBuf,
    card: Option<Card>,
    rescue: bool,
    restart: bool,
    work: PathBuf,
    hold: u64,
    only: Option<Vec<String>>,
}

fn finish(o: &Opts, code: i32) -> ! {
    if o.restart {
        unsafe { libc::sync() };
        say(&format!("restart ({code})"));
        unsafe { libc::reboot(libc::RB_AUTOBOOT) };
    }
    std::process::exit(code)
}

/// Stays up `hold` s for the laptop, the watchdog fed by a timer, then no longer fed.
fn hold(o: &Opts, code: i32) -> ! {
    mtd::close_writes();
    if o.hold > 0 {
        let until = std::time::Instant::now() + std::time::Duration::from_secs(o.hold);
        while std::time::Instant::now() < until {
            step::feed();
            std::thread::sleep(std::time::Duration::from_secs(5));
        }
        say("the hold has ended: the watchdog is no longer fed");
        loop {
            std::thread::sleep(std::time::Duration::from_secs(3600));
        }
    }
    std::process::exit(code)
}

fn customer_mtd(parts: &[mtd::Part]) -> (&mtd::Part, String) {
    let p = parts
        .iter()
        .find(|p| p.name == "customer")
        .expect("the map has customer");
    (p, format!("mtd{}", p.index))
}

/// The region raw from the set's image, unless it equals it already.
fn write_region(dev: &mtd::Dev, set: &Set) -> Result<bool, String> {
    let item = set
        .image(&dev.part.name)
        .ok_or(format!("the set has no {} image", dev.part.name))?;
    let image = fsx::read_file(&set.path(item)).map_err(|e| format!("{}: {e}", item.file))?;
    if hash::sha256(&image) != item.sha {
        return Err(format!("{} changed since the gate", item.file));
    }
    let now = dev
        .read_all()
        .map_err(|e| format!("{}: {e}", dev.part.name))?;
    if now == image {
        say(&format!("{}: equal to the set, not touched", dev.part.name));
        return Ok(false);
    }
    say(&format!(
        "{}: differs from the set: written whole",
        dev.part.name
    ));
    dev.write_all(&image)?;
    Ok(true)
}

/// `/customer` raw, nothing mounting it.
fn write_customer_whole(
    dev: &mtd::Dev,
    set: &Set,
    mnt: &Path,
    source: &str,
) -> Result<bool, String> {
    let n = dev.part.index;
    if fsx::mounted(mnt, &[source.into(), format!("/dev/mtdblock{n}")])
        .map_err(|e| e.to_string())?
    {
        return Err("/customer is still mounted: no raw write".into());
    }
    write_region(dev, set)
}

/// `/customer` brought to the set: a whole set written raw; a release set by the release rule when its JFFS2
/// mounts with `rel/`, else whole with the owner's files kept and put back. Returns whether anything changed.
fn bring_customer(o: &Opts, set: &Set, dev: &mtd::Dev, parts: &[mtd::Part]) -> Result<(), String> {
    let (_, source) = customer_mtd(parts);
    let mnt = o.work.join("customer");
    if set.whole {
        write_customer_whole(dev, set, &mnt, &source)?;
        return Ok(());
    }
    let mounted = fsx::mount(&source, &mnt, "jffs2", false).is_ok();
    if mounted && customer::has_rel(&mnt) {
        customer::release(set, &mnt)?;
    } else {
        say(if mounted {
            "/customer has no rel/: written whole"
        } else {
            "/customer does not mount: written whole"
        });
        let mut files = if mounted {
            customer::owner_files(&mnt)
        } else {
            Vec::new()
        };
        if mounted {
            fsx::umount(&mnt).map_err(|e| format!("/customer: {e}"))?;
        }
        // a rescue keeps the owner's files on the card before the erase, one archive for the set, kept through the
        // job's retries: a whole archive an earlier, cut run of this set left is the files to put back
        match (&o.card, o.rescue) {
            (Some(c), true) => {
                if let Some(kept) = c.owner_archive(&set.id)? {
                    say("the owner's files of an earlier run of this set, from the card");
                    files = kept;
                } else if !files.is_empty() {
                    c.keep_owner(&set.id, &files)?;
                }
            }
            (_, false) => files = owner_from_laptop(&o.job),
            _ => {}
        }
        write_customer_whole(dev, set, &mnt, &source)?;
        fsx::mount(&source, &mnt, "jffs2", false)
            .map_err(|e| format!("/customer after its write: {e}"))?;
        put_back(&mnt, &files)?;
        if let (Some(c), true) = (&o.card, o.rescue) {
            c.drop_owner(&set.id)?;
        }
    }
    // the archives of other sets' jobs a cut left (each after its erase): put back, then dropped
    if let (Some(c), true) = (&o.card, o.rescue) {
        for other in c.owner_sets()? {
            match c.owner_archive(&other)? {
                Some(files) => {
                    say(&format!("the owner's files of the set {other} put back from the card"));
                    put_back(&mnt, &files)?;
                }
                None => say(&format!("the card's OWNER/{other} has no list: kept before an erase, dropped")),
            }
            c.drop_owner(&other)?;
        }
    }
    fsx::umount(&mnt).map_err(|e| format!("/customer: {e}"))
}

/// The owner's files written into the mounted `/customer` and read back, each equal.
fn put_back(mnt: &Path, files: &[(String, Vec<u8>)]) -> Result<(), String> {
    if files.is_empty() {
        return Ok(());
    }
    customer::put_owner_files(mnt, files)?;
    let back = customer::owner_files(mnt);
    match files.iter().find(|f| !back.contains(f)) {
        Some((n, _)) => Err(format!("/customer's {n} reads back different from the owner's file")),
        None => Ok(()),
    }
}

/// The owner's files the laptop saved before staging (the job's owner/).
fn owner_from_laptop(job: &Path) -> Vec<(String, Vec<u8>)> {
    customer::owner_files(&job.join("owner"))
}

/// The writer writes only where nothing else can touch the flash: as PID 1 after the hand-over, or as the rescue's
/// own job (the child of its /init) holding the lock.
fn exclusive(o: &Opts) -> Result<(), String> {
    if std::process::id() == 1 {
        return Ok(());
    }
    if o.rescue && unsafe { libc::getppid() } == 1 {
        return std::fs::create_dir(handover::LOCK)
            .map_err(|e| format!("{}: {e}: another writer holds the flash", handover::LOCK));
    }
    Err("the writer writes only as PID 1 after the hand-over or as the rescue's own job".into())
}

/// The regions that differ from the set now, each read whole; a release set's `/customer` counts as differing (its
/// rule decides on the mounted file system).
fn differing(set: &Set, parts: &[mtd::Part]) -> Result<Vec<String>, String> {
    let mut out = Vec::new();
    for name in mtd::WRITTEN {
        if name == "customer" && !set.whole {
            out.push(name.to_string());
            continue;
        }
        let part = parts.iter().find(|p| p.name == name).expect("the map holds the four regions");
        let item = set.image(name).expect("the set has the four images");
        let now = mtd::Dev::open(part, false)?.read_all().map_err(|e| format!("{name}: {e}"))?;
        let want = fsx::read_file(&set.path(item)).map_err(|e| format!("{}: {e}", item.file))?;
        if hash::sha256(&want) != item.sha {
            return Err(format!("{} changed since the gate", item.file));
        }
        if now != want {
            out.push(name.to_string());
        }
    }
    Ok(out)
}

fn write(o: &Opts) -> ! {
    if let Err(e) = exclusive(o) {
        say(&e);
        std::process::exit(REFUSED)
    }
    if let (Some(c), true) = (&o.card, o.rescue) {
        if let Err(e) = c.mount(false) {
            say(&format!("the card does not mount: {e}"));
            hold(o, REFUSED);
        }
    }
    let fail = |msg: String, code: i32| -> ! {
        say(&msg);
        if let (Some(c), true) = (&o.card, o.rescue) {
            c.log(&format!(
                "omc-flash: {msg}; triggers left: {:?}",
                c.triggers_left()
            ));
            hold(o, code);
        }
        finish(o, code)
    };
    let set = Set::read(&o.job).unwrap_or_else(|e| fail(e, REFUSED));
    let (parts, env) = gate::run(&set).unwrap_or_else(|e| fail(e, REFUSED));
    let active = card::active_name(&env).unwrap_or_else(|e| fail(e, REFUSED));
    match (&o.card, o.rescue) {
        (Some(c), false) => c.check_inert_set(&set).unwrap_or_else(|e| fail(e, REFUSED)),
        (Some(c), true) => c.check_armed(&set, active).unwrap_or_else(|e| fail(e, REFUSED)),
        _ => {}
    }
    mtd::in_use(&parts).unwrap_or_else(|e| fail(e, REFUSED));
    let differ = differing(&set, &parts).unwrap_or_else(|e| fail(e, REFUSED));
    // the set's write line, and a rescue image's own limit whatever the card's set says
    let may = |r: &str| set.may_write(r) && o.only.as_ref().map_or(true, |l| l.iter().any(|x| x == r));
    if let Some(r) = differ.iter().find(|r| !may(r)) {
        fail(format!("{r} differs from the set, and the job may not change it"), REFUSED)
    }
    say(&format!("regions that differ from the set: {}", if differ.is_empty() { "none".into() } else { differ.join(", ") }));
    let allowed: Vec<&str> = mtd::WRITTEN.into_iter().filter(|r| may(r)).collect();
    if allowed.iter().any(|r| *r != "customer") {
        mtd::open_system().unwrap_or_else(|e| {
            fail(format!("the system's regions not opened to writes: {e}"), REFUSED)
        });
    }
    let mut devs = Vec::new();
    for name in &allowed {
        let part = parts
            .iter()
            .find(|p| p.name == *name)
            .expect("the map holds the four regions");
        devs.push(mtd::Dev::open(part, true).unwrap_or_else(|e| fail(e, REFUSED)));
    }
    say("the gate passed");
    if let (Some(c), false) = (&o.card, o.rescue) {
        match c.arm(&set, active) {
            Armed::Verified => say("the card is armed: the next boot rolls forward to this set"),
            Armed::Inert => fail("nothing armed".into(), REFUSED),
            Armed::Unknown(why) => {
                say(&format!(
                    "the card's state is unknown ({why}): the flash held unchanged"
                ));
                if c.disarm(&set, active) {
                    fail("disarmed: nothing armed".into(), REFUSED)
                }
                say("the card's state is unknown: take the card out before the camera is powered again");
                hold(o, UNKNOWN)
            }
        }
    }
    for dev in &devs {
        let r = if dev.part.name == "customer" {
            bring_customer(o, &set, dev, &parts)
        } else {
            write_region(dev, &set).map(|_| ())
        };
        if let Err(e) = r {
            fail(format!("{}: {e}", dev.part.name), FAILED)
        }
    }
    say(&format!("the flash equals set {}", set.id));
    if let (Some(c), true) = (&o.card, o.rescue) {
        if let Err(e) = c.delete_triggers(active) {
            fail(
                format!("the triggers: {e}; left: {:?}", c.triggers_left()),
                FAILED,
            )
        }
        say("the triggers are deleted: the next power-on boots the flash");
    }
    finish(o, 0)
}

fn usage() -> ! {
    eprintln!(
        "{}",
        include_str!("main.rs")
            .lines()
            .take_while(|l| l.starts_with("//!"))
            .map(|l| l.trim_start_matches("//! ").trim_start_matches("//!"))
            .collect::<Vec<_>>()
            .join("\n")
    );
    std::process::exit(2)
}

/// The modes of the hand-over and the confirmation, each ending the process.
fn hand_over_modes(args: &[String]) {
    let Some(cmd) = args.first() else { usage() };
    match cmd.as_str() {
        "prepare" => handover::prepare(),
        "inert" => {
            let dev = args.get(1).unwrap_or_else(|| usage());
            let r = fsx::sync().map_err(|e| e.to_string()).and_then(|_| card::inert(dev));
            say(&r.as_ref().map_or_else(|e| e.clone(), |_| format!("{dev}: inert")));
            std::process::exit(if r.is_ok() { 0 } else { REFUSED })
        }
        "ack" => handover::ack(),
        "undo" => match handover::undo() {
            Ok(()) => std::process::exit(0),
            Err(e) => {
                say(&e);
                std::process::exit(REFUSED)
            }
        },
        "confirm" => {
            let set = args.get(1).unwrap_or_else(|| usage());
            handover::confirm(
                Path::new(set),
                Path::new(args.get(2).map_or("/customer", |s| s.as_str())),
            )
        }
        "handover" => {
            let then = args
                .get(1)
                .filter(|m| *m == "gate" || *m == "write")
                .unwrap_or_else(|| usage());
            step::log_to_kmsg();
            let (mut card, mut wd, mut period) = (None, "/dev/watchdog0".to_string(), 60);
            let mut rest = args[2..].iter();
            while let Some(x) = rest.next() {
                let v = rest.next().unwrap_or_else(|| usage());
                match x.as_str() {
                    "--card" => card = Some(v.clone()),
                    "--watchdog" => wd = v.clone(),
                    "--period" => period = v.parse().unwrap_or_else(|_| usage()),
                    _ => usage(),
                }
            }
            let mut pid1: Vec<String> =
                [then.as_str(), "/job", "--work", "/", "--restart", "--kmsg"]
                    .iter()
                    .map(|s| s.to_string())
                    .collect();
            pid1.extend([
                "--watchdog".into(),
                wd.clone(),
                "--period".into(),
                period.to_string(),
            ]);
            if let Some(d) = &card {
                pid1.extend(["--card".into(), d.clone()]);
            }
            let c = card.map(|dev| Card {
                dev,
                at: Path::new(handover::WORK).join("card"),
            });
            handover::handover(c.as_ref(), &wd, period, &pid1)
        }
        _ => {}
    }
}

fn main() {
    let mut args: Vec<String> = std::env::args().skip(1).collect();
    if args.first().map(String::as_str) == Some("pid1") {
        args = handover::pid1();
        handover::test_env();
    }
    hand_over_modes(&args);
    let mut a = args.into_iter();
    let cmd = a.next().unwrap_or_else(|| usage());
    let job = PathBuf::from(a.next().unwrap_or_else(|| usage()));
    let mut o = Opts {
        job,
        card: None,
        rescue: false,
        restart: false,
        work: "/tmp/omc".into(),
        hold: 600,
        only: None,
    };
    let (mut card, mut watchdog, mut period) = (None, None, 60);
    while let Some(x) = a.next() {
        match x.as_str() {
            "--card" => card = Some(a.next().unwrap_or_else(|| usage())),
            "--rescue" => o.rescue = true,
            "--restart" => o.restart = true,
            "--kmsg" => step::log_to_kmsg(),
            "--work" => o.work = a.next().unwrap_or_else(|| usage()).into(),
            "--hold" => {
                o.hold = a
                    .next()
                    .and_then(|s| s.parse().ok())
                    .unwrap_or_else(|| usage())
            }
            "--only" => {
                let l: Vec<String> = a.next().unwrap_or_else(|| usage()).split_whitespace().map(String::from).collect();
                if l.iter().any(|r| !mtd::WRITTEN.contains(&r.as_str())) {
                    usage()
                }
                o.only = Some(l)
            }
            "--watchdog" => watchdog = Some(a.next().unwrap_or_else(|| usage())),
            "--period" => {
                period = a
                    .next()
                    .and_then(|s| s.parse().ok())
                    .unwrap_or_else(|| usage())
            }
            _ => usage(),
        }
    }
    o.card = card.map(|dev| Card {
        dev,
        at: o.work.join("card"),
    });
    if o.rescue {
        let (Some(c), Some(_)) = (&o.card, &o.only) else { usage() };
        o.job = c.at.join(card::SET_DIR);
    }
    if let Some(w) = watchdog {
        match step::take_watchdog(&w, period) {
            Ok(p) => say(&format!("the watchdog taken, period {p} s")),
            Err(e) => {
                say(&format!("the watchdog not taken: {e}"));
                finish(&o, REFUSED)
            }
        }
    }
    match cmd.as_str() {
        "gate" => {
            let r = Set::read(&o.job).and_then(|s| {
                gate::run(&s)?;
                if let Some(c) = &o.card {
                    c.check_inert_set(&s)?;
                }
                Ok(())
            });
            match r {
                Ok(()) => {
                    say("the gate passed");
                    finish(&o, 0)
                }
                Err(e) => {
                    say(&e);
                    finish(&o, REFUSED)
                }
            }
        }
        "write" => write(&o),
        _ => usage(),
    }
}
