//! The card's root directory read from its block device itself (O_DIRECT, past every cache): the names on it, or the
//! read error. Linux's FAT skips a directory block it cannot read and answers ENOENT, logging that at a limited rate,
//! so a lookup cannot prove a name absent; this read can. FAT32 with its root at cluster 2 and FAT16, 512-byte
//! sectors; the names both Linux and the stock U-Boot can find.

use crate::step::step;
use std::io;
use std::os::unix::fs::{FileExt, OpenOptionsExt};

const SECTOR: u64 = 512;

/// The root's names, each long name and each short name (8.3) as written; the caller compares them without case, as
/// VFAT and U-Boot look a name up. The file system must be synced before (its dirty blocks are not on the card yet).
pub fn root_names(dev: &str) -> Result<Vec<String>, String> {
    let f = std::fs::OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_DIRECT)
        .open(dev)
        .map_err(|e| format!("{dev}: {e}"))?;
    let read = |sector: u64, count: u64| -> Result<Vec<u8>, String> {
        step("dir-read", &format!("{dev} sector {sector}"), || read_direct(&f, sector, count))
            .map_err(|e| format!("the card's root directory: read error at sector {sector}: {e}"))
    };
    let b = read(0, 1)?;
    let u16_at = |o: usize| u16::from_le_bytes([b[o], b[o + 1]]) as u64;
    let u32_at = |o: usize| u32::from_le_bytes([b[o], b[o + 1], b[o + 2], b[o + 3]]) as u64;
    let (bps, spc, reserved, fats, root_entries) = (u16_at(11), b[13] as u64, u16_at(14), b[16] as u64, u16_at(17));
    let fat_size = if u16_at(22) != 0 { u16_at(22) } else { u32_at(36) };
    if b[510..512] != [0x55, 0xAA] || bps != SECTOR || !spc.is_power_of_two() || fats == 0 || fat_size == 0 {
        return Err("the card's first sector is no FAT boot sector of 512-byte sectors".into());
    }
    let root = reserved + fats * fat_size;
    // the whole root, every entry: the stock U-Boot can read a long name's slots past a mark Linux stops at
    let mut raw = Vec::new();
    if root_entries != 0 {
        // FAT16: the root a fixed area after the FATs
        raw = read(root, (root_entries * 32).div_ceil(SECTOR))?;
    } else {
        // FAT32: a chain of clusters from the boot sector's root cluster; the stock U-Boot reads its first cluster at
        // the data area's start (cluster 2) whatever the boot sector says, so only a root at 2 is one both readers see
        let mut cluster = u32_at(44);
        if cluster != 2 {
            return Err(format!("the card's root directory starts at cluster {cluster}, not 2: the stock U-Boot reads another"));
        }
        for _ in 0..1 << 16 {
            if !(2..0x0FFF_FFF7).contains(&cluster) {
                return Err(format!("the card's root directory: cluster {cluster:#x} in its chain"));
            }
            raw.extend(read(root + (cluster - 2) * spc, spc)?);
            let at = cluster * 4;
            let e = read(reserved + at / SECTOR, 1)?;
            let o = (at % SECTOR) as usize;
            cluster = u32::from_le_bytes([e[o], e[o + 1], e[o + 2], e[o + 3]]) as u64 & 0x0FFF_FFFF;
            if cluster >= 0x0FFF_FFF8 {
                break;
            }
        }
        if cluster < 0x0FFF_FFF8 {
            return Err("the card's root directory: its chain does not end".into());
        }
    }
    let entries: Vec<[u8; 32]> = raw.chunks_exact(32).map(|e| e.try_into().expect("32 bytes")).collect();
    names(&entries)
}

/// `count` sectors from `sector`, into a buffer aligned for O_DIRECT; short is an error.
fn read_direct(f: &std::fs::File, sector: u64, count: u64) -> io::Result<Vec<u8>> {
    let len = (count * SECTOR) as usize;
    let mut raw = vec![0u8; len + 4096];
    let skip = raw.as_ptr().align_offset(4096);
    let buf = &mut raw[skip..skip + len];
    let mut got = 0;
    while got < len {
        match f.read_at(&mut buf[got..], sector * SECTOR + got as u64)? {
            0 => return Err(io::Error::new(io::ErrorKind::UnexpectedEof, "past the card's end")),
            n => got += n,
        }
    }
    Ok(buf.to_vec())
}

/// A short entry's name as the stock U-Boot builds it: the base up to its first space or NUL, then `.` and the
/// extension up to its first space or NUL when its first byte is neither; a first 0x05 read as 0xE5.
fn short_name(e: &[u8]) -> String {
    let upto = |b: &[u8]| b.iter().take_while(|&&c| c & 0xDF != 0).copied().collect::<Vec<u8>>();
    let mut n = upto(&e[..8]);
    if n.first() == Some(&0x05) {
        n[0] = 0xE5;
    }
    if e[8] & 0xDF != 0 {
        n.push(b'.');
        n.extend(upto(&e[8..11]));
    }
    n.iter().map(|&b| b as char).collect()
}

/// Every name the stock U-Boot's lookup can match in
/// the root, with Linux's reading of each long name beside it; a chain the two could read differently is an error.
/// U-Boot goes entry by entry up to a plain entry starting with NUL, skips 0xE5, and matches a plain entry's short
/// name. At a long name's first slot (attribute 0x0F, 0x40 in its first byte) it counts its slots down by their
/// first bytes alone: when they count, the long name is the low bytes of the slots' UTF-16 units, last slot first,
/// and the entry after the slots, whatever it is, is the file; when they do not, the first slot itself is matched as
/// a short entry.
fn names(entries: &[[u8; 32]]) -> Result<Vec<String>, String> {
    const AT: [usize; 13] = [1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30];
    let mut out = Vec::new();
    for (i, e) in entries.iter().enumerate() {
        if e[0] == 0xE5 {
            continue;
        }
        if e[11] & 0x08 == 0 {
            if e[0] == 0x00 {
                return Ok(out);
            }
            out.push(short_name(e));
            continue;
        }
        if e[11] & 0x0F != 0x0F || e[0] & 0x40 == 0 {
            continue;
        }
        let count = (e[0] & 0xBF) as usize;
        let slots = entries.get(i..i + count);
        let counts = (1..10).contains(&count)
            && slots.is_some_and(|s| s.iter().enumerate().all(|(k, x)| (x[0] & 0xBF) as usize == count - k));
        if !counts {
            out.push(short_name(e));
            continue;
        }
        let file = entries.get(i + count).ok_or("the card's root directory: a long name runs past its end")?;
        let lfn = slots.expect("counted").iter().all(|x| x[11] & 0x0F == 0x0F);
        if !lfn || file[0] == 0x00 || file[0] == 0xE5 || file[11] & 0x08 != 0 {
            return Err(format!(
                "the card's root directory: entry {i} starts a long name whose slots or file entry the stock U-Boot \
                 and Linux would read differently"
            ));
        }
        let units: Vec<u16> = slots
            .expect("counted")
            .iter()
            .rev()
            .flat_map(|x| AT.map(|o| u16::from_le_bytes([x[o], x[o + 1]])))
            .collect();
        out.push(String::from_utf16_lossy(&units.iter().copied().take_while(|&u| u != 0).collect::<Vec<u16>>()));
        let mut low: Vec<u8> = units.iter().map(|u| *u as u8).take_while(|&b| b != 0).collect();
        if low.first() == Some(&0x05) {
            low[0] = 0xE5;
        }
        out.push(low.iter().map(|&b| b as char).collect());
        out.push(short_name(file));
    }
    Ok(out)
}
