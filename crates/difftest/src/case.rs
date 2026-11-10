//! The case model, default initial state, and the runner file formats
//! (documented in `harness/difftest.h`).

use iced_x86::code_asm::CodeAssembler;
use iced_x86::{Decoder, DecoderOptions, IcedError, RflagsBits};
use std::collections::BTreeMap;

/// Data page (64 KiB), filled with a deterministic pattern by the runners.
pub const DATA: u32 = 0x0010_0000;
/// Stack page (64 KiB), patterned like the data page.
pub const STACK: u32 = 0x0020_0000;
/// Where every case's code is placed.
pub const CODE: u32 = 0x0030_0000;
pub const PAGE: u32 = 0x1_0000;
/// EFLAGS status bits plus DF (CF PF AF ZF SF DF OF).
pub const STATUS_FLAGS: u32 = 0xCD5;
/// FSW bits compared by default: everything but C1 (bit 9; the lifter
/// emulates it only where it is cheap, see `guest.h`) and TOP (bits 11-13,
/// compared as `FTOP`).
pub const DEFAULT_FSW_MASK: u16 = !(0x0200 | 0x3800);

/// Guest CPU state: GPRs in `EAX ECX EDX EBX ESP EBP ESI EDI` order, EFLAGS,
/// and an FXSAVE image (FCW @0, FSW @2, abridged FTW @4, MXCSR @24, ST(i)
/// in logical order @32+16i, XMMi @160+16i), and the `fs:` segment base.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct CpuState {
    pub regs: [u32; 8],
    pub eflags: u32,
    pub fx: [u8; 512],
    /// Base of the `fs:` segment (`ctx->fs_base`). Input only: 0 leaves the
    /// native runner's FS as it is (unusable); otherwise the native runner
    /// loads FS with an LDT data segment of this base (see
    /// [`crate::fs_segment_available`]). Results report 0.
    pub fs_base: u32,
}

impl CpuState {
    fn get16(&self, at: usize) -> u16 {
        u16::from_le_bytes([self.fx[at], self.fx[at + 1]])
    }
    fn set16(&mut self, at: usize, v: u16) {
        self.fx[at..at + 2].copy_from_slice(&v.to_le_bytes());
    }
    pub fn fcw(&self) -> u16 {
        self.get16(0)
    }
    pub fn set_fcw(&mut self, v: u16) {
        self.set16(0, v);
    }
    pub fn fsw(&self) -> u16 {
        self.get16(2)
    }
    pub fn set_fsw(&mut self, v: u16) {
        self.set16(2, v);
    }
    /// x87 TOP (FSW bits 11–13).
    pub fn ftop(&self) -> u32 {
        (self.fsw() as u32 >> 11) & 7
    }
    /// Abridged tag byte: bit p set iff physical register p is non-empty.
    pub fn ftw(&self) -> u8 {
        self.fx[4]
    }
    pub fn set_ftw(&mut self, v: u8) {
        self.fx[4] = v;
    }
    pub fn mxcsr(&self) -> u32 {
        u32::from_le_bytes(self.fx[24..28].try_into().unwrap())
    }
    pub fn set_mxcsr(&mut self, v: u32) {
        self.fx[24..28].copy_from_slice(&v.to_le_bytes());
    }
    /// The 80-bit value of logical register ST(i).
    pub fn st(&self, i: usize) -> [u8; 10] {
        self.fx[32 + 16 * i..42 + 16 * i].try_into().unwrap()
    }
    pub fn set_st(&mut self, i: usize, v: [u8; 10]) {
        self.fx[32 + 16 * i..42 + 16 * i].copy_from_slice(&v);
    }
    pub fn xmm(&self, i: usize) -> u128 {
        u128::from_le_bytes(self.fx[160 + 16 * i..176 + 16 * i].try_into().unwrap())
    }
    pub fn set_xmm(&mut self, i: usize, v: u128) {
        self.fx[160 + 16 * i..176 + 16 * i].copy_from_slice(&v.to_le_bytes());
    }
}

/// One differential test: `code` runs at [`CODE`] from `init` on the real
/// CPU and as lifted C, and the final states are compared.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Case {
    pub name: String,
    pub code: Vec<u8>,
    pub init: CpuState,
    /// Bytes written over the data/stack pattern before the run; each chunk
    /// must lie within the data or the stack page.
    pub mem: Vec<(u32, Vec<u8>)>,
    /// EFLAGS bits compared: `(native ^ lifted) & flags_mask`.
    pub flags_mask: u32,
    /// Allowed distance in units in the last place for ST(i); 0 = bit-exact.
    pub fp_ulps: u32,
    /// FSW bits compared: `(native ^ lifted) & fsw_mask` (TOP is always
    /// compared, as `FTOP`). Default [`DEFAULT_FSW_MASK`].
    pub fsw_mask: u16,
    /// Data/stack bytes `(addr, len)` not compared (e.g. the FPU
    /// instruction pointer fields of an `fnstenv` image).
    pub mem_ignore: Vec<(u32, u32)>,
    /// The code is expected to fault natively; the lifted run must then end
    /// with the same status. Without it, a native fault is a mismatch.
    pub expect_fault: bool,
}

/// splitmix64.
pub(crate) struct Rng(pub(crate) u64);

impl Rng {
    fn from_name(name: &str) -> Rng {
        // FNV-1a.
        let h = name.bytes().fold(0xcbf2_9ce4_8422_2325u64, |h, b| {
            (h ^ b as u64).wrapping_mul(0x100_0000_01b3)
        });
        Rng(h)
    }
    pub(crate) fn next(&mut self) -> u64 {
        self.0 = self.0.wrapping_add(0x9E37_79B9_7F4A_7C15);
        let mut z = self.0;
        z = (z ^ (z >> 30)).wrapping_mul(0xBF58_476D_1CE4_E5B9);
        z = (z ^ (z >> 27)).wrapping_mul(0x94D0_49BB_1331_11EB);
        z ^ (z >> 31)
    }
    pub(crate) fn next32(&mut self) -> u32 {
        self.next() as u32
    }
}

/// The EFLAGS bits of an iced [`RflagsBits`] set (status flags and DF).
pub(crate) fn eflags_of(rflags: u32) -> u32 {
    [
        (RflagsBits::CF, 1u32 << 0),
        (RflagsBits::PF, 1 << 2),
        (RflagsBits::AF, 1 << 4),
        (RflagsBits::ZF, 1 << 6),
        (RflagsBits::SF, 1 << 7),
        (RflagsBits::DF, 1 << 10),
        (RflagsBits::OF, 1 << 11),
    ]
    .iter()
    .filter(|(b, _)| rflags & b != 0)
    .fold(0, |m, (_, e)| m | e)
}

/// Status flags minus every flag an instruction in `code` (decoded linearly
/// from [`CODE`]) leaves undefined.
pub fn default_flags_mask(code: &[u8]) -> u32 {
    let undefined = Decoder::with_ip(32, code, CODE as u64, DecoderOptions::NONE)
        .into_iter()
        .fold(0, |u, i| u | i.rflags_undefined());
    STATUS_FLAGS & !eflags_of(undefined)
}

/// A case for raw `code` with the default initial state: GPRs, status flags
/// and XMM registers pseudo-random from a seed derived from `name` (so a
/// failure reproduces), EBX = 0x00108000 (into the data page), ESP =
/// 0x0020F000, DF = 0, FCW 0x027F, MXCSR 0x1F80, x87 stack empty.
pub fn case_from_bytes(name: &str, code: Vec<u8>) -> Case {
    let mut rng = Rng::from_name(name);
    let mut regs = [0u32; 8];
    for r in &mut regs {
        *r = rng.next32();
    }
    regs[3] = DATA + 0x8000;
    regs[4] = STACK + 0xF000;
    let mut init = CpuState {
        regs,
        eflags: 0x2 | (rng.next32() & STATUS_FLAGS & !0x400),
        fx: [0; 512],
        fs_base: 0,
    };
    init.set_fcw(0x027F);
    init.set_mxcsr(0x1F80);
    for i in 0..8 {
        init.set_xmm(i, (rng.next() as u128) << 64 | rng.next() as u128);
    }
    Case {
        name: name.to_string(),
        flags_mask: default_flags_mask(&code),
        code,
        init,
        mem: Vec::new(),
        fp_ulps: 0,
        fsw_mask: DEFAULT_FSW_MASK,
        mem_ignore: Vec::new(),
        expect_fault: false,
    }
}

/// A case assembled at [`CODE`] by `f`, with the default initial state (see
/// [`case_from_bytes`]). Panics if assembly fails.
pub fn case_from_asm(
    name: &str,
    f: impl FnOnce(&mut CodeAssembler) -> Result<(), IcedError>,
) -> Case {
    let mut a = CodeAssembler::new(32).expect("32-bit assembler");
    f(&mut a).unwrap_or_else(|e| panic!("case {name:?}: {e}"));
    let code = a
        .assemble(CODE as u64)
        .unwrap_or_else(|e| panic!("case {name:?}: {e}"));
    case_from_bytes(name, code)
}

fn in_page(addr: u32, len: usize, page: u32) -> bool {
    addr >= page && (addr - page) as u64 + len as u64 <= PAGE as u64
}

fn put32(out: &mut Vec<u8>, v: u32) {
    out.extend_from_slice(&v.to_le_bytes());
}

/// FCW as the hardware reads it back: bit 6 set, bits 13–15 clear.
pub(crate) fn normalize_fcw(fcw: u16) -> u16 {
    (fcw & 0x1F3F) | 0x40
}

/// The case file both runners read. EFLAGS are sanitized to the status bits
/// and DF, plus bit 1; FCW is normalized ([`normalize_fcw`]), so both
/// runners start from the value the hardware would hold.
pub(crate) fn encode_cases(cases: &[Case]) -> Vec<u8> {
    let mut out = b"UC2DTC02".to_vec();
    put32(&mut out, cases.len() as u32);
    for c in cases {
        assert!(
            c.code.len() <= PAGE as usize - 5,
            "case {:?}: code too long",
            c.name
        );
        for r in c.init.regs {
            put32(&mut out, r);
        }
        put32(&mut out, (c.init.eflags & STATUS_FLAGS) | 0x2);
        let mut init = c.init.clone();
        init.set_fcw(normalize_fcw(init.fcw()));
        out.extend_from_slice(&init.fx);
        put32(&mut out, c.init.fs_base);
        put32(&mut out, c.code.len() as u32);
        out.extend_from_slice(&c.code);
        put32(&mut out, c.mem.len() as u32);
        for (addr, bytes) in &c.mem {
            assert!(
                in_page(*addr, bytes.len(), DATA) || in_page(*addr, bytes.len(), STACK),
                "case {:?}: memory chunk {addr:#010x}+{} is outside the data and stack pages",
                c.name,
                bytes.len()
            );
            put32(&mut out, *addr);
            put32(&mut out, bytes.len() as u32);
            out.extend_from_slice(bytes);
        }
    }
    out
}

/// One runner's result for one case.
#[derive(Clone, Debug)]
pub(crate) struct Outcome {
    /// 0 ok, 0x100 + signal, 0x200 + exit code.
    pub status: u32,
    pub cpu: CpuState,
    /// Changed data/stack dwords: address → (initial, final), ascending.
    pub mem: BTreeMap<u32, (u32, u32)>,
}

/// Parses a result file; `None` if it is malformed or not for `n` cases.
pub(crate) fn decode_results(bytes: &[u8], n: usize) -> Option<Vec<Outcome>> {
    let mut at = 0usize;
    let mut take = |len: usize| -> Option<&[u8]> {
        let s = bytes.get(at..at.checked_add(len)?)?;
        at += len;
        Some(s)
    };
    if take(8)? != b"UC2DTR01" {
        return None;
    }
    let u32_at = |s: &[u8]| u32::from_le_bytes(s.try_into().unwrap());
    if u32_at(take(4)?) as usize != n {
        return None;
    }
    let mut out = Vec::with_capacity(n);
    for _ in 0..n {
        let status = u32_at(take(4)?);
        let mut regs = [0u32; 8];
        for r in &mut regs {
            *r = u32_at(take(4)?);
        }
        let eflags = u32_at(take(4)?);
        let fx: [u8; 512] = take(512)?.try_into().unwrap();
        let ndiff = u32_at(take(4)?) as usize;
        if ndiff > 2 * PAGE as usize / 4 {
            return None;
        }
        let mut mem = BTreeMap::new();
        for _ in 0..ndiff {
            let addr = u32_at(take(4)?);
            let before = u32_at(take(4)?);
            let after = u32_at(take(4)?);
            mem.insert(addr, (before, after));
        }
        out.push(Outcome {
            status,
            cpu: CpuState {
                regs,
                eflags,
                fx,
                fs_base: 0,
            },
            mem,
        });
    }
    (at == bytes.len()).then_some(out)
}
