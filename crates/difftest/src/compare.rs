//! Comparing native and lifted outcomes.

use crate::case::{Case, Outcome};
use std::collections::BTreeSet;
use std::fmt;

/// One differing field of one case.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Mismatch {
    pub case: String,
    /// `EAX`, `EFLAGS.ZF`, `mem[0x00108004]`, `ST(0)`, `XMM1`, `MXCSR.flags`,
    /// `FTOP`, `FSW.C1` (`FSW.IE` … `FSW.B`), `FTW`, `FCW`, `MXCSR.control`, `status`,
    /// `native status`, `mem`.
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

/// FSW bit names (11-13 are TOP).
const FSW_BITS: [&str; 16] = [
    "IE", "DE", "ZE", "OE", "UE", "PE", "SF", "ES", "C0", "C1", "C2", "TOP", "TOP", "TOP", "C3",
    "B",
];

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

/// Bit mask of the bytes of the dword at `a` that `c.mem_ignore` excludes.
fn ignored_bytes(c: &Case, a: u32) -> u32 {
    (0..4u32)
        .filter(|k| {
            let b = a.wrapping_add(*k) as u64;
            c.mem_ignore
                .iter()
                .any(|&(s, len)| b >= s as u64 && b < s as u64 + len as u64)
        })
        .fold(0, |m, k| m | 0xFF << (8 * k))
}

/// Mismatches between the native outcome `n` and lifted outcome `l`.
/// `note` (e.g. unimplemented instructions) is appended to a lifted status.
pub(crate) fn compare(c: &Case, n: &Outcome, l: &Outcome, note: Option<&str>) -> Vec<Mismatch> {
    let mut o = Out {
        case: &c.name,
        v: Vec::new(),
    };
    let mut lifted_status = status_text(l.status);
    if let Some(note) = note.filter(|_| l.status != 0) {
        lifted_status = format!("{lifted_status}; {note}");
    }
    // A native fault is a broken case unless the case expects it, and an
    // expected fault that does not happen is one too.
    if (n.status != 0) != c.expect_fault {
        let native = if c.expect_fault {
            "ok (the case expects a fault)".to_string()
        } else {
            status_text(n.status)
        };
        o.push("native status", native, lifted_status);
        return o.v;
    }
    if n.status != l.status {
        o.push("status", status_text(n.status), lifted_status);
        return o.v;
    }
    if n.status != 0 {
        // The expected fault, on both sides: nothing else to compare.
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
    let fsw_diff = (nc.fsw() ^ lc.fsw()) & c.fsw_mask & !0x3800;
    for bit in (0..16).filter(|b| fsw_diff >> b & 1 != 0) {
        o.push(
            format!("FSW.{}", FSW_BITS[bit]),
            (nc.fsw() >> bit & 1).to_string(),
            (lc.fsw() >> bit & 1).to_string(),
        );
    }
    o.cmp("FTW", nc.ftw(), lc.ftw(), |v| format!("{v:#04x}"));
    for i in 0..8 {
        // Only registers the native tag word marks non-empty.
        if nc.ftw() >> ((nc.ftop() as usize + i) & 7) & 1 == 0 {
            continue;
        }
        // Bit-exact unless the case allows a tolerance (R58): `ext_ulps`
        // ignores the explicit integer bit (MMX bit 63) and the sign of 0.
        let (a, b) = (nc.st(i), lc.st(i));
        if a != b && (c.fp_ulps == 0 || ext_ulps(&a, &b) > c.fp_ulps as u128) {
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

    // Memory: the changed dwords of either side; a dword one side did not
    // change still holds its initial value there. Bytes in `mem_ignore` are
    // not compared.
    let mut differing = 0usize;
    let addrs: BTreeSet<u32> = n.mem.keys().chain(l.mem.keys()).copied().collect();
    for a in addrs {
        let (nd, ld) = (n.mem.get(&a), l.mem.get(&a));
        let init = nd.or(ld).map(|&(before, _)| before).unwrap_or_default();
        let (wn, wl) = (nd.map_or(init, |d| d.1), ld.map_or(init, |d| d.1));
        if (wn ^ wl) & !ignored_bytes(c, a) == 0 {
            continue;
        }
        differing += 1;
        if differing <= MEM_REPORT_LIMIT {
            o.push(
                format!("mem[{a:#010x}]"),
                format!("{wn:#010x}"),
                format!("{wl:#010x}"),
            );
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
    use crate::case::{CpuState, case_from_bytes};
    use std::collections::BTreeMap;

    fn outcome(mem: &[(u32, u32, u32)]) -> Outcome {
        Outcome {
            status: 0,
            cpu: CpuState {
                regs: [0; 8],
                eflags: 0,
                fx: [0; 512],
                fs_base: 0,
            },
            mem: mem
                .iter()
                .map(|&(a, b, f)| (a, (b, f)))
                .collect::<BTreeMap<_, _>>(),
        }
    }

    #[test]
    fn sparse_memory_compares_against_the_initial_value() {
        let c = case_from_bytes("m", vec![0x90]);
        // Same change on both sides: no mismatch.
        let both = outcome(&[(0x0010_8000, 1, 2)]);
        assert!(compare(&c, &both, &both, None).is_empty());
        // Native changed a word the lifted run left at its initial value.
        let m = compare(&c, &both, &outcome(&[]), None);
        assert_eq!(m.len(), 1);
        assert_eq!(
            (
                m[0].field.as_str(),
                m[0].native.as_str(),
                m[0].lifted.as_str()
            ),
            ("mem[0x00108000]", "0x00000002", "0x00000001")
        );
        // And the other way round.
        let m = compare(&c, &outcome(&[]), &outcome(&[(0x0020_EFFC, 7, 9)]), None);
        assert_eq!(m.len(), 1);
        assert_eq!(
            (
                m[0].field.as_str(),
                m[0].native.as_str(),
                m[0].lifted.as_str()
            ),
            ("mem[0x0020effc]", "0x00000007", "0x00000009")
        );
    }

    #[test]
    fn fsw_is_compared_under_the_mask() {
        let mut c = case_from_bytes("f", vec![0x90]);
        let (n, mut l) = (outcome(&[]), outcome(&[]));
        // C1 differs: masked by default.
        l.cpu.set_fsw(0x0200);
        assert!(compare(&c, &n, &l, None).is_empty());
        c.fsw_mask |= 0x0200;
        let m = compare(&c, &n, &l, None);
        assert_eq!(m.len(), 1);
        assert_eq!(m[0].field, "FSW.C1");
        // Exception flags, SF, ES, B and C0/C2/C3 are compared by default.
        let c = case_from_bytes("f", vec![0x90]);
        l.cpu.set_fsw(0xC5FF);
        let fields: Vec<String> = compare(&c, &n, &l, None)
            .into_iter()
            .map(|m| m.field)
            .collect();
        assert_eq!(
            fields,
            [
                "FSW.IE", "FSW.DE", "FSW.ZE", "FSW.OE", "FSW.UE", "FSW.PE", "FSW.SF", "FSW.ES",
                "FSW.C0", "FSW.C2", "FSW.C3", "FSW.B"
            ]
        );
    }

    #[test]
    fn ignored_memory_bytes_are_not_compared() {
        let mut c = case_from_bytes("m", vec![0x90]);
        c.mem_ignore.push((0x0010_8001, 2));
        let n = outcome(&[(0x0010_8000, 0, 0x00AB_CD00)]);
        assert!(compare(&c, &n, &outcome(&[]), None).is_empty());
        // Bytes 0 and 3 of the dword are still compared.
        let n = outcome(&[(0x0010_8000, 0, 0x0100_0000)]);
        let m = compare(&c, &n, &outcome(&[]), None);
        assert_eq!(m.len(), 1);
        assert_eq!(m[0].field, "mem[0x00108000]");
    }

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

    /// R58: with `fp_ulps == 0` (the default) ST compares bit-exactly, so
    /// the explicit integer bit (MMX bit 63) and the sign of zero count,
    /// although `ext_ulps` ignores both.
    #[test]
    fn st_compare_is_bit_exact_without_tolerance() {
        let fields = |c: &Case, a: [u8; 10], b: [u8; 10]| -> Vec<String> {
            let (mut n, mut l) = (outcome(&[]), outcome(&[]));
            n.cpu.set_ftw(1);
            n.cpu.set_st(0, a);
            l.cpu.set_ftw(1);
            l.cpu.set_st(0, b);
            compare(c, &n, &l, None)
                .into_iter()
                .map(|m| m.field)
                .collect()
        };
        let mut c = case_from_bytes("st", vec![0x90]);
        let mmx = ext(false, 0x7FFF, 0x8000_0000_0000_1234);
        let mmx63 = ext(false, 0x7FFF, 0x0000_0000_0000_1234);
        assert_eq!(ext_ulps(&mmx, &mmx63), 0);
        assert_eq!(fields(&c, mmx, mmx63), ["ST(0)"]);
        let (pz, nz) = (ext(false, 0, 0), ext(true, 0, 0));
        assert_eq!(fields(&c, pz, nz), ["ST(0)"]);
        assert!(fields(&c, pz, pz).is_empty());
        // With a tolerance, values within it still pass.
        c.fp_ulps = 2;
        let one = ext(false, 0x3FFF, 1 << 63);
        let below_one = ext(false, 0x3FFE, u64::MAX);
        assert!(fields(&c, one, below_one).is_empty());
        assert_eq!(
            fields(&c, one, ext(false, 0x3FFF, (1 << 63) + 3)),
            ["ST(0)"]
        );
    }
}
