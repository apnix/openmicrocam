//! `/customer` brought to a release R on its mounted JFFS2: `rel/<R>.<n>/` holds a release with its own manifest,
//! `current` names the release the boot starts, `proven` the last one the laptop's cold-boot check confirmed.

use crate::fsx;
use crate::set::Set;
use crate::step::say;
use std::path::Path;

/// The owner's files, outside `rel/`.
pub const OWNER_FILES: [&str; 3] = ["config.toml", "settings.json", "shadow"];
const MANIFEST: &str = "MANIFEST";
const STAGING: &str = ".staging";

/// The directory's manifest when every file it names reads back as named.
fn valid(rel: &Path, name: &str) -> Option<String> {
    let dir = rel.join(name);
    let text = std::fs::read_to_string(dir.join(MANIFEST)).ok()?;
    for line in text.lines() {
        let w: Vec<&str> = line.split(' ').collect();
        if w[0] == "file" && w.len() == 5 {
            let meta = std::fs::symlink_metadata(dir.join(w[1])).ok()?;
            if !meta.is_file()
                || meta.len().to_string() != w[3]
                || fsx::read_sha(&dir.join(w[1])).ok()? != w[4]
            {
                return None;
            }
        }
    }
    Some(text)
}

/// The directory a link names, when it names one in `rel/`.
fn target(mnt: &Path, link: &str) -> Option<String> {
    let t = fsx::readlink(&mnt.join(link))?;
    let name = t.strip_prefix("rel/")?;
    (!name.is_empty() && !name.contains('/')).then(|| name.to_string())
}

/// A directory of release `r`: `r-N`, N its number (a release id holds no `-`: `1.0.3-1` is 1.0.3's first).
fn of_release(name: &str, r: &str) -> bool {
    name.rsplit_once('-').is_some_and(|(a, n)| a == r && n.parse::<u64>().is_ok())
}

fn seq(name: &str) -> u64 {
    name.rsplit_once('-')
        .and_then(|(_, n)| n.parse().ok())
        .unwrap_or(0)
}

pub fn has_rel(mnt: &Path) -> bool {
    std::fs::symlink_metadata(mnt.join("rel")).is_ok_and(|m| m.is_dir())
}

/// A release into /customer, steps 2 to 7 of the release rule.
pub fn release(set: &Set, mnt: &Path) -> Result<(), String> {
    let (r, proven) = set.release.clone().expect("a release set");
    let want = set.release_manifest();
    let rel = mnt.join("rel");
    let e = |what: &str, err: std::io::Error| format!("{what}: {err}");

    // 2. the kept directory, and `current` brought to it
    let (pt, ct) = (target(mnt, "proven"), target(mnt, "current"));
    let kept = pt
        .clone()
        .filter(|n| valid(&rel, n).is_some())
        .or(ct.clone());
    let kept = kept.filter(|n| valid(&rel, n).is_some());
    if let Some(k) = &kept {
        if ct.as_ref() != Some(k) {
            say(&format!("current brought back to the kept release {k}"));
            fsx::relink(&mnt.join("current"), &format!("rel/{k}"))?;
        }
    }

    // 3. R's valid directory selected; every other entry but the kept one deleted
    let names: Vec<String> = std::fs::read_dir(&rel)
        .map_err(|err| e("rel", err))?
        .filter_map(|d| d.ok().map(|d| d.file_name().to_string_lossy().into_owned()))
        .collect();
    let selected = names
        .iter()
        .find(|n| of_release(n, &r) && valid(&rel, n).as_ref() == Some(&want));
    let selected = selected.cloned();
    for n in &names {
        if Some(n) != kept.as_ref() && Some(n) != selected.as_ref() {
            say(&format!("rel/{n} deleted"));
            fsx::remove_tree(&rel.join(n)).map_err(|err| e(n, err))?;
        }
    }
    for left in ["current.new", "proven.new"] {
        if std::fs::symlink_metadata(mnt.join(left)).is_ok() {
            fsx::unlink(&mnt.join(left)).map_err(|err| e(left, err))?;
        }
    }

    let name = match selected {
        Some(n) => n,
        None => {
            // 4. staged, synced and read back
            let staging = rel.join(STAGING);
            fsx::mkdir(&staging).map_err(|err| e(STAGING, err))?;
            for f in &set.files {
                let to = staging.join(&f.file);
                let parent = to.parent().expect("inside staging");
                if !parent.exists() {
                    let mut p = staging.clone();
                    for c in Path::new(&f.file).parent().expect("a file").components() {
                        p.push(c);
                        if !p.exists() {
                            fsx::mkdir(&p).map_err(|err| e(&f.file, err))?;
                        }
                    }
                }
                let data = fsx::read_file(&set.path(f)).map_err(|err| e(&f.file, err))?;
                fsx::write_file(&to, &data, f.mode).map_err(|err| e(&f.file, err))?;
            }
            fsx::write_file(&staging.join(MANIFEST), want.as_bytes(), 0o644)
                .map_err(|err| e(MANIFEST, err))?;
            fsx::fsync_dir(&staging).map_err(|err| e(STAGING, err))?;
            if valid(&rel, STAGING).as_ref() != Some(&want) {
                return Err("the staged release reads back different".into());
            }
            // 5. renamed to a name no entry and no link holds
            let n = names
                .iter()
                .map(|n| seq(n))
                .chain(pt.iter().chain(&ct).map(|n| seq(n)))
                .max()
                .unwrap_or(0)
                + 1;
            let name = format!("{r}-{n}");
            let renamed = fsx::rename(&staging, &rel.join(&name));
            let synced = fsx::fsync_dir(&rel).and_then(|_| fsx::sync());
            if valid(&rel, &name).as_ref() != Some(&want) {
                return Err(format!(
                    "rel/{name} after the rename: {renamed:?} {synced:?}"
                ));
            }
            synced.map_err(|err| e("rel", err))?;
            name
        }
    };

    // 6. current, then 7. proven
    fsx::relink(&mnt.join("current"), &format!("rel/{name}"))?;
    if proven {
        fsx::relink(&mnt.join("proven"), &format!("rel/{name}"))?;
    } else if std::fs::symlink_metadata(mnt.join("proven")).is_ok() {
        let pt = target(mnt, "proven");
        if pt.as_ref().map_or(true, |n| valid(&rel, n).is_none()) {
            say("proven names no valid release: removed");
            fsx::unlink(&mnt.join("proven")).map_err(|err| e("proven", err))?;
            fsx::fsync_dir(mnt)
                .and_then(|_| fsx::sync())
                .map_err(|err| e("/customer", err))?;
        }
    }
    check(mnt, &r, &want)
}

/// Done: `current` names R's valid directory, `proven` is absent or names a valid one.
pub fn check(mnt: &Path, r: &str, want: &str) -> Result<(), String> {
    let rel = mnt.join("rel");
    let cur = target(mnt, "current").ok_or("current names no release")?;
    if !of_release(&cur, r) || valid(&rel, &cur).as_deref() != Some(want) {
        return Err(format!("current names rel/{cur}, not a valid {r}"));
    }
    if std::fs::symlink_metadata(mnt.join("proven")).is_ok() {
        let p = target(mnt, "proven").ok_or("proven names no release")?;
        valid(&rel, &p).ok_or(format!("proven names rel/{p}, not valid"))?;
    }
    say(&format!(
        "/customer: current rel/{cur}, proven {:?}",
        target(mnt, "proven")
    ));
    Ok(())
}

/// The owner's files that read whole.
pub fn owner_files(mnt: &Path) -> Vec<(String, Vec<u8>)> {
    OWNER_FILES
        .iter()
        .filter_map(|n| {
            fsx::read_file(&mnt.join(n))
                .ok()
                .map(|d| (n.to_string(), d))
        })
        .collect()
}

/// The owner's files written over the image's, each fsynced and read back.
pub fn put_owner_files(mnt: &Path, files: &[(String, Vec<u8>)]) -> Result<(), String> {
    for (n, d) in files {
        let mode = if n == "shadow" { 0o600 } else { 0o644 };
        fsx::write_file(&mnt.join(n), d, mode).map_err(|e| format!("{n}: {e}"))?;
    }
    fsx::fsync_dir(mnt)
        .and_then(|_| fsx::sync())
        .map_err(|e| format!("/customer: {e}"))
}

/// `omc-flash confirm SET`: the directory `current` names, valid and holding exactly the set's release, becomes
/// `proven`'s target. Returns it.
pub fn confirm(mnt: &Path, set: &Set) -> Result<String, String> {
    let (r, _) = set.release.as_ref().ok_or("a whole set: there is no release to confirm")?;
    let rel = mnt.join("rel");
    let cur = target(mnt, "current").ok_or("current names no release")?;
    let text =
        valid(&rel, &cur).ok_or(format!("rel/{cur}: its files do not match its manifest"))?;
    if !of_release(&cur, r) || text != set.release_manifest() {
        return Err(format!("current names rel/{cur}, not the set {}'s release {r}", set.id));
    }
    fsx::relink(&mnt.join("proven"), &format!("rel/{cur}"))?;
    Ok(format!("rel/{cur}"))
}
