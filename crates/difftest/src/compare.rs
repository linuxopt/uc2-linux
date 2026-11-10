//! Comparing native and lifted outcomes.

use crate::case::{Case, DATA, Outcome, STACK};
use std::fmt;

/// One differing field of one case.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Mismatch {
    pub case: String,
    /// `EAX`, `EFLAGS.ZF`, `mem[0x00108004]`, `ST(0)`, `XMM1`, `MXCSR.flags`,
    /// `FTOP`, `FSW.C1`, `FTW`, `FCW`, `MXCSR.control`, `status`, `mem`.
    pub field: String,
    pub native: String,
    pub lifted: String,
}

impl fmt::Display for Mismatch {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(
            f,
            "case {:?}: {}: native {}, lifted {}",
            self.case, self.field, self.native, self.lifted
        )
    }
}

/// Differing memory words reported per case before summarizing.
const MEM_REPORT_LIMIT: usize = 32;

const GPR: [&str; 8] = ["EAX", "ECX", "EDX", "EBX", "ESP", "EBP", "ESI", "EDI"];

fn eflags_bit_name(bit: u32) -> String {
    match bit {
        0 => "CF".into(),
        2 => "PF".into(),
        4 => "AF".into(),
        6 => "ZF".into(),
        7 => "SF".into(),
        10 => "DF".into(),
        11 => "OF".into(),
        b => format!("bit{b}"),
    }
}

pub(crate) fn status_text(s: u32) -> String {
    match s {
        0 => "ok".into(),
        0x100..=0x1FF => {
            let sig = s - 0x100;
            let name = match sig {
                4 => " (SIGILL)",
                5 => " (SIGTRAP)",
                6 => " (SIGABRT)",
                7 => " (SIGBUS)",
                8 => " (SIGFPE)",
                11 => " (SIGSEGV)",
                14 => " (SIGALRM: timed out)",
                _ => "",
            };
            format!("killed by signal {sig}{name}")
        }
        _ => format!("exited with code {}", s.wrapping_sub(0x200)),
    }
}

/// Monotonic integer key of an 80-bit extended value's magnitude (explicit
/// integer bit dropped, so adjacent representable values differ by 1).
fn ext_key(v: &[u8; 10]) -> (bool, u128) {
    let mant = u64::from_le_bytes(v[..8].try_into().unwrap());
    let exp = u16::from_le_bytes([v[8], v[9]]);
    let key = ((exp & 0x7FFF) as u128) << 63 | (mant & (u64::MAX >> 1)) as u128;
    (exp & 0x8000 != 0, key)
}

fn ext_ulps(a: &[u8; 10], b: &[u8; 10]) -> u128 {
    let ((sa, ka), (sb, kb)) = (ext_key(a), ext_key(b));
    if sa == sb { ka.abs_diff(kb) } else { ka + kb }
}

fn ext_hex(v: &[u8; 10]) -> String {
    let mut b = [0u8; 16];
    b[..10].copy_from_slice(v);
    format!("{:#022x}", u128::from_le_bytes(b))
}

struct Out<'a> {
    case: &'a str,
    v: Vec<Mismatch>,
}

impl Out<'_> {
    fn push(&mut self, field: impl Into<String>, native: String, lifted: String) {
        self.v.push(Mismatch {
            case: self.case.to_string(),
            field: field.into(),
            native,
            lifted,
        });
    }
    fn cmp<T: PartialEq>(&mut self, field: &str, n: T, l: T, show: impl Fn(T) -> String) {
        if n != l {
            self.push(field, show(n), show(l));
        }
    }
}

/// Mismatches between the native outcome `n` and lifted outcome `l`.
/// `note` (e.g. unimplemented instructions) is appended to a lifted status.
pub(crate) fn compare(c: &Case, n: &Outcome, l: &Outcome, note: Option<&str>) -> Vec<Mismatch> {
    let mut o = Out {
        case: &c.name,
        v: Vec::new(),
    };
    if n.status != l.status {
        let mut lifted = status_text(l.status);
        if let Some(note) = note {
            lifted = format!("{lifted}; {note}");
        }
        o.push("status", status_text(n.status), lifted);
        return o.v;
    }
    if n.status != 0 {
        // Both failed the same way: nothing else to compare.
        return o.v;
    }

    for (k, name) in GPR.iter().enumerate() {
        o.cmp(name, n.cpu.regs[k], l.cpu.regs[k], |v| format!("{v:#010x}"));
    }
    let diff = (n.cpu.eflags ^ l.cpu.eflags) & c.flags_mask;
    for bit in (0..32).filter(|b| diff >> b & 1 != 0) {
        o.push(
            format!("EFLAGS.{}", eflags_bit_name(bit)),
            (n.cpu.eflags >> bit & 1).to_string(),
            (l.cpu.eflags >> bit & 1).to_string(),
        );
    }

    // x87.
    let (nc, lc) = (&n.cpu, &l.cpu);
    o.cmp("FCW", nc.fcw(), lc.fcw(), |v| format!("{v:#06x}"));
    o.cmp("FTOP", nc.ftop(), lc.ftop(), |v| v.to_string());
    for (bit, cc) in [(8, "C0"), (9, "C1"), (10, "C2"), (14, "C3")] {
        o.cmp(
            &format!("FSW.{cc}"),
            nc.fsw() >> bit & 1,
            lc.fsw() >> bit & 1,
            |v| v.to_string(),
        );
    }
    o.cmp("FTW", nc.ftw(), lc.ftw(), |v| format!("{v:#04x}"));
    for i in 0..8 {
        // Only registers the native tag word marks non-empty.
        if nc.ftw() >> ((nc.ftop() as usize + i) & 7) & 1 == 0 {
            continue;
        }
        let (a, b) = (nc.st(i), lc.st(i));
        if a != b && ext_ulps(&a, &b) > c.fp_ulps as u128 {
            o.push(format!("ST({i})"), ext_hex(&a), ext_hex(&b));
        }
    }

    // SSE.
    for i in 0..8 {
        o.cmp(&format!("XMM{i}"), nc.xmm(i), lc.xmm(i), |v| {
            format!("{v:#034x}")
        });
    }
    let show = |v: u32| format!("{v:#06x}");
    o.cmp("MXCSR.flags", nc.mxcsr() & 0x3F, lc.mxcsr() & 0x3F, show);
    o.cmp(
        "MXCSR.control",
        nc.mxcsr() & 0xFFC0,
        lc.mxcsr() & 0xFFC0,
        show,
    );

    // Memory, by aligned dword.
    let mut differing = 0usize;
    for (base, na, la) in [(DATA, &n.data, &l.data), (STACK, &n.stack, &l.stack)] {
        for (k, (wn, wl)) in na.chunks(4).zip(la.chunks(4)).enumerate() {
            if wn == wl {
                continue;
            }
            differing += 1;
            if differing <= MEM_REPORT_LIMIT {
                let word =
                    |w: &[u8]| format!("{:#010x}", u32::from_le_bytes(w.try_into().unwrap()));
                o.push(
                    format!("mem[{:#010x}]", base + 4 * k as u32),
                    word(wn),
                    word(wl),
                );
            }
        }
    }
    if differing > MEM_REPORT_LIMIT {
        let more = format!(
            "{} more differing words not shown",
            differing - MEM_REPORT_LIMIT
        );
        o.push("mem", more.clone(), more);
    }
    o.v
}

#[cfg(test)]
mod tests {
    use super::*;

    fn ext(sign: bool, exp: u16, mant: u64) -> [u8; 10] {
        let mut v = [0u8; 10];
        v[..8].copy_from_slice(&mant.to_le_bytes());
        v[8..].copy_from_slice(&(exp | if sign { 0x8000 } else { 0 }).to_le_bytes());
        v
    }

    #[test]
    fn ulps_are_contiguous_across_exponents_and_zero() {
        let one = ext(false, 0x3FFF, 1 << 63);
        let below_one = ext(false, 0x3FFE, u64::MAX);
        assert_eq!(ext_ulps(&one, &below_one), 1);
        assert_eq!(ext_ulps(&one, &one), 0);
        // Smallest denormal and +0 / -0.
        let (pz, nz, tiny) = (ext(false, 0, 0), ext(true, 0, 0), ext(true, 0, 1));
        assert_eq!(ext_ulps(&pz, &nz), 0);
        assert_eq!(ext_ulps(&pz, &tiny), 1);
        // Largest denormal to smallest normal.
        let (dmax, nmin) = (ext(false, 0, u64::MAX >> 1), ext(false, 1, 1 << 63));
        assert_eq!(ext_ulps(&dmax, &nmin), 1);
    }
}
