//! The microSD card: the rescue image and a set on it, the trigger script U-Boot's `sdstar` runs at power-on, and
//! the owner's files a whole `/customer` write keeps there until they are back.
//!
//! Its root: RESCUE.IMG, SET/ (the set: its manifest beside its files), the trigger under the name the environment's
//! SdUpgradeImage holds, OWNER/<job>/, RESCUE.LOG.

use crate::fatdir;
use crate::fsx;
use crate::set::{self, Set};
use crate::step::{self, say};
use std::path::PathBuf;

pub const TRIGGERS: [&str; 2] = ["H161X.bin", "SigmastarUpgrade.bin"];
const ARM_TMP: &str = "ARM.TMP";
pub const SET_DIR: &str = "SET";

pub struct Card {
    pub dev: String,
    pub at: PathBuf,
}

#[derive(Debug, PartialEq)]
pub enum Armed {
    /// the active name holds the whole script, RESCUE.IMG and the set read back: the next boot rolls forward
    Verified,
    /// neither the active name nor ARM.TMP is on the card
    Inert,
    /// anything else, an unreadable card included
    Unknown(String),
}

impl Card {
    pub fn mount(&self, read_only: bool) -> std::io::Result<()> {
        if fsx::mounted(&self.at, &[])? {
            fsx::umount(&self.at)?;
        }
        fsx::mount(&self.dev, &self.at, "vfat", read_only)
    }

    pub fn path(&self, name: &str) -> PathBuf {
        self.at.join(name)
    }

    /// Whether the card's root holds `name`, any case: its root directory read whole from the card (fatdir.rs), a
    /// read error an error. The mount must be synced before (`settle`, a fresh mount).
    fn has(&self, name: &str) -> Result<bool, String> {
        Ok(fatdir::root_names(&self.dev)?.iter().any(|n| n.eq_ignore_ascii_case(name)))
    }

    /// For a choice that must not rest on an unread name: an error counts as present.
    fn exists(&self, name: &str) -> bool {
        self.has(name).unwrap_or(true)
    }

    /// Synced with the card's own error (syncfs), then mounted again, so what is read next comes from the card.
    pub fn settle(&self) -> std::io::Result<()> {
        fsx::syncfs(&self.at)?;
        self.mount(false)
    }

    /// RESCUE.IMG and the card's set against the job's manifest.
    pub fn check_set(&self, set: &Set) -> Result<(), String> {
        let on = Set::read(&self.path(SET_DIR))?;
        if on.text != set.text {
            return Err("the card's set is not the job's".into());
        }
        on.check()?;
        let rescue = set.rescue.as_ref().ok_or("manifest: no rescue image")?;
        set::check_file(&self.path("RESCUE.IMG"), rescue)
    }

    /// Before the job opens anything for writing: the card mounted read only, its set the job's, no trigger on it
    /// (an ARM.TMP a cut arming left is a name U-Boot never runs; the next arming writes over it).
    pub fn check_inert_set(&self, set: &Set) -> Result<(), String> {
        self.mount(true).map_err(|e| format!("the card: {e}"))?;
        self.inert_set(set)
    }

    /// The same on the card as it is mounted now (the running system's mount, read through, not changed).
    pub fn inert_set(&self, set: &Set) -> Result<(), String> {
        fsx::syncfs(&self.at).map_err(|e| format!("the card: {e}"))?;
        inert(&self.dev)?;
        self.check_set(set)
    }

    /// The rescue's gate: the card U-Boot booted from still carries the whole job — RESCUE.IMG, the set, and the
    /// active trigger as the set's script — so a cut from here on comes back to the same job.
    pub fn check_armed(&self, set: &Set, active: &str) -> Result<(), String> {
        self.mount(false).map_err(|e| format!("the card: {e}"))?;
        self.check_set(set)?;
        let t = set.trigger.as_ref().ok_or("manifest: no trigger script")?;
        set::check_file(&self.path(active), t)
            .map_err(|e| format!("the card's {active} is not the set's whole script: {e}"))?;
        if !self.has(active)? {
            return Err(format!("the card's root directory does not name {active}"));
        }
        Ok(())
    }

    /// The full check after the authorisation point, on success and on error alike.
    pub fn state(&self, set: &Set, active: &str) -> Armed {
        if let Err(e) = self.mount(false) {
            return Armed::Unknown(format!("the card does not mount: {e}"));
        }
        let (on, tmp) = match (self.has(active), self.has(ARM_TMP)) {
            (Ok(a), Ok(t)) => (a, t),
            (Err(e), _) | (_, Err(e)) => return Armed::Unknown(e),
        };
        if on {
            let script = set.trigger.as_ref().ok_or("manifest: no trigger script".to_string());
            return match script.and_then(|t| set::check_file(&self.path(active), t)).and_then(|_| self.check_set(set)) {
                Ok(()) => Armed::Verified,
                Err(e) => Armed::Unknown(e),
            };
        }
        if tmp {
            if fsx::unlink(&self.path(ARM_TMP))
                .and_then(|_| self.settle())
                .is_err()
                || self.has(ARM_TMP) != Ok(false)
            {
                return Armed::Unknown(format!("{ARM_TMP} stays"));
            }
            if self.has(active) != Ok(false) {
                return Armed::Unknown(format!("{active} appeared"));
            }
        }
        Armed::Inert
    }

    /// The writer's last act before the first erase: the script written as ARM.TMP and read back, then renamed to
    /// the active name (the authorisation point), then the full check.
    pub fn arm(&self, set: &Set, active: &str) -> Armed {
        step::phase("arm");
        let before = (|| -> Result<(), String> {
            let t = set.trigger.as_ref().ok_or("manifest: no trigger script")?;
            let script = fsx::read_file(&set.path(t)).map_err(|e| format!("the script: {e}"))?;
            self.mount(false).map_err(|e| format!("the card: {e}"))?;
            fsx::write_file(&self.path(ARM_TMP), &script, 0o644)
                .map_err(|e| format!("{ARM_TMP}: {e}"))?;
            self.settle().map_err(|e| format!("the card: {e}"))?;
            if fsx::read_file(&self.path(ARM_TMP)).ok() != Some(script) {
                return Err(format!("{ARM_TMP} reads back different"));
            }
            Ok(())
        })();
        match before {
            Ok(()) => {
                let r = fsx::rename(&self.path(ARM_TMP), &self.path(active))
                    .and_then(|_| self.settle());
                if let Err(e) = r {
                    say(&format!("arming: {e}"));
                }
            }
            Err(e) => {
                say(&format!("arming stopped before the rename: {e}"));
                let _ = fsx::unlink(&self.path(ARM_TMP)).and_then(|_| self.settle());
            }
        }
        self.state(set, active)
    }

    /// The active name and ARM.TMP deleted, then the state read again from the card: definitely inert, or not. An
    /// error on the way is logged; only the card's directory read whole afterwards proves the names gone.
    pub fn disarm(&self, set: &Set, active: &str) -> bool {
        let mut errors = Vec::new();
        if let Err(e) = self.mount(false) {
            errors.push(format!("the card: {e}"));
        }
        for n in [active, ARM_TMP] {
            if self.exists(n) {
                if let Err(e) = fsx::unlink(&self.path(n)) {
                    errors.push(format!("{n}: {e}"));
                }
            }
        }
        if let Err(e) = self.settle() {
            errors.push(format!("the card: {e}"));
        }
        if !errors.is_empty() {
            say(&format!("disarming: {}", errors.join("; ")));
        }
        self.state(set, active) == Armed::Inert
    }

    /// The rescue's completion: the trigger U-Boot does not run deleted and checked gone, then the one it runs.
    pub fn delete_triggers(&self, active: &str) -> Result<(), String> {
        for n in TRIGGERS.iter().filter(|&&n| n != active).chain(&[active]) {
            if self.has(n)? {
                fsx::unlink(&self.path(n)).map_err(|e| format!("{n}: {e}"))?;
            }
            self.settle().map_err(|e| format!("the card: {e}"))?;
            if self.has(n)? {
                return Err(format!("{n} stays on the card"));
            }
        }
        Ok(())
    }

    /// What remains of the triggers, for the log.
    pub fn triggers_left(&self) -> Vec<&'static str> {
        TRIGGERS
            .iter()
            .copied()
            .filter(|t| self.exists(t))
            .collect()
    }

    pub fn log(&self, msg: &str) {
        use std::io::Write;
        let _ = self.mount(false);
        if let Ok(mut f) = std::fs::OpenOptions::new()
            .create(true)
            .append(true)
            .open(self.path("RESCUE.LOG"))
        {
            let _ = writeln!(f, "{msg}");
            let _ = f.sync_all();
        }
    }

    /// The owner's files kept on the card for a set, before its `/customer` is erased: an older archive's list
    /// removed, the files, then `LIST` (each file's name and sha256), synced and read back whole. One archive per set,
    /// kept through the retries of its job.
    pub fn keep_owner(&self, set: &str, files: &[(String, Vec<u8>)]) -> Result<(), String> {
        let dir = self.path("OWNER").join(set);
        let e = |err: std::io::Error| format!("the card's OWNER/{set}: {err}");
        for d in [self.path("OWNER"), dir.clone()] {
            if !d.exists() {
                fsx::mkdir(&d).map_err(e)?;
            }
        }
        if dir.join("LIST").exists() {
            fsx::unlink(&dir.join("LIST")).map_err(e)?;
            self.settle().map_err(e)?;
        }
        for (n, d) in files {
            fsx::write_file(&dir.join(n), d, 0o644).map_err(e)?;
        }
        self.settle().map_err(e)?;
        let list: String = files.iter().map(|(n, d)| format!("{n} {}\n", crate::hash::sha256(d))).collect();
        fsx::write_file(&dir.join("LIST"), list.as_bytes(), 0o644).map_err(e)?;
        self.settle().map_err(e)?;
        match self.owner_archive(set)? {
            Some(back) if back == files => Ok(()),
            _ => Err(format!("the card's OWNER/{set} reads back different")),
        }
    }

    /// A set's archive, when whole: every file its `LIST` names, each matching its sha256. None when there is no
    /// archive or no `LIST` (a keep cut before its end, while `/customer` still held the files); an error when a
    /// file cannot be read or does not match.
    pub fn owner_archive(&self, set: &str) -> Result<Option<Vec<(String, Vec<u8>)>>, String> {
        let dir = self.path("OWNER").join(set);
        let list = match fsx::read_file(&dir.join("LIST")) {
            Ok(l) => l,
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => return Ok(None),
            Err(e) => return Err(format!("the card's OWNER/{set}/LIST: {e}")),
        };
        let mut files = Vec::new();
        for l in String::from_utf8_lossy(&list).lines() {
            let (n, sha) = l.split_once(' ').ok_or(format!("the card's OWNER/{set}/LIST: {l:?}"))?;
            if !crate::customer::OWNER_FILES.contains(&n) {
                return Err(format!("the card's OWNER/{set}/LIST names {n}"));
            }
            let d = fsx::read_file(&dir.join(n)).map_err(|e| format!("the card's OWNER/{set}/{n}: {e}"))?;
            if crate::hash::sha256(&d) != sha {
                return Err(format!("the card's OWNER/{set}/{n} does not match its LIST"));
            }
            files.push((n.to_string(), d));
        }
        Ok(Some(files))
    }

    /// The sets whose archives the card keeps.
    pub fn owner_sets(&self) -> Result<Vec<String>, String> {
        match std::fs::read_dir(self.path("OWNER")) {
            Ok(d) => Ok(d.flatten().map(|j| j.file_name().to_string_lossy().into_owned()).collect()),
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => Ok(Vec::new()),
            Err(e) => Err(format!("the card's OWNER: {e}")),
        }
    }

    /// A set's archive removed, when the card has one.
    pub fn drop_owner(&self, set: &str) -> Result<(), String> {
        let dir = self.path("OWNER").join(set);
        match std::fs::symlink_metadata(&dir) {
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => return Ok(()),
            Err(e) => return Err(format!("OWNER/{set}: {e}")),
            Ok(_) => {}
        }
        fsx::remove_tree(&dir)
            .and_then(|_| self.settle())
            .map_err(|e| format!("OWNER/{set}: {e}"))
    }
}

pub fn active_name(
    env: &std::collections::HashMap<String, String>,
) -> Result<&'static str, String> {
    let v = env.get("SdUpgradeImage").map(String::as_str).unwrap_or("");
    TRIGGERS
        .iter()
        .copied()
        .find(|t| *t == v)
        .ok_or(format!("SdUpgradeImage is {v:?}"))
}

/// No trigger on the card at `dev`, any case (an ARM.TMP a cut arming left is a name U-Boot never runs), its root directory read whole (a synced card: its
/// mount settled, or the running system's synced).
pub fn inert(dev: &str) -> Result<(), String> {
    let names = fatdir::root_names(dev)?;
    match TRIGGERS.iter().find(|t| names.iter().any(|n| n.eq_ignore_ascii_case(t))) {
        Some(t) => Err(format!("the card holds {t}: it must be inert until the writer arms it")),
        None => Ok(()),
    }
}
