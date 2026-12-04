//! A set: the images of the system regions and a `/customer` part, named with their lengths and sha256 in the set's
//! `manifest`, and what the read-only gate compares the flash with.
//!
//! manifest, one item per line:
//!   omc-set 1
//!   id ID                                  the set
//!   form whole|release                     how `/customer` is brought to the set
//!   image REGION FILE LEN SHA256           a region's image, its length the region's (`customer`: the whole image)
//!   release R proven|candidate             the release form's `/customer` release
//!   file PATH MODE LEN SHA256              a file of the release, `release/PATH` in the set, MODE octal
//!   rescue FILE LEN SHA256                 the rescue image on the card
//!   trigger FILE LEN SHA256                the card's script the writer arms it with
//!   write [REGION…]                       the regions the job may change (the bench's legs: customer; the arming
//!                                          test: none)
//! Each region has one image; the form, the trigger, the rescue image and the write line are required; no line comes
//! twice. What the gate holds the flash to (the bytes nothing writes, U-Boot's environment) is the writer's own
//! (gate.rs), never the manifest's.

use crate::hash::Sha256;
use crate::mtd;
use crate::step::step;
use std::io::Read;
use std::path::{Path, PathBuf};

#[derive(Clone, Debug)]
pub struct Item {
    pub name: String,
    pub file: String,
    pub mode: u32,
    pub len: u64,
    pub sha: String,
}

#[derive(Default, Debug)]
pub struct Set {
    pub dir: PathBuf,
    pub id: String,
    pub whole: bool,
    pub images: Vec<Item>,
    pub release: Option<(String, bool)>,
    pub files: Vec<Item>,
    pub rescue: Option<Item>,
    pub trigger: Option<Item>,
    pub write: Option<Vec<String>>,
    pub text: String,
}

fn num(s: &str) -> Result<u64, String> {
    let r = match s.strip_prefix("0x") {
        Some(h) => u64::from_str_radix(h, 16),
        None => s.parse(),
    };
    r.map_err(|_| format!("manifest: not a number: {s}"))
}

impl Set {
    pub fn read(dir: &Path) -> Result<Set, String> {
        let path = dir.join("manifest");
        let text = step("read", &path.display().to_string(), || {
            std::fs::read_to_string(&path)
        })
        .map_err(|e| format!("{}: {e}", path.display()))?;
        let mut s = Set {
            dir: dir.to_path_buf(),
            text: text.clone(),
            ..Default::default()
        };
        let mut lines = text.lines();
        if lines.next() != Some("omc-set 1") {
            return Err("manifest: not an omc-set 1".into());
        }
        let item = |w: &[&str], name: &str, mode: u32| -> Result<Item, String> {
            Ok(Item {
                name: name.into(),
                file: w[0].into(),
                mode,
                len: num(w[1])?,
                sha: w[2].into(),
            })
        };
        let mut seen = std::collections::HashSet::new();
        for line in lines {
            let w: Vec<&str> = line.split(' ').collect();
            let key = match w[0] {
                "image" | "file" => format!("{} {}", w[0], w.get(1).unwrap_or(&"")),
                k => k.to_string(),
            };
            if !seen.insert(key) {
                return Err(format!("manifest: a second {line}"));
            }
            match (w[0], w.len()) {
                ("id", 2) => s.id = w[1].into(),
                ("form", 2) if w[1] == "whole" || w[1] == "release" => s.whole = w[1] == "whole",
                ("image", 5) => s.images.push(item(&w[2..], w[1], 0o644)?),
                ("release", 3) if w[2] == "proven" || w[2] == "candidate" => {
                    s.release = Some((w[1].into(), w[2] == "proven"))
                }
                ("file", 5) => {
                    let mode =
                        u32::from_str_radix(w[2], 8).map_err(|_| format!("manifest: {line}"))?;
                    s.files.push(Item {
                        mode,
                        ..item(&[w[1], w[3], w[4]], w[1], 0)?
                    })
                }
                ("rescue", 4) => s.rescue = Some(item(&w[1..], "rescue", 0o644)?),
                ("trigger", 4) => s.trigger = Some(item(&w[1..], "trigger", 0o644)?),
                ("write", _) if s.write.is_none() => {
                    s.write = Some(w[1..].iter().filter(|r| !r.is_empty()).map(|r| r.to_string()).collect())
                }
                _ => return Err(format!("manifest: {line}")),
            }
        }
        if s.id.is_empty() || s.id.contains(['/', ' ']) {
            return Err("manifest: no id".into());
        }
        for i in &s.images {
            let Some(&(_, _, size)) = mtd::STOCK.iter().find(|r| r.0 == i.name) else {
                return Err(format!("manifest: no region {}", i.name));
            };
            if !mtd::WRITTEN.contains(&i.name.as_str()) || i.len != size {
                return Err(format!(
                    "manifest: {} is not a region this job writes with an image of its size",
                    i.name
                ));
            }
        }
        for r in mtd::WRITTEN {
            if s.image(r).is_none() {
                return Err(format!("manifest: no {r} image"));
            }
        }
        if !seen.contains("form") {
            return Err("manifest: no form".into());
        }
        if s.write.is_none() {
            return Err("manifest: no write line".into());
        }
        if s.trigger.is_none() || s.rescue.is_none() {
            return Err("manifest: no trigger script or no rescue image".into());
        }
        if let Some(r) = s.write.iter().flatten().find(|r| !mtd::WRITTEN.contains(&r.as_str())) {
            return Err(format!("manifest: write {r}: not a region this job writes"));
        }
        if !s.whole && (s.release.is_none() || s.files.is_empty()) {
            return Err("manifest: a release set without its release".into());
        }
        if s.release
            .as_ref()
            .is_some_and(|r| r.0.is_empty() || r.0.contains(['/', ' ', '-']) || r.0.starts_with('.') || r.0.ends_with('.'))
        {
            return Err("manifest: a release id holds no /, space or - and neither starts nor ends with a dot".into());
        }
        for f in &s.files {
            if f.file.starts_with('/')
                || f.file
                    .split('/')
                    .any(|c| c.is_empty() || c == "." || c == "..")
            {
                return Err(format!(
                    "manifest: {} is not a path inside the release",
                    f.file
                ));
            }
        }
        Ok(s)
    }

    pub fn path(&self, item: &Item) -> PathBuf {
        if self.files.iter().any(|f| std::ptr::eq(f, item)) {
            self.dir.join("release").join(&item.file)
        } else {
            self.dir.join(&item.file)
        }
    }

    /// Every file of the set read whole against the manifest (the rescue image is the card's, beside the set).
    pub fn check(&self) -> Result<(), String> {
        let items = self.images.iter().chain(&self.files).chain(&self.trigger);
        for item in items {
            check_file(&self.path(item), item)?;
        }
        Ok(())
    }

    /// Whether the job may change the region (the manifest's `write` line, required).
    pub fn may_write(&self, region: &str) -> bool {
        self.write.iter().flatten().any(|r| r == region)
    }

    pub fn image(&self, region: &str) -> Option<&Item> {
        self.images.iter().find(|i| i.name == region)
    }

    /// The release's own manifest, which its directory on `/customer` keeps.
    pub fn release_manifest(&self) -> String {
        let (r, _) = self.release.as_ref().expect("a release set");
        let mut m = format!("omc-release 1\nrelease {r}\n");
        for f in &self.files {
            m += &format!("file {} {:o} {} {}\n", f.file, f.mode, f.len, f.sha);
        }
        m
    }
}

/// The file's length and sha256 against the item's, read a MiB per call.
pub fn check_file(path: &Path, item: &Item) -> Result<(), String> {
    let shown = path.display().to_string();
    let mut f =
        step("open", &shown, || std::fs::File::open(path)).map_err(|e| format!("{shown}: {e}"))?;
    let mut h = Sha256::new();
    let mut len = 0u64;
    let mut buf = vec![0u8; 1 << 20];
    loop {
        let n = step("hash", &shown, || {
            let mut got = 0;
            while got < buf.len() {
                match f.read(&mut buf[got..])? {
                    0 => break,
                    n => got += n,
                }
            }
            Ok(got)
        })
        .map_err(|e| format!("{shown}: {e}"))?;
        h.update(&buf[..n]);
        len += n as u64;
        if n < buf.len() {
            break;
        }
    }
    if len != item.len || h.hex() != item.sha {
        return Err(format!(
            "{shown}: not the manifest's {} ({len} bytes)",
            item.file
        ));
    }
    Ok(())
}
