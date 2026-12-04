//! The flash as the kernel shows it: the MTD map, read-only and write descriptors checked against it, and the block
//! by block write of a region.

use crate::step::{self, say, step};
use std::fs::File;
use std::io;
use std::os::fd::AsRawFd;
use std::os::unix::fs::{FileExt, MetadataExt};

pub const BLOCK: u64 = 0x10000;

/// The stock map, mtd0–mtd5, by name, offset and size, every partition with 64 KiB erase.
pub const STOCK: [(&str, u64, u64); 6] = [
    ("BOOT", 0x0, 0x70000),
    ("KERNEL", 0x70000, 0x210000),
    ("rootfs", 0x280000, 0x200000),
    ("miservice", 0x480000, 0x400000),
    ("customer", 0x880000, 0x610000),
    ("MISC", 0xE90000, 0xA0000),
];
/// 7.3's map adds the rest of the flash, read only.
pub const TAIL: (&str, u64, u64) = ("tail", 0xF30000, 0xD0000);
/// The regions the job may write, in its order.
pub const WRITTEN: [&str; 4] = ["customer", "miservice", "KERNEL", "rootfs"];

/// 7.3's partition parser keeps KERNEL, rootfs and miservice closed to writes until this is set; the vendor's 4.9 has
/// no such parameter and its partitions take writes.
const SYSTEM_WRITABLE: &str = "/sys/module/mxp/parameters/system_writable";

/// Opens the system's regions to writes, after the gate.
pub fn open_system() -> io::Result<()> {
    if !std::path::Path::new(SYSTEM_WRITABLE).exists() {
        return Ok(());
    }
    step("open", SYSTEM_WRITABLE, || std::fs::write(SYSTEM_WRITABLE, "1"))
}

/// Before a diagnostic hold: the system's regions closed to writes again and every MTD descriptor of this process
/// closed (the hold never returns to the code that owns them).
pub fn close_writes() {
    if std::path::Path::new(SYSTEM_WRITABLE).exists() {
        let _ = std::fs::write(SYSTEM_WRITABLE, "0");
    }
    for e in std::fs::read_dir("/proc/self/fd").into_iter().flatten().flatten() {
        let to = std::fs::read_link(e.path()).unwrap_or_default();
        if to.to_string_lossy().starts_with("/dev/mtd") {
            if let Ok(fd) = e.file_name().to_string_lossy().parse::<i32>() {
                unsafe { libc::close(fd) };
            }
        }
    }
}

/// No mount of a region the job writes (by any name the kernel takes for it: the block device's path or number,
/// `mtdN`, `mtd:NAME`) and no other process holding one of its devices open.
pub fn in_use(parts: &[Part]) -> Result<(), String> {
    let targets: Vec<&Part> = parts.iter().filter(|p| WRITTEN.contains(&p.name.as_str())).collect();
    let is_target = |dev: u64| {
        let (major, minor) = (libc::major(dev) as u64, libc::minor(dev) as u64);
        targets.iter().any(|p| {
            (major == MTD_CHAR_MAJOR && minor / 2 == p.index as u64) || (major == MTD_BLOCK_MAJOR && minor == p.index as u64)
        })
    };
    let mounts = std::fs::read_to_string("/proc/mounts").map_err(|e| format!("/proc/mounts: {e}"))?;
    for l in mounts.lines() {
        let src = l.split(' ').next().unwrap_or("");
        let named = targets.iter().any(|p| {
            src == format!("mtd{}", p.index) || src == format!("mtd:{}", p.name) || src.ends_with(&format!("/mtdblock{}", p.index))
        });
        let by_dev = std::fs::metadata(src).is_ok_and(|m| is_target(m.rdev()));
        if named || by_dev {
            return Err(format!("a region the job writes is mounted: {l}"));
        }
    }
    let me = std::process::id().to_string();
    for p in std::fs::read_dir("/proc").map_err(|e| format!("/proc: {e}"))?.flatten() {
        let pid = p.file_name().to_string_lossy().into_owned();
        if pid == me || !pid.bytes().all(|b| b.is_ascii_digit()) {
            continue;
        }
        for fd in std::fs::read_dir(p.path().join("fd")).into_iter().flatten().flatten() {
            if std::fs::metadata(fd.path()).is_ok_and(|m| {
                use std::os::unix::fs::FileTypeExt;
                let t = m.file_type();
                (t.is_char_device() || t.is_block_device()) && is_target(m.rdev())
            }) {
                return Err(format!("process {pid} holds a region the job writes open"));
            }
        }
    }
    Ok(())
}

#[derive(Clone, Debug, PartialEq)]
pub struct Part {
    pub index: u32,
    pub name: String,
    pub offset: u64,
    pub size: u64,
    pub erase: u64,
}

fn sysfs(index: u32, what: &str) -> Option<String> {
    std::fs::read_to_string(format!("/sys/class/mtd/mtd{index}/{what}"))
        .ok()
        .map(|s| s.trim().to_string())
}

/// The vendor's 4.9 kernel, which shows no partition's offset: there, and only there, each partition's offset is the
/// sum of the sizes before it (the stock parser registers MXPT's partitions in order, each where the last ends) and
/// the map must be the stock one.
fn stock_kernel() -> bool {
    std::fs::read_to_string("/proc/sys/kernel/osrelease").is_ok_and(|r| r.starts_with("4.9."))
}

/// The partition's offset: sysfs's, required on any kernel but the vendor's 4.9; `stock` there.
fn offset_of(index: u32, stock: u64) -> io::Result<u64> {
    if stock_kernel() {
        return Ok(stock);
    }
    sysfs(index, "offset")
        .and_then(|s| s.parse().ok())
        .ok_or_else(|| io::Error::other(format!("mtd{index}: the kernel gives no offset")))
}

/// /proc/mtd, each partition's offset from sysfs (on the vendor's 4.9, the sum of the sizes before it).
pub fn read_map() -> io::Result<Vec<Part>> {
    let text = std::fs::read_to_string("/proc/mtd")?;
    let mut parts = Vec::new();
    let mut next = 0u64;
    for line in text.lines().skip(1) {
        let mut w = line.split_whitespace();
        let (Some(dev), Some(size), Some(erase)) = (w.next(), w.next(), w.next()) else {
            continue;
        };
        let name = line.split('"').nth(1).unwrap_or("").to_string();
        let index: u32 = dev
            .trim_start_matches("mtd")
            .trim_end_matches(':')
            .parse()
            .map_err(|_| step::eio())?;
        let size = u64::from_str_radix(size, 16).map_err(|_| step::eio())?;
        let erase = u64::from_str_radix(erase, 16).map_err(|_| step::eio())?;
        let offset = offset_of(index, next)?;
        next = offset + size;
        parts.push(Part {
            index,
            name,
            offset,
            size,
            erase,
        });
    }
    Ok(parts)
}

/// The map is one of the two this job knows: the stock one, or 7.3's with `tail`.
pub fn check_map(parts: &[Part]) -> Result<&'static str, String> {
    let want = |n: usize| {
        STOCK
            .iter()
            .chain(std::iter::once(&TAIL))
            .take(n)
            .enumerate()
            .map(|(i, &(name, offset, size))| Part {
                index: i as u32,
                name: name.into(),
                offset,
                size,
                erase: BLOCK,
            })
    };
    let stock = stock_kernel();
    match parts.len() {
        6 if parts.iter().cloned().eq(want(6)) => Ok("stock"),
        7 if !stock && parts.iter().cloned().eq(want(7)) => Ok("7.3"),
        _ => Err(format!(
            "the flash's map is neither of the two known: {}",
            parts
                .iter()
                .map(|p| format!(
                    "mtd{} {} {:#x}+{:#x}/{:#x}",
                    p.index, p.name, p.offset, p.size, p.erase
                ))
                .collect::<Vec<_>>()
                .join(", ")
        )),
    }
}

#[repr(C)]
#[derive(Default)]
struct MtdInfo {
    kind: u8,
    flags: u32,
    size: u32,
    erasesize: u32,
    writesize: u32,
    oobsize: u32,
    padding: u64,
}
#[repr(C)]
struct EraseInfo {
    start: u32,
    length: u32,
}
const MEMGETINFO: u32 = 0x8020_4D01; // _IOR('M', 1, struct mtd_info_user)
const MEMERASE: u32 = 0x4008_4D02; // _IOW('M', 2, struct erase_info_user)
const MTD_CHAR_MAJOR: u64 = 90;
const MTD_BLOCK_MAJOR: u64 = 31;

pub struct Dev {
    pub part: Part,
    pub file: File,
}

impl Dev {
    /// Opens the partition read only, or for writing, and checks that the descriptor is the device of the map:
    /// the device number, the name and offset sysfs gives now, and the size and erase size the device gives.
    pub fn open(part: &Part, write: bool) -> Result<Dev, String> {
        let path = format!("/dev/mtd{}", part.index);
        let file = step("open", &path, || {
            std::fs::OpenOptions::new()
                .read(true)
                .write(write)
                .open(&path)
        })
        .map_err(|e| format!("{path}: {e}"))?;
        let rdev = file.metadata().map_err(|e| format!("{path}: {e}"))?.rdev();
        let (major, minor) = (libc::major(rdev) as u64, libc::minor(rdev) as u64);
        let mut info = MtdInfo::default();
        let r = unsafe { libc::ioctl(file.as_raw_fd(), MEMGETINFO as _, &mut info) };
        let name = sysfs(part.index, "name").unwrap_or_default();
        let offset = offset_of(part.index, part.offset).map_err(|e| format!("{path}: {e}"))?;
        if r != 0
            || major != MTD_CHAR_MAJOR
            || minor != 2 * part.index as u64
            || name != part.name
            || offset != part.offset
            || info.size as u64 != part.size
            || info.erasesize as u64 != part.erase
        {
            return Err(format!(
                "{path} opened is not {} of the map: device {major}:{minor}, name {name}, offset {offset:#x}, size \
                 {:#x}, erase {:#x}",
                part.name, info.size, info.erasesize
            ));
        }
        Ok(Dev {
            part: part.clone(),
            file,
        })
    }

    pub fn read(&self, at: u64, len: usize, what: &str) -> io::Result<Vec<u8>> {
        let mut buf = vec![0u8; len];
        step("read", what, || self.file.read_exact_at(&mut buf, at))?;
        Ok(buf)
    }

    /// The whole partition, a block per call.
    pub fn read_all(&self) -> io::Result<Vec<u8>> {
        let mut out = Vec::with_capacity(self.part.size as usize);
        for at in (0..self.part.size).step_by(BLOCK as usize) {
            out.extend(self.read(at, BLOCK as usize, &format!("{} {at:#x}", self.part.name))?);
        }
        Ok(out)
    }

    /// Makes the partition equal to `image` (its length the partition's): each block erased, written and read back.
    pub fn write_all(&self, image: &[u8]) -> Result<(), String> {
        let name = &self.part.name;
        if image.len() as u64 != self.part.size || !WRITTEN.contains(&name.as_str()) {
            return Err(format!(
                "{name}: not a region this job writes with an image of its size"
            ));
        }
        let fd = self.file.as_raw_fd();
        for at in (0..self.part.size).step_by(BLOCK as usize) {
            let block = &image[at as usize..(at + BLOCK) as usize];
            let e = EraseInfo {
                start: at as u32,
                length: BLOCK as u32,
            };
            step("erase", &format!("{name} {at:#x}"), || {
                if unsafe { libc::ioctl(fd, MEMERASE as _, &e) } != 0 {
                    return Err(io::Error::last_os_error());
                }
                Ok(())
            })
            .map_err(|err| format!("{name}: erase at {at:#x}: {err}"))?;
            step("write", &format!("{name} {at:#x}"), || {
                if step::torn() {
                    self.file.write_all_at(&block[..block.len() / 2], at)?;
                    return Ok(());
                }
                self.file.write_all_at(block, at)
            })
            .map_err(|err| format!("{name}: write at {at:#x}: {err}"))?;
            let back = self
                .read(at, BLOCK as usize, &format!("{name} {at:#x} back"))
                .map_err(|err| format!("{name}: read back at {at:#x}: {err}"))?;
            if back != block {
                return Err(format!("{name}: the block at {at:#x} reads back different"));
            }
        }
        say(&format!(
            "{name}: {} blocks written and read back",
            self.part.size / BLOCK
        ));
        Ok(())
    }
}
