//! The read-only gate: before anything is opened for writing, the flash's map, the bytes nothing writes, U-Boot's
//! environment and the staged set are what the job expects.

use crate::hash::{crc32, sha256};
use crate::mtd::{self, Dev, Part};
use crate::set::Set;
use std::collections::HashMap;

const ENV_AT: u64 = 0x6F000; // UBOOT_ENV in BOOT: CRC-32 (little endian), then KEY=VALUE\0 … \0
const ENV_SIZE: usize = 0x1000;

/// The bytes nothing writes, as the three dumps on hand have them: IPL, IPL_CUST, MXPT and U-Boot in BOOT up to its
/// environment; MISC whole, the stock one or the stock one with our boot logo in place of the vendor's (the
/// `sigmastar1024_600.jpg` data only: camera/boot-logo.jpg padded with zeros to the stock file's size).
const KNOWN: [(&str, u64, u64, &[&str]); 2] = [
    ("BOOT", 0x0, 0x6F000, &["ecdf90434846311fc18cc073ca2f2f2085dcd95ec0696955bb7593f6a9cfe59c"]),
    ("MISC", 0x0, 0xA0000, &[
        "7c6759ed6cbc130ba27bc3d3e756d7d2c77fd4c11c179e17a78ce52cbf948e50",
        "dffded4412be81838b844e8ca4030de02dca4362b7671f19d1eeeae04e44552e",
    ]),
];

enum Rule {
    Is(&'static str),
    Unset,
    OneOf(&'static [&'static str]),
    Word(&'static str),
}

/// U-Boot's environment as the stock `bootcmd` needs it to boot KERNEL: the uImage read whole and booted, no OTA or
/// card upgrade pending, the card's trigger under one of the two names, the stock memory reserve for the logo.
const ENV: [(&str, Rule); 8] = [
    ("bootcmd", Rule::Is("bootlogo 0 0 0 0; sf probe 0;sf read 0x22000000 ${sf_kernel_start} ${sf_kernel_size}; bootm 0x22000000")),
    ("sf_kernel_start", Rule::Is("70000")),
    ("sf_kernel_size", Rule::Is("210000")),
    ("verify", Rule::Unset),
    ("sdautoupgrade", Rule::Unset),
    ("ota_upgrade_status", Rule::Is("0")),
    ("SdUpgradeImage", Rule::OneOf(&crate::card::TRIGGERS)),
    ("bootargs", Rule::Word("mmap_reserved=fb,miu=0,sz=0x800000,max_start_off=0xF700000,max_end_off=0xFF00000")),
];

pub fn env(boot: &[u8]) -> Result<HashMap<String, String>, String> {
    let e = &boot[ENV_AT as usize..ENV_AT as usize + ENV_SIZE];
    if u32::from_le_bytes([e[0], e[1], e[2], e[3]]) != crc32(&e[4..]) {
        return Err("U-Boot's environment: its CRC fails".into());
    }
    let mut out = HashMap::new();
    for kv in e[4..].split(|&b| b == 0).take_while(|kv| !kv.is_empty()) {
        let kv = String::from_utf8_lossy(kv);
        let (k, v) = kv.split_once('=').unwrap_or((&kv, ""));
        out.insert(k.to_string(), v.to_string());
    }
    Ok(out)
}

fn check_env(env: &HashMap<String, String>) -> Result<(), String> {
    for (key, rule) in &ENV {
        let have = env.get(*key);
        let ok = match rule {
            Rule::Is(v) => have.is_some_and(|h| h == v),
            Rule::Unset => have.is_none(),
            Rule::OneOf(vs) => have.is_some_and(|h| vs.contains(&h.as_str())),
            Rule::Word(w) => have.is_some_and(|h| h.split(' ').any(|x| x == *w)),
        };
        if !ok {
            return Err(format!("U-Boot's environment: {key} is {have:?}, not as the stock boot needs it"));
        }
    }
    Ok(())
}

/// The map, the known bytes, the environment and the set, all read only. Returns the map's partitions and the
/// environment.
pub fn run(set: &Set) -> Result<(Vec<Part>, HashMap<String, String>), String> {
    let parts = mtd::read_map().map_err(|e| format!("/proc/mtd: {e}"))?;
    let map = mtd::check_map(&parts)?;
    crate::step::say(&format!("the flash's map: the {map} one"));
    let mut boot = None;
    for (region, start, end, sha) in KNOWN {
        let part = parts
            .iter()
            .find(|p| p.name == region)
            .ok_or(format!("no region {region}"))?;
        let dev = Dev::open(part, false)?;
        let bytes = dev.read_all().map_err(|e| format!("{region}: {e}"))?;
        if !sha.contains(&sha256(&bytes[start as usize..end as usize]).as_str()) {
            return Err(format!(
                "{region} {start:#x}-{end:#x} is not the known-good bytes"
            ));
        }
        if region == "BOOT" {
            boot = Some(bytes);
        }
    }
    let env = env(&boot.expect("BOOT is known"))?;
    check_env(&env)?;
    set.check()?;
    Ok((parts, env))
}
