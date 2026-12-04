//! File-system calls of the job, each one a step: mounts, files written and read back, links, renames.

use crate::hash::Sha256;
use crate::step::step;
use std::ffi::CString;
use std::io::{self, Read, Write};
use std::os::unix::fs::PermissionsExt;
use std::path::Path;

fn c(s: &str) -> CString {
    CString::new(s).expect("no NUL in a path")
}

fn os(r: libc::c_int) -> io::Result<()> {
    if r == 0 {
        Ok(())
    } else {
        Err(io::Error::last_os_error())
    }
}

pub fn mount(source: &str, at: &Path, fstype: &str, read_only: bool) -> io::Result<()> {
    let at_s = at.display().to_string();
    step("mount", &format!("{source} {at_s}"), || {
        std::fs::create_dir_all(at)?;
        let flags = if read_only { libc::MS_RDONLY } else { 0 };
        os(unsafe {
            libc::mount(
                c(source).as_ptr(),
                c(&at_s).as_ptr(),
                c(fstype).as_ptr(),
                flags,
                std::ptr::null(),
            )
        })
    })
}

/// Never lazy: a mount still in use stays, and the call fails.
pub fn umount(at: &Path) -> io::Result<()> {
    let at_s = at.display().to_string();
    step("umount", &at_s, || {
        os(unsafe { libc::umount2(c(&at_s).as_ptr(), 0) })
    })
}

/// Whether /proc/mounts names `at` as a mount point, or `source` as a mounted device.
pub fn mounted(at: &Path, sources: &[String]) -> io::Result<bool> {
    let m = std::fs::read_to_string("/proc/mounts")?;
    let at_s = at.display().to_string();
    Ok(m.lines().any(|l| {
        let mut w = l.split(' ');
        let (src, dir) = (w.next().unwrap_or(""), w.next().unwrap_or(""));
        dir == at_s || sources.iter().any(|s| s == src)
    }))
}

pub fn sync() -> io::Result<()> {
    step("sync", "", || {
        unsafe { libc::sync() };
        Ok(())
    })
}

/// The file system holding `at` written out, with its write-back error (unlike sync).
pub fn syncfs(at: &Path) -> io::Result<()> {
    step("sync", &at.display().to_string(), || {
        let f = std::fs::File::open(at)?;
        if unsafe { libc::syncfs(std::os::fd::AsRawFd::as_raw_fd(&f)) } != 0 {
            return Err(io::Error::last_os_error());
        }
        Ok(())
    })
}

pub fn fsync_dir(dir: &Path) -> io::Result<()> {
    step("fsync", &dir.display().to_string(), || {
        std::fs::File::open(dir)?.sync_all()
    })
}

/// `data` into `path` a MiB per call, fsynced, then read back whole.
pub fn write_file(path: &Path, data: &[u8], mode: u32) -> io::Result<()> {
    let shown = path.display().to_string();
    let mut f = step("create", &shown, || {
        let f = std::fs::File::create(path)?;
        f.set_permissions(std::fs::Permissions::from_mode(mode))?;
        Ok(f)
    })?;
    for chunk in data.chunks(1 << 20) {
        step("file-write", &shown, || f.write_all(chunk))?;
    }
    step("fsync", &shown, || f.sync_all())?;
    drop(f);
    if read_sha(path)? != crate::hash::sha256(data) {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            format!("{shown} reads back different"),
        ));
    }
    Ok(())
}

pub fn read_file(path: &Path) -> io::Result<Vec<u8>> {
    let shown = path.display().to_string();
    let mut f = step("open", &shown, || std::fs::File::open(path))?;
    let mut out = Vec::new();
    loop {
        let mut buf = vec![0u8; 1 << 20];
        let n = step("file-read", &shown, || {
            let mut got = 0;
            while got < buf.len() {
                match f.read(&mut buf[got..])? {
                    0 => break,
                    n => got += n,
                }
            }
            Ok(got)
        })?;
        out.extend_from_slice(&buf[..n]);
        if n < buf.len() {
            return Ok(out);
        }
    }
}

pub fn read_sha(path: &Path) -> io::Result<String> {
    let mut h = Sha256::new();
    h.update(&read_file(path)?);
    Ok(h.hex())
}

pub fn rename(from: &Path, to: &Path) -> io::Result<()> {
    step(
        "rename",
        &format!("{} {}", from.display(), to.display()),
        || std::fs::rename(from, to),
    )
}

pub fn unlink(path: &Path) -> io::Result<()> {
    step("unlink", &path.display().to_string(), || {
        std::fs::remove_file(path)
    })
}

pub fn symlink(target: &str, path: &Path) -> io::Result<()> {
    step("symlink", &path.display().to_string(), || {
        std::os::unix::fs::symlink(target, path)
    })
}

pub fn mkdir(path: &Path) -> io::Result<()> {
    step("mkdir", &path.display().to_string(), || {
        std::fs::create_dir(path)
    })
}

/// A directory and everything in it, deepest first, each removal a call.
pub fn remove_tree(path: &Path) -> io::Result<()> {
    let meta = std::fs::symlink_metadata(path)?;
    if meta.is_dir() {
        for e in std::fs::read_dir(path)? {
            remove_tree(&e?.path())?;
        }
        step("rmdir", &path.display().to_string(), || {
            std::fs::remove_dir(path)
        })
    } else {
        unlink(path)
    }
}

pub fn readlink(path: &Path) -> Option<String> {
    std::fs::read_link(path)
        .ok()
        .map(|p| p.display().to_string())
}

/// Makes `link` name `target`: `link.new` made and renamed over it, the directory synced, and the link read back
/// from the file system: that reading, not the rename's return, says which target is published.
pub fn relink(link: &Path, target: &str) -> Result<(), String> {
    let new = link.with_extension("new");
    if std::fs::symlink_metadata(&new).is_ok() {
        unlink(&new).map_err(|e| format!("{}: {e}", new.display()))?;
    }
    symlink(target, &new).map_err(|e| format!("{}: {e}", new.display()))?;
    let renamed = rename(&new, link);
    let dir = link.parent().expect("a link in a directory");
    fsync_dir(dir)
        .and_then(|_| sync())
        .map_err(|e| format!("{}: {e}", dir.display()))?;
    match readlink(link) {
        Some(t) if t == target => {
            if let Err(e) = renamed {
                crate::step::say(&format!(
                    "{}: the rename failed ({e}), yet the link reads back naming {target}",
                    link.display()
                ));
            }
            Ok(())
        }
        t => Err(format!("{} reads back {t:?}, not {target}", link.display())),
    }
}
