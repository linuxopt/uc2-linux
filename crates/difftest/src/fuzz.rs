//! Random instruction-sequence fuzzing: interaction bugs the per-family
//! tables miss (flag liveness across instructions, partial registers,
//! x87/MMX/SSE state).
//!
//! A program is 1–8 *items* (an instruction, or a short unit that must stay
//! together, such as `xor edx,edx; or ecx,1; div ecx`) plus the pops that
//! balance its pushes. Program `k` of a stream depends only on (stream,
//! seed, k) via splitmix64, so the case name `fuzz-int seed=0x… #k`
//! reproduces it ([`random_program`]).
//!
//! Instructions come from whitelists of the mnemonics the lifter implements,
//! expanded to every 32-bit legacy encoding iced knows whose CPUID features a
//! Pentium III has, with operands filled per operand kind: GPRs from
//! EAX ECX EDX ESI EDI EBP (EBX — the memory base, `X` — and its parts only
//! as sources; ESP only through push/pop), memory `[ebx+disp8]`.
//!
//! Every item is checked by a small abstract interpreter ([`Sim`]) before it
//! is accepted, and every shrink candidate is re-checked by it:
//! * flags: an instruction may only read flags that are *defined* (iced's
//!   undefined flags of earlier instructions are not; shifts, rotates and
//!   `rep` string instructions are may-writes: they keep a flag defined
//!   only if it was). The case's `flags_mask` is the defined set at the end.
//!   `pushfd` (which also stores the flags in stack memory, compared at the
//!   end) needs all six status flags defined.
//! * stack: pushes and pops nest (a pop names its push); a pair is deleted
//!   together when shrinking.
//! * x87: the stack depth stays within 0..=7 and every operand register is
//!   in use; MMX instructions switch to MMX mode, x87 instructions need
//!   `emms` first.
//! * forward `jcc`: the skipped items may not push/pop, change the x87
//!   depth or switch MMX mode (both paths must agree); flags defined at the
//!   target are those defined on both paths.
//!
//! Division never faults: `div` is `xor edx,edx; or d,1; div d` (d ≠ EDX),
//! `idiv` is `sar eax,1; or d,1; cdq; idiv d` (|dividend| < 2^30; likewise
//! 16 and 8 bits with AH as the 8-bit high part).

use crate::case::{Rng, eflags_of};
use crate::compile::{target_dir, unique};
use crate::{CODE, Case, CpuState, DATA, Mismatch, RunOpts, STATUS_FLAGS};
use crate::{case_from_bytes, try_run_cases_with};
use iced_x86::code_asm::{CodeAssembler, CodeLabel};
use iced_x86::{
    Code, CpuidFeature, Decoder, DecoderOptions, Encoder, EncodingKind, Formatter, Instruction,
    InstructionInfoFactory, IntelFormatter, MemoryOperand, Mnemonic, OpAccess,
    OpCodeOperandKind as K, Register, RepPrefixKind,
};
use std::collections::BTreeMap;
use std::fmt::Write as _;
use std::sync::OnceLock;

/// EBX in every case: the memory base.
const X: u32 = DATA + 0x8000;
const DF: u32 = 0x400;
/// Failing cases shrunk per report.
const SHRINK_LIMIT: usize = 6;

/// The two generator streams.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Stream {
    /// Integer, flags, stack, string and atomic instructions.
    Int,
    /// x87, SSE and MMX with a few flag consumers.
    Fp,
}

impl Stream {
    fn tag(self) -> &'static str {
        match self {
            Stream::Int => "int",
            Stream::Fp => "fp",
        }
    }
}

impl Rng {
    fn below(&mut self, n: usize) -> usize {
        (self.next() % n as u64) as usize
    }
    fn chance(&mut self, percent: u64) -> bool {
        self.next() % 100 < percent
    }
    fn pick<T: Copy>(&mut self, v: &[T]) -> T {
        v[self.below(v.len())]
    }
}

// ---- pools ----------------------------------------------------------------

const I32_POOL: [u32; 24] = [
    0,
    1,
    2,
    3,
    0x7F,
    0x80,
    0xFF,
    0x100,
    0x7FFF,
    0x8000,
    0xFFFF,
    0x1_0000,
    0x7FFF_FFFF,
    0x8000_0000,
    0x8000_0001,
    0xFFFF_FFFF,
    0xFFFF_FFFE,
    0xFFFF_FF80,
    31,
    32,
    33,
    63,
    0x1234_5678,
    0xDEAD_BEEF,
];

/// Shift and rotate counts: 0, 1, around the 8/16/32-bit widths, ≥ 32.
const COUNTS: [i32; 16] = [0, 1, 2, 3, 4, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 255];

fn int32(r: &mut Rng) -> u32 {
    if r.chance(60) {
        r.pick(&I32_POOL)
    } else {
        r.next32()
    }
}

/// f32 inputs: zeros, ones, halves, π, denormals, the extremes, infinities,
/// int32 conversion boundaries, QNaNs and SNaNs.
fn f32_pool() -> &'static [u32] {
    static P: OnceLock<Vec<u32>> = OnceLock::new();
    P.get_or_init(|| {
        let mut v: Vec<u32> = [
            0.0f32,
            -0.0,
            1.0,
            -1.0,
            0.5,
            1.5,
            2.5,
            -2.5,
            3.0,
            std::f32::consts::PI,
            1e-40,
            -1e-40,
            f32::MIN_POSITIVE,
            f32::MAX,
            -f32::MAX,
            1e30,
            f32::INFINITY,
            f32::NEG_INFINITY,
            2147483648.0,
            -2147483648.0,
            2147483520.0,
            1e10,
        ]
        .iter()
        .map(|f| f.to_bits())
        .collect();
        v.extend([1, 0x8000_0001, 0x7FC0_1234, 0xFFC0_5678, 0x7FA0_5678]);
        v
    })
}

fn f64_pool() -> &'static [u64] {
    static P: OnceLock<Vec<u64>> = OnceLock::new();
    P.get_or_init(|| {
        let mut v: Vec<u64> = [
            0.0f64,
            -0.0,
            1.0,
            -1.0,
            0.5,
            3.0,
            -2.5,
            1e-310,
            1e300,
            -1e300,
            f64::INFINITY,
            f64::NEG_INFINITY,
            std::f64::consts::PI,
            9223372036854775808.0,
            -9223372036854775808.0,
            2147483647.5,
            65536.5,
            1e-30,
        ]
        .iter()
        .map(|f| f.to_bits())
        .collect();
        v.extend([0x7FF8_0000_0000_1234, 0x7FF4_0000_0000_5678]);
        v
    })
}

type Ext = [u8; 10];

fn ext(sign: bool, exp: u16, mant: u64) -> Ext {
    let mut v = [0u8; 10];
    v[..8].copy_from_slice(&mant.to_le_bytes());
    v[8..].copy_from_slice(&(exp | if sign { 0x8000 } else { 0 }).to_le_bytes());
    v
}

/// The exact 80-bit value of an f64 (NaN payloads kept).
fn ext_f64(b: u64) -> Ext {
    let sign = b >> 63 != 0;
    let e = ((b >> 52) & 0x7FF) as i32;
    let m = b & ((1 << 52) - 1);
    match e {
        0x7FF => ext(sign, 0x7FFF, 1 << 63 | m << 11),
        0 if m == 0 => ext(sign, 0, 0),
        0 => {
            let lz = m.leading_zeros() as i32;
            ext(sign, (63 - lz - 1074 + 16383) as u16, m << lz)
        }
        _ => ext(sign, (e - 1023 + 16383) as u16, 1 << 63 | m << 11),
    }
}

/// 80-bit inputs: the f64 pool plus π, an SNaN, the smallest denormal, the
/// smallest normal and the largest finite value.
fn f80(r: &mut Rng) -> Ext {
    match r.below(8) {
        0 => ext(false, 0x4000, 0xC90F_DAA2_2168_C235),
        1 => ext(false, 0x7FFF, 0xA000_0000_0000_5678),
        2 => ext(r.chance(50), 0, 1),
        3 => ext(false, 1, 1 << 63),
        4 => ext(r.chance(50), 0x7FFE, u64::MAX),
        _ => ext_f64(r.pick(f64_pool())),
    }
}

fn f32_lanes(r: &mut Rng) -> u128 {
    (0..4).fold(0u128, |x, k| {
        let l = if r.chance(80) {
            r.pick(f32_pool())
        } else {
            r.next32()
        };
        x | (l as u128) << (32 * k)
    })
}

// ---- instruction tables ---------------------------------------------------

const SETCC: [Mnemonic; 16] = {
    use Mnemonic as M;
    [
        M::Seto,
        M::Setno,
        M::Setb,
        M::Setae,
        M::Sete,
        M::Setne,
        M::Setbe,
        M::Seta,
        M::Sets,
        M::Setns,
        M::Setp,
        M::Setnp,
        M::Setl,
        M::Setge,
        M::Setle,
        M::Setg,
    ]
};

const CMOVCC: [Mnemonic; 16] = {
    use Mnemonic as M;
    [
        M::Cmovo,
        M::Cmovno,
        M::Cmovb,
        M::Cmovae,
        M::Cmove,
        M::Cmovne,
        M::Cmovbe,
        M::Cmova,
        M::Cmovs,
        M::Cmovns,
        M::Cmovp,
        M::Cmovnp,
        M::Cmovl,
        M::Cmovge,
        M::Cmovle,
        M::Cmovg,
    ]
};

/// Integer stream (besides the hand-built units: division, push/pop,
/// string instructions, `jcc`).
const INT_MNEMONICS: &[Mnemonic] = {
    use Mnemonic as M;
    &[
        M::Add,
        M::Adc,
        M::Sub,
        M::Sbb,
        M::Cmp,
        M::And,
        M::Or,
        M::Xor,
        M::Test,
        M::Inc,
        M::Dec,
        M::Neg,
        M::Not,
        M::Xadd,
        M::Cmpxchg,
        M::Cmpxchg8b,
        M::Shl,
        M::Sal,
        M::Shr,
        M::Sar,
        M::Rol,
        M::Ror,
        M::Rcl,
        M::Rcr,
        M::Shld,
        M::Shrd,
        M::Mul,
        M::Imul,
        M::Cbw,
        M::Cwde,
        M::Cwd,
        M::Cdq,
        M::Mov,
        M::Movzx,
        M::Movsx,
        M::Lea,
        M::Xchg,
        M::Bswap,
        M::Bt,
        M::Bts,
        M::Btr,
        M::Btc,
        M::Bsf,
        M::Bsr,
        M::Lahf,
        M::Sahf,
        M::Clc,
        M::Stc,
        M::Cmc,
        M::Cld,
        M::Std,
        M::Nop,
    ]
};

/// Flag consumers drawn with extra weight (besides `jcc` and `pushfd`).
const CONSUMER_MNEMONICS: &[Mnemonic] = {
    use Mnemonic as M;
    &[M::Adc, M::Sbb, M::Rcl, M::Rcr, M::Lahf, M::Cmc]
};

/// Mnemonics a `lock` prefix is legal on (with a memory destination).
const LOCKABLE: &[Mnemonic] = {
    use Mnemonic as M;
    &[
        M::Add,
        M::Adc,
        M::Sub,
        M::Sbb,
        M::And,
        M::Or,
        M::Xor,
        M::Inc,
        M::Dec,
        M::Neg,
        M::Not,
        M::Xadd,
        M::Cmpxchg,
        M::Cmpxchg8b,
        M::Bts,
        M::Btr,
        M::Btc,
        M::Xchg,
    ]
};

const SHIFTS: &[Mnemonic] = {
    use Mnemonic as M;
    &[
        M::Shl,
        M::Sal,
        M::Shr,
        M::Sar,
        M::Rol,
        M::Ror,
        M::Rcl,
        M::Rcr,
        M::Shld,
        M::Shrd,
    ]
};

/// x87 (`fldcw` and `fnstsw ax` are units; `finit`, `ffree`, the
/// environment/state images and `fnstsw m16` are left out: they reset or
/// expose state (C1, instruction pointers) the comparison masks).
const X87_MNEMONICS: &[Mnemonic] = {
    use Mnemonic as M;
    &[
        M::Fld,
        M::Fild,
        M::Fst,
        M::Fstp,
        M::Fist,
        M::Fistp,
        M::Fxch,
        M::Fadd,
        M::Faddp,
        M::Fiadd,
        M::Fsub,
        M::Fsubp,
        M::Fisub,
        M::Fsubr,
        M::Fsubrp,
        M::Fisubr,
        M::Fmul,
        M::Fmulp,
        M::Fimul,
        M::Fdiv,
        M::Fdivp,
        M::Fidiv,
        M::Fdivr,
        M::Fdivrp,
        M::Fidivr,
        M::Fchs,
        M::Fabs,
        M::Fsqrt,
        M::Fld1,
        M::Fldz,
        M::Fldpi,
        M::Fldl2e,
        M::Fldl2t,
        M::Fldlg2,
        M::Fldln2,
        M::Fcom,
        M::Fcomp,
        M::Fcompp,
        M::Fucom,
        M::Fucomp,
        M::Fucompp,
        M::Fcomi,
        M::Fcomip,
        M::Fucomi,
        M::Fucomip,
        M::Ficom,
        M::Ficomp,
        M::Ftst,
        M::Fxam,
        M::Fcmovb,
        M::Fcmove,
        M::Fcmovbe,
        M::Fcmovu,
        M::Fcmovnb,
        M::Fcmovne,
        M::Fcmovnbe,
        M::Fcmovnu,
        M::Frndint,
        M::Fscale,
        M::Fprem,
        M::Fprem1,
        M::Fxtract,
        M::Fsin,
        M::Fcos,
        M::Fsincos,
        M::Fptan,
        M::Fpatan,
        M::Fyl2x,
        M::Fyl2xp1,
        M::F2xm1,
        M::Fnstcw,
        M::Fstcw,
        M::Fnclex,
        M::Fclex,
        M::Wait,
    ]
};

const X87_LOADS: &[Mnemonic] = {
    use Mnemonic as M;
    &[
        M::Fld,
        M::Fild,
        M::Fld1,
        M::Fldz,
        M::Fldpi,
        M::Fldl2e,
        M::Fldl2t,
        M::Fldlg2,
        M::Fldln2,
    ]
};

/// SSE (`ldmxcsr` is a unit).
const SSE_MNEMONICS: &[Mnemonic] = {
    use Mnemonic as M;
    &[
        M::Addps,
        M::Addss,
        M::Andnps,
        M::Andps,
        M::Cmpps,
        M::Cmpss,
        M::Comiss,
        M::Cvtpi2ps,
        M::Cvtps2pi,
        M::Cvtsi2ss,
        M::Cvtss2si,
        M::Cvttps2pi,
        M::Cvttss2si,
        M::Divps,
        M::Divss,
        M::Maxps,
        M::Maxss,
        M::Minps,
        M::Minss,
        M::Movaps,
        M::Movhlps,
        M::Movhps,
        M::Movlhps,
        M::Movlps,
        M::Movmskps,
        M::Movntps,
        M::Movss,
        M::Movups,
        M::Mulps,
        M::Mulss,
        M::Orps,
        M::Rcpps,
        M::Rcpss,
        M::Rsqrtps,
        M::Rsqrtss,
        M::Shufps,
        M::Sqrtps,
        M::Sqrtss,
        M::Stmxcsr,
        M::Subps,
        M::Subss,
        M::Ucomiss,
        M::Unpckhps,
        M::Unpcklps,
        M::Xorps,
        M::Prefetchnta,
        M::Prefetcht0,
        M::Prefetcht1,
        M::Prefetcht2,
        M::Sfence,
    ]
};

/// MMX with the SSE1 integer extensions (`maskmovq` is a unit).
const MMX_MNEMONICS: &[Mnemonic] = {
    use Mnemonic as M;
    &[
        M::Emms,
        M::Movd,
        M::Movq,
        M::Movntq,
        M::Packssdw,
        M::Packsswb,
        M::Packuswb,
        M::Paddb,
        M::Paddd,
        M::Paddsb,
        M::Paddsw,
        M::Paddusb,
        M::Paddusw,
        M::Paddw,
        M::Pand,
        M::Pandn,
        M::Pavgb,
        M::Pavgw,
        M::Pcmpeqb,
        M::Pcmpeqd,
        M::Pcmpeqw,
        M::Pcmpgtb,
        M::Pcmpgtd,
        M::Pcmpgtw,
        M::Pextrw,
        M::Pinsrw,
        M::Pmaddwd,
        M::Pmaxsw,
        M::Pmaxub,
        M::Pminsw,
        M::Pminub,
        M::Pmovmskb,
        M::Pmulhuw,
        M::Pmulhw,
        M::Pmullw,
        M::Por,
        M::Psadbw,
        M::Pshufw,
        M::Pslld,
        M::Psllq,
        M::Psllw,
        M::Psrad,
        M::Psraw,
        M::Psrld,
        M::Psrlq,
        M::Psrlw,
        M::Psubb,
        M::Psubd,
        M::Psubsb,
        M::Psubsw,
        M::Psubusb,
        M::Psubusw,
        M::Psubw,
        M::Punpckhbw,
        M::Punpckhdq,
        M::Punpckhwd,
        M::Punpcklbw,
        M::Punpckldq,
        M::Punpcklwd,
        M::Pxor,
    ]
};

/// Integer instructions of the FP stream (flag consumers and moves).
const FP_INT_MNEMONICS: &[Mnemonic] = {
    use Mnemonic as M;
    &[
        M::Mov,
        M::Add,
        M::Sub,
        M::Xor,
        M::Cmp,
        M::Inc,
        M::Sahf,
        M::Lahf,
    ]
};

const CPUID_OK: &[CpuidFeature] = {
    use CpuidFeature as F;
    &[
        F::INTEL8086,
        F::INTEL186,
        F::INTEL286,
        F::INTEL386,
        F::INTEL486,
        F::CMOV,
        F::CX8,
        F::FPU,
        F::FPU287,
        F::FPU387,
        F::MMX,
        F::SSE,
    ]
};

fn kind_ok(k: K) -> bool {
    matches!(
        k,
        K::mem
            | K::r8_or_mem
            | K::r16_or_mem
            | K::r32_or_mem
            | K::mm_or_mem
            | K::xmm_or_mem
            | K::r8_reg
            | K::r8_opcode
            | K::r16_reg
            | K::r16_rm
            | K::r16_opcode
            | K::r16_reg_mem
            | K::r32_reg
            | K::r32_rm
            | K::r32_opcode
            | K::r32_reg_mem
            | K::mm_reg
            | K::mm_rm
            | K::xmm_reg
            | K::xmm_rm
            | K::al
            | K::cl
            | K::ax
            | K::eax
            | K::st0
            | K::sti_opcode
            | K::imm8
            | K::imm8_const_1
            | K::imm8sex16
            | K::imm8sex32
            | K::imm16
            | K::imm32
    )
}

/// Every 32-bit legacy encoding of `mnemonics` a Pentium III has whose
/// operand kinds [`Gen::fill`] handles, grouped by mnemonic (instructions
/// are drawn mnemonic first, so one with many encodings is not favoured).
fn codes(mnemonics: &[Mnemonic]) -> Vec<Vec<Code>> {
    let mut by: BTreeMap<Mnemonic, Vec<Code>> = BTreeMap::new();
    for c in Code::values().filter(|&c| {
        let oc = c.op_code();
        oc.is_instruction()
                && oc.mode32()
                && c.encoding() == EncodingKind::Legacy
                && mnemonics.contains(&c.mnemonic())
                && c.cpuid_features().iter().all(|f| CPUID_OK.contains(f))
                && oc.op_kinds().iter().all(|&k| kind_ok(k))
                // bswap r16 has an undefined result.
                && c != Code::Bswap_r16
    }) {
        by.entry(c.mnemonic()).or_default().push(c);
    }
    by.into_values().collect()
}

struct Tables {
    int: Vec<Vec<Code>>,
    consumers: Vec<Vec<Code>>,
    x87: Vec<Vec<Code>>,
    x87_loads: Vec<Vec<Code>>,
    sse: Vec<Vec<Code>>,
    mmx: Vec<Vec<Code>>,
    fp_int: Vec<Vec<Code>>,
}

fn tables() -> &'static Tables {
    static T: OnceLock<Tables> = OnceLock::new();
    T.get_or_init(|| {
        let with_cc = |base: &[Mnemonic]| {
            let mut v = base.to_vec();
            v.extend(SETCC);
            v.extend(CMOVCC);
            codes(&v)
        };
        Tables {
            int: with_cc(INT_MNEMONICS),
            consumers: with_cc(CONSUMER_MNEMONICS),
            x87: codes(X87_MNEMONICS),
            x87_loads: codes(X87_LOADS),
            sse: codes(SSE_MNEMONICS),
            mmx: codes(MMX_MNEMONICS),
            fp_int: with_cc(FP_INT_MNEMONICS),
        }
    })
}

const JCC: [Code; 16] = [
    Code::Jo_rel32_32,
    Code::Jno_rel32_32,
    Code::Jb_rel32_32,
    Code::Jae_rel32_32,
    Code::Je_rel32_32,
    Code::Jne_rel32_32,
    Code::Jbe_rel32_32,
    Code::Ja_rel32_32,
    Code::Js_rel32_32,
    Code::Jns_rel32_32,
    Code::Jp_rel32_32,
    Code::Jnp_rel32_32,
    Code::Jl_rel32_32,
    Code::Jge_rel32_32,
    Code::Jle_rel32_32,
    Code::Jg_rel32_32,
];

/// EFLAGS bits condition `cc` reads.
fn jcc_reads(cc: usize) -> u32 {
    let i = Instruction::with_branch(JCC[cc], CODE as u64).expect("jcc");
    eflags_of(i.rflags_read())
}

fn emit_jcc(a: &mut CodeAssembler, cc: usize, l: CodeLabel) -> Result<(), iced_x86::IcedError> {
    match cc {
        0 => a.jo(l),
        1 => a.jno(l),
        2 => a.jb(l),
        3 => a.jae(l),
        4 => a.je(l),
        5 => a.jne(l),
        6 => a.jbe(l),
        7 => a.ja(l),
        8 => a.js(l),
        9 => a.jns(l),
        10 => a.jp(l),
        11 => a.jnp(l),
        12 => a.jl(l),
        13 => a.jge(l),
        14 => a.jle(l),
        _ => a.jg(l),
    }
}

// ---- programs -------------------------------------------------------------

#[derive(Clone, Debug)]
enum Body {
    Insts(Vec<Instruction>),
    /// A forward `jcc` to the first item whose id is ≥ `target` (or the end).
    Jcc {
        cc: usize,
        target: u32,
    },
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Esp {
    None,
    Push,
    /// Pops what its `pair` pushed.
    Pop,
}

#[derive(Clone, Debug)]
struct Item {
    /// Increasing in program order (survives deletions).
    id: u32,
    body: Body,
    esp: Esp,
    /// The matching pop of a push, the push of a pop.
    pair: Option<u32>,
    /// The flags the item observes, instead of its instructions' own reads
    /// (`pushfd; pop r` reads all status flags).
    reads: Option<u32>,
}

fn is_x87(i: &Instruction) -> bool {
    use CpuidFeature as F;
    i.cpuid_features()
        .iter()
        .any(|f| matches!(f, F::FPU | F::FPU287 | F::FPU387))
}

fn uses_mmx(i: &Instruction) -> bool {
    (0..i.op_count()).any(|k| {
        i.op_kind(k) == iced_x86::OpKind::Register
            && (Register::MM0..=Register::MM7).contains(&i.op_register(k))
    })
}

/// Registers in use the x87 instruction `i` needs (explicit ST(i), implicit
/// ST(0) / ST(1)).
fn x87_need(i: &Instruction) -> i32 {
    use Mnemonic as M;
    let explicit = (0..i.op_count())
        .filter(|&k| i.op_kind(k) == iced_x86::OpKind::Register)
        .map(|k| i.op_register(k))
        .filter(|r| (Register::ST0..=Register::ST7).contains(r))
        .map(|r| r as i32 - Register::ST0 as i32 + 1)
        .max()
        .unwrap_or(0);
    let implicit = match i.mnemonic() {
        M::Fld
        | M::Fild
        | M::Fld1
        | M::Fldz
        | M::Fldpi
        | M::Fldl2e
        | M::Fldl2t
        | M::Fldlg2
        | M::Fldln2
        | M::Fnstcw
        | M::Fstcw
        | M::Fldcw
        | M::Fnclex
        | M::Fclex
        | M::Fnstsw
        | M::Wait => 0,
        M::Fprem | M::Fprem1 | M::Fscale | M::Fpatan | M::Fyl2x | M::Fyl2xp1 => 2,
        M::Fcompp | M::Fucompp => 2,
        _ => 1,
    };
    explicit.max(implicit)
}

/// EFLAGS bits `i` reads. `rcl`/`rcr` always read CF: iced reports no read
/// for an 8/16-bit count that rotates by 0 (e.g. `rcl si, 17`), but OF is
/// then computed from CF (liveness ruling R26).
fn reads(i: &Instruction) -> u32 {
    let r = eflags_of(i.rflags_read());
    if matches!(i.mnemonic(), Mnemonic::Rcl | Mnemonic::Rcr) {
        r | 1
    } else {
        r
    }
}

/// Flag writes that depend on a run-time count (shifts and rotates by CL or
/// an immediate, `rep` string instructions): flags keep their definedness.
fn may_write(i: &Instruction) -> bool {
    (SHIFTS.contains(&i.mnemonic()) && !i.op_code().op_kinds().contains(&K::imm8_const_1))
        || i.has_rep_prefix()
        || i.has_repne_prefix()
}

/// The abstract interpreter every item and shrink candidate must pass.
#[derive(Clone, Debug)]
struct Sim {
    /// EFLAGS bits (of [`STATUS_FLAGS`]) holding a defined value.
    defined: u32,
    depth: i32,
    mmx: bool,
    /// Ids of the pushes not yet popped.
    pushes: Vec<u32>,
    /// Open forward branches: (target id, flags defined at the branch).
    open: Vec<(u32, u32)>,
}

impl Sim {
    fn new(depth: i32) -> Sim {
        Sim {
            defined: STATUS_FLAGS,
            depth,
            mmx: false,
            pushes: Vec::new(),
            open: Vec::new(),
        }
    }

    fn arrive(&mut self, id: u32) {
        let d = &mut self.defined;
        self.open.retain(|&(t, def)| {
            if t <= id {
                *d &= def;
            }
            t > id
        });
    }

    fn step(&mut self, it: &Item) -> bool {
        self.arrive(it.id);
        let in_range = !self.open.is_empty();
        if in_range && it.esp != Esp::None {
            return false;
        }
        if it.reads.is_some_and(|r| r & !self.defined != 0) {
            return false;
        }
        match it.esp {
            Esp::Push => self.pushes.push(it.id),
            Esp::Pop if self.pushes.pop() != it.pair => return false,
            _ => {}
        }
        match &it.body {
            Body::Jcc { cc, target } => {
                if *target <= it.id || jcc_reads(*cc) & !self.defined != 0 {
                    return false;
                }
                self.open.push((*target, self.defined));
                true
            }
            Body::Insts(v) => v.iter().all(|i| self.inst(i, it.reads.is_none(), in_range)),
        }
    }

    fn inst(&mut self, i: &Instruction, check_reads: bool, in_range: bool) -> bool {
        if check_reads && reads(i) & !self.defined != 0 {
            return false;
        }
        if is_x87(i) {
            let after = self.depth - i.fpu_stack_increment_info().increment();
            if self.mmx
                || self.depth < x87_need(i)
                || !(0..=7).contains(&after)
                || (in_range && after != self.depth)
            {
                return false;
            }
            self.depth = after;
        } else if i.mnemonic() == Mnemonic::Emms {
            if in_range {
                return false;
            }
            self.mmx = false;
            self.depth = 0;
        } else if uses_mmx(i) {
            if in_range && !self.mmx {
                return false;
            }
            self.mmx = true;
        }
        let (m, u) = (
            eflags_of(i.rflags_modified()),
            eflags_of(i.rflags_undefined()),
        );
        self.defined = if may_write(i) {
            self.defined & !u
        } else {
            (self.defined & !m) | (m & !u)
        };
        true
    }

    /// The flags defined at the end, if the stack is balanced.
    fn finish(mut self) -> Option<u32> {
        self.arrive(u32::MAX);
        self.pushes.is_empty().then_some(self.defined)
    }
}

/// A generated program and its initial state.
#[derive(Clone, Debug)]
pub struct Program {
    pub name: String,
    stream: Stream,
    items: Vec<Item>,
    init: CpuState,
    mem: Vec<(u32, Vec<u8>)>,
}

impl Program {
    fn depth0(&self) -> i32 {
        self.init.ftw().count_ones() as i32
    }

    /// The flags defined at the end, or `None` if the program breaks a rule.
    fn check(&self) -> Option<u32> {
        let mut s = Sim::new(self.depth0());
        if self.items.iter().all(|it| s.step(it)) {
            s.finish()
        } else {
            None
        }
    }

    fn code(&self) -> Vec<u8> {
        render(&self.items).unwrap_or_else(|e| panic!("{}: cannot assemble: {e}", self.name))
    }

    /// The difftest case: the program's code and state; flags compared are
    /// those defined at the end.
    pub fn case(&self) -> Case {
        let defined = self
            .check()
            .unwrap_or_else(|| panic!("{}: generator broke its own rules", self.name));
        let mut c = case_from_bytes(&self.name, self.code());
        c.init = self.init.clone();
        c.mem = self.mem.clone();
        c.flags_mask = defined & STATUS_FLAGS;
        c
    }

    /// Instructions in the program.
    pub fn instruction_count(&self) -> usize {
        Decoder::with_ip(32, &self.code(), CODE as u64, DecoderOptions::NONE)
            .into_iter()
            .count()
    }

    /// The program without item `k` (and its push/pop partner), if that is
    /// still a valid, non-empty program.
    fn without(&self, k: usize) -> Option<Program> {
        let (id, pair) = (self.items[k].id, self.items[k].pair);
        let mut p = self.clone();
        p.items.retain(|it| it.id != id && Some(it.id) != pair);
        (!p.items.is_empty() && p.check().is_some()).then_some(p)
    }

    /// Intel-syntax listing of the code.
    pub fn listing(&self) -> String {
        let code = self.code();
        let mut f = IntelFormatter::new();
        let mut out = String::new();
        for i in Decoder::with_ip(32, &code, CODE as u64, DecoderOptions::NONE) {
            let mut s = String::new();
            f.format(&i, &mut s);
            let _ = writeln!(out, "  {:08x}  {s}", i.ip32());
        }
        out
    }

    /// The initial state worth printing next to a listing: GPRs, EFLAGS,
    /// the data area, and for the FP stream the x87 and SSE state.
    pub fn describe_init(&self) -> String {
        let (g, c) = (&self.init.regs, &self.init);
        let mut s = String::from(" ");
        for (k, name) in ["EAX", "ECX", "EDX", "EBX", "ESP", "EBP", "ESI", "EDI"]
            .iter()
            .enumerate()
        {
            let _ = write!(s, " {name}={:#010x}", g[k]);
        }
        let _ = writeln!(s, "\n  EFLAGS={:#x}", c.eflags);
        if self.stream == Stream::Fp {
            let _ = writeln!(
                s,
                "  FCW={:#06x} FSW={:#06x} FTW={:#04x} MXCSR={:#x}",
                c.fcw(),
                c.fsw(),
                c.ftw(),
                c.mxcsr()
            );
            for i in 0..8 {
                let _ = writeln!(s, "  ST({i}) slot = {:02x?}", c.st(i));
            }
            for i in 0..8 {
                let _ = writeln!(s, "  XMM{i}={:#034x}", c.xmm(i));
            }
        }
        for (addr, bytes) in &self.mem {
            for (k, w) in bytes.chunks(16).enumerate() {
                let _ = writeln!(s, "  mem[{:#010x}] = {w:02x?}", addr + 16 * k as u32);
            }
        }
        s
    }
}

/// Assembles the items at [`CODE`].
fn render(items: &[Item]) -> Result<Vec<u8>, iced_x86::IcedError> {
    let mut a = CodeAssembler::new(32)?;
    let n = items.len();
    let pos = |t: u32| items.iter().position(|it| it.id >= t).unwrap_or(n);
    let mut labels: BTreeMap<usize, CodeLabel> = BTreeMap::new();
    for it in items {
        if let Body::Jcc { target, .. } = it.body {
            labels
                .entry(pos(target))
                .or_insert_with(|| a.create_label());
        }
    }
    for (k, it) in items.iter().enumerate() {
        if let Some(l) = labels.get_mut(&k) {
            a.set_label(l)?;
        }
        match &it.body {
            Body::Insts(v) => {
                for i in v {
                    a.add_instruction(*i)?;
                }
            }
            Body::Jcc { cc, target } => emit_jcc(&mut a, *cc, labels[&pos(*target)])?,
        }
    }
    if let Some(l) = labels.get_mut(&n) {
        a.set_label(l)?;
        a.nop()?;
    }
    a.assemble(CODE as u64)
}

// ---- generation -----------------------------------------------------------

#[derive(Clone, Copy)]
enum Opd {
    R(Register),
    M(MemoryOperand),
    I(i32),
}

fn build(code: Code, ops: &[Opd]) -> Option<Instruction> {
    use Opd::*;
    let i = match *ops {
        [] => Ok(Instruction::with(code)),
        [R(a)] => Instruction::with1(code, a),
        [M(a)] => Instruction::with1(code, a),
        [I(a)] => Instruction::with1(code, a),
        [R(a), R(b)] => Instruction::with2(code, a, b),
        [R(a), M(b)] => Instruction::with2(code, a, b),
        [M(a), R(b)] => Instruction::with2(code, a, b),
        [R(a), I(b)] => Instruction::with2(code, a, b),
        [M(a), I(b)] => Instruction::with2(code, a, b),
        [R(a), R(b), R(c)] => Instruction::with3(code, a, b, c),
        [R(a), R(b), I(c)] => Instruction::with3(code, a, b, c),
        [R(a), M(b), I(c)] => Instruction::with3(code, a, b, c),
        [M(a), R(b), R(c)] => Instruction::with3(code, a, b, c),
        [M(a), R(b), I(c)] => Instruction::with3(code, a, b, c),
        _ => return None,
    };
    i.ok()
}

fn mem_at(d: u32) -> MemoryOperand {
    MemoryOperand::with_base_displ_size(Register::EBX, d as i64, 1)
}

const R8: [Register; 8] = {
    use Register as R;
    [R::AL, R::CL, R::DL, R::BL, R::AH, R::CH, R::DH, R::BH]
};
const R16: [Register; 7] = {
    use Register as R;
    [R::AX, R::CX, R::DX, R::BX, R::SI, R::DI, R::BP]
};
const R32: [Register; 7] = {
    use Register as R;
    [R::EAX, R::ECX, R::EDX, R::EBX, R::ESI, R::EDI, R::EBP]
};
/// 32-bit destinations.
const D32: [Register; 6] = {
    use Register as R;
    [R::EAX, R::ECX, R::EDX, R::ESI, R::EDI, R::EBP]
};
const D16: [Register; 6] = {
    use Register as R;
    [R::AX, R::CX, R::DX, R::SI, R::DI, R::BP]
};

struct Gen {
    r: Rng,
    stream: Stream,
    items: Vec<Item>,
    sim: Sim,
    next_id: u32,
    /// Pushes waiting for their pop: (push id, pop instructions).
    pending: Vec<(u32, Vec<Instruction>)>,
    info: InstructionInfoFactory,
}

impl Gen {
    fn add(&mut self, body: Body, esp: Esp, pair: Option<u32>, reads: Option<u32>) -> bool {
        let it = Item {
            id: self.next_id,
            body,
            esp,
            pair,
            reads,
        };
        let mut s = self.sim.clone();
        if !s.step(&it) {
            return false;
        }
        self.sim = s;
        self.items.push(it);
        self.next_id += 1;
        true
    }

    fn insts(&mut self, v: Vec<Instruction>) -> bool {
        self.add(Body::Insts(v), Esp::None, None, None)
    }

    /// A displacement for a `size`-byte operand. Integer stream: anywhere in
    /// `[ebx+0, ebx+0x80)`. FP stream: 80-bit operands in the four 16-byte
    /// slots at 0x00–0x3F (which hold only valid 80-bit values), everything
    /// else naturally aligned (at most 16) in 0x40–0x7F.
    fn mem(&mut self, size: usize) -> MemoryOperand {
        let size = size.max(1) as u32;
        let d = match self.stream {
            Stream::Int => self.r.below((0x80 - size + 1) as usize) as u32,
            Stream::Fp if size == 10 => 16 * self.r.below(4) as u32,
            Stream::Fp => {
                let a = size.next_power_of_two().min(16);
                0x40 + a * self.r.below(((0x40 - size) / a + 1) as usize) as u32
            }
        };
        mem_at(d)
    }

    fn imm8(&mut self, m: Mnemonic) -> i32 {
        if SHIFTS.contains(&m) {
            self.r.pick(&COUNTS)
        } else if matches!(m, Mnemonic::Cmpps | Mnemonic::Cmpss) {
            self.r.below(8) as i32
        } else if self.r.chance(50) {
            self.r.pick(&[0, 1, 2, 0x7F, 0x80u8 as i8 as i32, -1])
        } else {
            self.r.next() as i8 as i32
        }
    }

    /// `code` with random operands, if it is encodable, writes neither EBX
    /// nor ESP, and passes the stream's memory rules.
    fn fill(&mut self, code: Code) -> Option<Instruction> {
        let oc = code.op_code();
        let size = oc.memory_size().size();
        let m = code.mnemonic();
        // A register bit offset can address far outside the data page.
        let bt_reg = matches!(
            m,
            Mnemonic::Bt | Mnemonic::Bts | Mnemonic::Btr | Mnemonic::Btc
        ) && oc
            .op_kinds()
            .iter()
            .any(|k| matches!(k, K::r16_reg | K::r32_reg));
        let depth = self.sim.depth.max(1) as usize;
        let mut ops = Vec::with_capacity(4);
        for &k in oc.op_kinds() {
            let r = &mut self.r;
            ops.push(match k {
                K::r8_or_mem | K::r16_or_mem | K::r32_or_mem | K::mm_or_mem | K::xmm_or_mem
                    if !bt_reg && r.chance(35) =>
                {
                    Opd::M(self.mem(size))
                }
                K::mem => Opd::M(self.mem(size)),
                K::r8_or_mem | K::r8_reg | K::r8_opcode => Opd::R(r.pick(&R8)),
                K::r16_or_mem | K::r16_reg | K::r16_rm | K::r16_opcode | K::r16_reg_mem => {
                    Opd::R(r.pick(&R16))
                }
                K::r32_or_mem | K::r32_reg | K::r32_rm | K::r32_opcode | K::r32_reg_mem => {
                    Opd::R(r.pick(&R32))
                }
                K::mm_or_mem | K::mm_reg | K::mm_rm => Opd::R(Register::MM0 + r.below(8) as u32),
                K::xmm_or_mem | K::xmm_reg | K::xmm_rm => {
                    Opd::R(Register::XMM0 + r.below(8) as u32)
                }
                K::al => Opd::R(Register::AL),
                K::cl => Opd::R(Register::CL),
                K::ax => Opd::R(Register::AX),
                K::eax => Opd::R(Register::EAX),
                K::st0 => Opd::R(Register::ST0),
                K::sti_opcode => Opd::R(Register::ST0 + r.below(depth) as u32),
                K::imm8_const_1 => Opd::I(1),
                K::imm8 => Opd::I(self.imm8(m)),
                K::imm8sex16 | K::imm8sex32 => Opd::I(r.next() as i8 as i32),
                K::imm16 => Opd::I(int32(r) as i16 as i32),
                K::imm32 => Opd::I(int32(r) as i32),
                _ => return None,
            });
        }
        let mut i = build(code, &ops)?;
        if LOCKABLE.contains(&m)
            && i.op_count() > 0
            && i.op0_kind() == iced_x86::OpKind::Memory
            && self.r.chance(30)
        {
            i.set_has_lock_prefix(true);
        }
        // A locked access (lock prefix, or xchg with memory) that splits a
        // cache line raises SIGBUS natively under split_lock_detect=fatal:
        // align it naturally (EBX is 64-byte aligned and the operand lies in
        // [ebx, ebx+0x80), so it then stays within one line).
        let has_mem = (0..i.op_count()).any(|k| i.op_kind(k) == iced_x86::OpKind::Memory);
        if has_mem && (i.has_lock_prefix() || m == Mnemonic::Xchg) {
            let size = (i.memory_size().size() as u32).max(1);
            let d = i.memory_displacement32();
            i.set_memory_displacement32(d - d % size);
        }
        let writes_reserved = self.info.info(&i).used_registers().iter().any(|u| {
            matches!(
                u.access(),
                OpAccess::Write
                    | OpAccess::CondWrite
                    | OpAccess::ReadWrite
                    | OpAccess::ReadCondWrite
            ) && matches!(
                u.register().full_register32(),
                Register::EBX | Register::ESP
            )
        });
        if writes_reserved || Encoder::new(32).encode(&i, CODE as u64).is_err() {
            return None;
        }
        Some(i)
    }

    /// One random instruction from `table`.
    fn pick_from(&mut self, table: &[Vec<Code>]) -> bool {
        let group = &table[self.r.below(table.len())];
        let code = self.r.pick(group);
        match self.fill(code) {
            Some(i) => self.insts(vec![i]),
            None => false,
        }
    }

    fn jcc(&mut self) -> bool {
        let cc = self.r.below(16);
        let target = self.next_id + 1 + self.r.below(3) as u32;
        self.add(Body::Jcc { cc, target }, Esp::None, None, None)
    }

    /// `pushfd; pop r`.
    fn pushfd_pop(&mut self) -> bool {
        let d = self.r.pick(&D32);
        let v = vec![
            Instruction::with(Code::Pushfd),
            Instruction::with1(Code::Pop_r32, d).unwrap(),
        ];
        self.add(Body::Insts(v), Esp::None, None, Some(STATUS_FLAGS))
    }

    /// A push whose pop comes later (one of the pending pops).
    fn push(&mut self) -> bool {
        if self.pending.len() >= 4 {
            return false;
        }
        let i1 = |c, op| Instruction::with1(c, op).unwrap();
        let im = |c, m: MemoryOperand| Instruction::with1(c, m).unwrap();
        let pop32 = |g: &mut Gen| {
            if g.r.chance(25) {
                let m = g.mem(4);
                im(Code::Pop_rm32, m)
            } else {
                i1(Code::Pop_r32, g.r.pick(&D32))
            }
        };
        let (push, pop, reads) = match self.r.below(10) {
            0..=1 => (i1(Code::Push_r32, self.r.pick(&R32)), pop32(self), None),
            2 => (
                Instruction::with1(Code::Pushd_imm32, int32(&mut self.r) as i32).unwrap(),
                pop32(self),
                None,
            ),
            3 => {
                let m = self.mem(4);
                (im(Code::Push_rm32, m), pop32(self), None)
            }
            4 => {
                let push = if self.r.chance(70) {
                    i1(Code::Push_r16, self.r.pick(&R16))
                } else {
                    let m = self.mem(2);
                    im(Code::Push_rm16, m)
                };
                let pop = if self.r.chance(70) {
                    i1(Code::Pop_r16, self.r.pick(&D16))
                } else {
                    let m = self.mem(2);
                    im(Code::Pop_rm16, m)
                };
                (push, pop, None)
            }
            5 => (
                Instruction::with(Code::Pushfd),
                Instruction::with(Code::Popfd),
                Some(STATUS_FLAGS),
            ),
            6 => (
                Instruction::with(Code::Pushfd),
                pop32(self),
                Some(STATUS_FLAGS),
            ),
            7 => {
                let v = (self.r.next32() & STATUS_FLAGS) | 2;
                (
                    Instruction::with1(Code::Pushd_imm32, v as i32).unwrap(),
                    Instruction::with(Code::Popfd),
                    None,
                )
            }
            _ => (
                Instruction::with(Code::Pushad),
                Instruction::with(Code::Popad),
                None,
            ),
        };
        let id = self.next_id;
        if !self.add(Body::Insts(vec![push]), Esp::Push, None, reads) {
            return false;
        }
        self.pending.push((id, vec![pop]));
        true
    }

    /// The pop of the innermost pending push.
    fn pop(&mut self) -> bool {
        let Some((push, body)) = self.pending.last().cloned() else {
            return false;
        };
        let id = self.next_id;
        if !self.add(Body::Insts(body), Esp::Pop, Some(push), None) {
            return false;
        }
        self.pending.pop();
        let p = self.items.iter_mut().find(|it| it.id == push).unwrap();
        p.pair = Some(id);
        true
    }

    /// `div`/`idiv` that cannot fault (see the module docs).
    fn div(&mut self) -> bool {
        use Register as R;
        let signed = self.r.chance(50);
        let bits = self.r.pick(&[8u32, 16, 32]);
        let (divisors, cw): (&[Register], Code) = match bits {
            8 => (&[R::AL, R::CL, R::DL, R::CH, R::DH], Code::Cbw),
            16 => (&[R::AX, R::CX, R::SI, R::DI, R::BP], Code::Cwd),
            _ => (&[R::EAX, R::ECX, R::ESI, R::EDI, R::EBP], Code::Cdq),
        };
        let (or_r, div_r) = match (bits, signed) {
            (8, false) => (Code::Or_rm8_imm8, Code::Div_rm8),
            (8, true) => (Code::Or_rm8_imm8, Code::Idiv_rm8),
            (16, false) => (Code::Or_rm16_imm8, Code::Div_rm16),
            (16, true) => (Code::Or_rm16_imm8, Code::Idiv_rm16),
            (_, false) => (Code::Or_rm32_imm8, Code::Div_rm32),
            (_, true) => (Code::Or_rm32_imm8, Code::Idiv_rm32),
        };
        let d = if self.r.chance(30) {
            Opd::M(self.mem(bits as usize / 8))
        } else {
            Opd::R(self.r.pick(divisors))
        };
        let or1 = build(or_r, &[d, Opd::I(1)]).unwrap();
        let dv = build(div_r, &[d]).unwrap();
        let (acc, hi) = match bits {
            8 => (R::AL, R::AH),
            16 => (R::AX, R::DX),
            _ => (R::EAX, R::EDX),
        };
        let v = if signed {
            let sar = match bits {
                8 => Code::Sar_rm8_1,
                16 => Code::Sar_rm16_1,
                _ => Code::Sar_rm32_1,
            };
            vec![
                Instruction::with2(sar, acc, 1).unwrap(),
                or1,
                Instruction::with(cw),
                dv,
            ]
        } else {
            let xor = match bits {
                8 => Code::Xor_rm8_r8,
                16 => Code::Xor_rm16_r16,
                _ => Code::Xor_rm32_r32,
            };
            vec![Instruction::with2(xor, hi, hi).unwrap(), or1, dv]
        };
        self.insts(v)
    }

    /// A string instruction with ESI/EDI pointing into the data area and
    /// ECX = 0..5 for `rep`.
    fn string(&mut self) -> bool {
        use Register as R;
        use RepPrefixKind as P;
        let op = self.r.below(5);
        let size = self.r.pick(&[1u32, 2, 4]);
        // F2 on movs/stos/lods acts as rep too.
        let rep = match self.r.below(3) {
            0 => P::None,
            1 => P::Repe,
            _ if op >= 3 || self.r.chance(30) => P::Repne,
            _ => P::Repe,
        };
        let s = |b, w, d| match size {
            1 => b,
            2 => w,
            _ => d,
        };
        let i = match op {
            0 => s(
                Instruction::with_movsb(32, R::None, rep),
                Instruction::with_movsw(32, R::None, rep),
                Instruction::with_movsd(32, R::None, rep),
            ),
            1 => s(
                Instruction::with_stosb(32, rep),
                Instruction::with_stosw(32, rep),
                Instruction::with_stosd(32, rep),
            ),
            2 => s(
                Instruction::with_lodsb(32, R::None, rep),
                Instruction::with_lodsw(32, R::None, rep),
                Instruction::with_lodsd(32, R::None, rep),
            ),
            3 => s(
                Instruction::with_cmpsb(32, R::None, rep),
                Instruction::with_cmpsw(32, R::None, rep),
                Instruction::with_cmpsd(32, R::None, rep),
            ),
            _ => s(
                Instruction::with_scasb(32, rep),
                Instruction::with_scasw(32, rep),
                Instruction::with_scasd(32, rep),
            ),
        }
        .unwrap();
        let mut v = Vec::new();
        let lea = |g: &mut Gen, r| {
            let d = mem_at(g.r.below(0x6C) as u32);
            Instruction::with2(Code::Lea_r32_m, r, d).unwrap()
        };
        if matches!(op, 0 | 2 | 3) {
            v.push(lea(self, R::ESI));
        }
        if matches!(op, 0 | 1 | 3 | 4) {
            v.push(lea(self, R::EDI));
        }
        if rep != P::None {
            let n = self.r.below(6) as u32;
            v.push(Instruction::with2(Code::Mov_r32_imm32, R::ECX, n).unwrap());
        }
        v.push(i);
        self.insts(v)
    }

    fn int_item(&mut self) -> bool {
        let t = tables();
        match self.r.below(100) {
            0..=49 => self.pick_from(&t.int),
            50..=64 => self.pick_from(&t.consumers),
            65..=70 => self.div(),
            71..=78 => self.push(),
            79..=82 => self.pushfd_pop(),
            83..=86 => self.string(),
            87..=89 => {
                let v = (self.r.next32() & STATUS_FLAGS) | 2;
                self.insts(vec![
                    Instruction::with1(Code::Pushd_imm32, v as i32).unwrap(),
                    Instruction::with(Code::Popfd),
                ])
            }
            _ => self.jcc(),
        }
    }

    /// `fnstsw ax` with C1 (not modelled everywhere, see
    /// [`crate::DEFAULT_FSW_MASK`]) cleared: `and ah, 0xFD`.
    fn fnstsw(&mut self) -> bool {
        self.insts(vec![
            Instruction::with1(Code::Fnstsw_AX, Register::AX).unwrap(),
            Instruction::with2(Code::And_rm8_imm8, Register::AH, 0xFD).unwrap(),
        ])
    }

    /// `mov word [m], fcw; fldcw [m]` with every exception masked.
    fn fldcw(&mut self) -> bool {
        let fcw = random_fcw(&mut self.r);
        let m = self.mem(2);
        self.insts(vec![
            Instruction::with2(Code::Mov_rm16_imm16, m, fcw as i32).unwrap(),
            Instruction::with1(Code::Fldcw_m2byte, m).unwrap(),
        ])
    }

    /// `mov dword [m], mxcsr; ldmxcsr [m]` with every exception masked.
    fn ldmxcsr(&mut self) -> bool {
        let v = random_mxcsr(&mut self.r) | (self.r.next32() & 0x3F);
        let m = self.mem(4);
        self.insts(vec![
            Instruction::with2(Code::Mov_rm32_imm32, m, v as i32).unwrap(),
            Instruction::with1(Code::Ldmxcsr_m32, m).unwrap(),
        ])
    }

    /// `lea edi, [ebx+d]; maskmovq mm, mm`.
    fn maskmovq(&mut self) -> bool {
        let d = mem_at(0x40 + 8 * self.r.below(8) as u32);
        let (a, b) = (self.r.below(8) as u32, self.r.below(8) as u32);
        let mq =
            Instruction::with_maskmovq(32, Register::MM0 + a, Register::MM0 + b, Register::None);
        self.insts(vec![
            Instruction::with2(Code::Lea_r32_m, Register::EDI, d).unwrap(),
            mq.unwrap(),
        ])
    }

    fn fp_item(&mut self, weights: [usize; 4]) -> bool {
        let t = tables();
        let total: usize = weights.iter().sum();
        let mut x = self.r.below(total);
        let mut cat = 0;
        while x >= weights[cat] {
            x -= weights[cat];
            cat += 1;
        }
        match cat {
            0 => {
                if self.sim.mmx {
                    return self.insts(vec![Instruction::with(Code::Emms)]);
                }
                match self.r.below(100) {
                    0..=7 => self.fnstsw(),
                    8..=11 => self.fldcw(),
                    _ if self.sim.depth < 2 && self.r.chance(60) => self.pick_from(&t.x87_loads),
                    _ => self.pick_from(&t.x87),
                }
            }
            1 => {
                if self.r.chance(5) {
                    self.ldmxcsr()
                } else {
                    self.pick_from(&t.sse)
                }
            }
            2 => {
                if self.r.chance(4) {
                    self.maskmovq()
                } else {
                    self.pick_from(&t.mmx)
                }
            }
            _ => match self.r.below(10) {
                0..=2 => self.jcc(),
                3 => self.pushfd_pop(),
                _ => self.pick_from(&t.fp_int),
            },
        }
    }
}

fn random_fcw(r: &mut Rng) -> u16 {
    if r.chance(40) {
        0x027F
    } else {
        0x007F | (r.pick(&[0u16, 2, 3]) << 8) | ((r.below(4) as u16) << 10)
    }
}

fn random_mxcsr(r: &mut Rng) -> u32 {
    if r.chance(40) {
        0x1F80
    } else {
        0x1F80
            | (r.below(4) as u32) << 13
            | if r.chance(50) { 0x8000 } else { 0 }
            | if r.chance(50) { 0x40 } else { 0 }
    }
}

fn program_rng(stream: Stream, seed: u64, index: usize) -> Rng {
    let salt = match stream {
        Stream::Int => 0x494E_5400,
        Stream::Fp => 0x4650_0000,
    };
    let mut r = Rng(seed ^ salt);
    let k = r.next() ^ index as u64;
    let mut r = Rng(k);
    r.next();
    r
}

/// The initial state: GPRs from the integer pool, random status flags (DF
/// clear); FP: random FCW precision/rounding and MXCSR rounding/FTZ/DAZ
/// (exceptions masked), XMM lanes from the f32 pool, 0–3 values preloaded
/// on the x87 stack, the other register slots random (MMX inputs). Data
/// at `[ebx+0, ebx+0x80)`: integers; FP: four 80-bit values, then f64,
/// f32, int32, int16 or random chunks.
fn initial(stream: Stream, r: &mut Rng, name: &str) -> (CpuState, Vec<(u32, Vec<u8>)>) {
    let mut init = case_from_bytes(name, vec![0x90]).init;
    for k in [0, 1, 2, 5, 6, 7] {
        init.regs[k] = int32(r);
    }
    init.eflags = 0x2 | (r.next32() & STATUS_FLAGS & !DF);
    let mut data = Vec::with_capacity(0x80);
    match stream {
        Stream::Int => {
            for _ in 0..32 {
                data.extend(int32(r).to_le_bytes());
            }
        }
        Stream::Fp => {
            init.set_fcw(random_fcw(r));
            init.set_mxcsr(random_mxcsr(r));
            for i in 0..8 {
                init.set_xmm(i, f32_lanes(r));
            }
            let depth = r.below(4);
            let top = (8 - depth) & 7;
            init.set_fsw((top as u16) << 11);
            let mut ftw = 0u8;
            for i in 0..8 {
                if i < depth {
                    init.set_st(i, f80(r));
                    ftw |= 1 << ((top + i) & 7);
                } else {
                    let mut v = ext(false, r.next() as u16 & 0x7FFF, r.next());
                    v[..4].copy_from_slice(&int32(r).to_le_bytes());
                    init.set_st(i, v);
                }
            }
            init.set_ftw(ftw);
            for _ in 0..4 {
                data.extend(f80(r));
                data.extend([0u8; 6]);
            }
            for _ in 0..8 {
                let chunk: u64 = match r.below(5) {
                    0 => r.pick(f64_pool()),
                    1 => r.pick(f32_pool()) as u64 | (r.pick(f32_pool()) as u64) << 32,
                    2 => int32(r) as u64 | (int32(r) as u64) << 32,
                    3 => (0..4).fold(0, |x, k| x | (int32(r) as u16 as u64) << (16 * k)),
                    _ => r.next(),
                };
                data.extend(chunk.to_le_bytes());
            }
        }
    }
    (init, vec![(X, data)])
}

/// Program `index` of `stream` for `seed`.
pub fn random_program(stream: Stream, seed: u64, index: usize) -> Program {
    let name = format!("fuzz-{} seed={seed:#x} #{index}", stream.tag());
    let mut r = program_rng(stream, seed, index);
    let (init, mem) = initial(stream, &mut r, &name);
    let depth0 = init.ftw().count_ones() as i32;
    let n = 1 + r.below(8);
    const FLAVORS: [[usize; 4]; 4] = [
        [60, 15, 10, 15],
        [15, 60, 10, 15],
        [15, 15, 55, 15],
        [30, 30, 25, 15],
    ];
    let weights = FLAVORS[r.below(4)];
    let mut g = Gen {
        r,
        stream,
        items: Vec::new(),
        sim: Sim::new(depth0),
        next_id: 0,
        pending: Vec::new(),
        info: InstructionInfoFactory::new(),
    };
    let mut made = 0;
    for _ in 0..400 {
        if made == n {
            break;
        }
        if !g.pending.is_empty() && g.r.chance(20) && g.pop() {
            continue;
        }
        let ok = match stream {
            Stream::Int => g.int_item(),
            Stream::Fp => g.fp_item(weights),
        };
        made += ok as usize;
    }
    // Branches past the end land on the first trailing pop (or the end).
    let end = g.next_id;
    for it in &mut g.items {
        if let Body::Jcc { target, .. } = &mut it.body {
            *target = (*target).min(end);
        }
    }
    // Replay with the clamped targets, then balance the stack.
    let mut s = Sim::new(depth0);
    assert!(
        g.items.iter().all(|it| s.step(it)),
        "{name}: generator broke its own rules"
    );
    g.sim = s;
    while !g.pending.is_empty() {
        assert!(g.pop(), "{name}: cannot balance the stack");
    }
    if g.items.is_empty() {
        g.items.push(Item {
            id: 0,
            body: Body::Insts(vec![Instruction::with(Code::Nopd)]),
            esp: Esp::None,
            pair: None,
            reads: None,
        });
    }
    Program {
        name,
        stream,
        items: g.items,
        init,
        mem,
    }
}

/// `n` integer-stream cases for `seed` (see the module docs).
pub fn random_cases(seed: u64, n: usize) -> Vec<Case> {
    (0..n)
        .map(|k| random_program(Stream::Int, seed, k).case())
        .collect()
}

/// `n` FP-stream cases (x87, SSE, MMX) for `seed`.
pub fn random_fp_cases(seed: u64, n: usize) -> Vec<Case> {
    (0..n)
        .map(|k| random_program(Stream::Fp, seed, k).case())
        .collect()
}

// ---- shrinking ------------------------------------------------------------

/// A mismatch set that is not a broken (natively faulting) case.
fn genuine(m: &[Mismatch]) -> bool {
    !m.is_empty() && m.iter().all(|x| x.field != "native status")
}

/// The field of the mismatch reported for a case whose lifted C does not
/// build.
pub const BUILD_FAILURE: &str = "lifted build";

/// The compiler's error lines (at most 12), paths trimmed to file names.
fn error_excerpt(msg: &str) -> String {
    let lines: Vec<String> = msg
        .lines()
        .filter(|l| l.contains("error"))
        .take(12)
        .map(|l| match l.find("cases.c:") {
            Some(k) => l[k..].to_string(),
            None => l.to_string(),
        })
        .collect();
    if lines.is_empty() {
        msg.to_string()
    } else {
        lines.join("\n")
    }
}

/// [`try_run_cases_with`] for `cases`; if their lifted runner does not
/// build, bisects (building each half) down to the single cases that fail
/// and reports each as a [`BUILD_FAILURE`] mismatch with the compiler's
/// error lines.
fn run_bisecting(cases: &[Case], opts: &RunOpts) -> Vec<Mismatch> {
    match try_run_cases_with(cases, opts) {
        Ok(m) => m,
        Err(e) if cases.len() == 1 => vec![Mismatch {
            case: cases[0].name.clone(),
            field: BUILD_FAILURE.to_string(),
            native: "-".to_string(),
            lifted: error_excerpt(&e),
        }],
        Err(_) => {
            let (a, b) = cases.split_at(cases.len() / 2);
            let mut m = run_bisecting(a, opts);
            m.extend(run_bisecting(b, opts));
            m
        }
    }
}

/// Runs `cases` in `parts` chunks in parallel (see [`run_bisecting`]), each
/// with its own lifted runner built under a per-run scratch directory that
/// is deleted afterwards (fuzz case sets are one-off). The shared parent
/// `target/difftest-scratch` is never removed: concurrent runs create their
/// directories in it.
fn run_in_scratch(cases: &[Case], parts: usize, base: &RunOpts) -> Vec<Mismatch> {
    let root = target_dir().join("difftest-scratch").join(unique("fuzz"));
    let opts = RunOpts {
        build_root: Some(root.clone()),
        ..base.clone()
    };
    let chunk = cases.len().div_ceil(parts).max(1);
    let m = std::thread::scope(|s| {
        let runs: Vec<_> = cases
            .chunks(chunk)
            .map(|c| s.spawn(|| run_bisecting(c, &opts)))
            .collect();
        runs.into_iter()
            .flat_map(|h| h.join().unwrap_or_else(|e| std::panic::resume_unwind(e)))
            .collect()
    });
    let _ = std::fs::remove_dir_all(&root);
    m
}

/// [`crate::run_cases`] for a large one-off case set: 8 chunks in parallel
/// (compiling one C file of 20 000 lifted functions dominates otherwise),
/// built in a scratch directory that is deleted afterwards. A case whose
/// lifted C does not build is a [`BUILD_FAILURE`] mismatch (found by
/// bisection), so [`failure_report`] can name and shrink it.
pub fn run(cases: &[Case]) -> Vec<Mismatch> {
    run_in_scratch(cases, 8, &RunOpts::default())
}

/// Deletes items one at a time (a push with its pop) while the case still
/// mismatches (other than by faulting natively).
pub fn shrink(p: &Program, mismatches: Vec<Mismatch>) -> (Program, Vec<Mismatch>) {
    let (mut cur, mut cur_m) = (p.clone(), mismatches);
    loop {
        let cands: Vec<Program> = (0..cur.items.len())
            .filter_map(|k| cur.without(k))
            .collect();
        if cands.is_empty() {
            break;
        }
        let cases: Vec<Case> = cands
            .iter()
            .enumerate()
            .map(|(j, c)| {
                let mut c = c.case();
                c.name = format!("{} (shrink {j})", c.name);
                c
            })
            .collect();
        let mut by: BTreeMap<String, Vec<Mismatch>> = BTreeMap::new();
        for x in run_in_scratch(&cases, 1, &RunOpts::default()) {
            by.entry(x.case.clone()).or_default().push(x);
        }
        let found = cases
            .iter()
            .position(|c| by.get(&c.name).is_some_and(|v| genuine(v)));
        let Some(j) = found else { break };
        cur = cands[j].clone();
        cur_m = by.remove(&cases[j].name).unwrap();
        for x in &mut cur_m {
            x.case = cur.name.clone();
        }
    }
    (cur, cur_m)
}

/// The text for a failed fuzz run: every failing case's name, and for the
/// first few the shrunk listing, initial state and mismatches.
pub fn failure_report(stream: Stream, seed: u64, m: &[Mismatch]) -> String {
    let mut by: BTreeMap<String, Vec<Mismatch>> = BTreeMap::new();
    for x in m {
        by.entry(x.case.clone()).or_default().push(x.clone());
    }
    let mut out = format!(
        "fuzz {stream:?} seed {seed:#x}: {} mismatches in {} cases (reproduce with DIFFTEST_SEED={seed:#x})\n",
        m.len(),
        by.len()
    );
    let index = |name: &str| {
        name.rsplit('#')
            .next()
            .and_then(|k| k.parse::<usize>().ok())
    };
    for (name, v) in by.iter().take(SHRINK_LIMIT) {
        let Some(k) = index(name) else {
            let _ = writeln!(out, "\n{name}: not a fuzz case: {v:#?}");
            continue;
        };
        let p = random_program(stream, seed, k);
        let before = p.instruction_count();
        let (s, sm) = if genuine(v) {
            shrink(&p, v.clone())
        } else {
            (p, v.clone())
        };
        let _ = writeln!(
            out,
            "\n{name}: {} mismatches; shrunk from {before} to {} instructions:\n{}initial state:\n{}mismatches:",
            v.len(),
            s.instruction_count(),
            s.listing(),
            s.describe_init()
        );
        for x in &sm {
            let _ = writeln!(
                out,
                "  {}: native {}, lifted {}",
                x.field, x.native, x.lifted
            );
        }
    }
    if by.len() > SHRINK_LIMIT {
        let rest: Vec<&String> = by.keys().skip(SHRINK_LIMIT).take(50).collect();
        let _ = writeln!(out, "\nother failing cases (not shrunk): {rest:?}");
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    /// No locked access splits a cache line: lock-prefixed instructions and
    /// xchg with memory use naturally aligned operands.
    fn locked_accesses_are_aligned(p: &Program) {
        let code = p.code();
        for i in Decoder::with_ip(32, &code, CODE as u64, DecoderOptions::NONE) {
            let mem = (0..i.op_count()).any(|k| i.op_kind(k) == iced_x86::OpKind::Memory);
            if mem && (i.has_lock_prefix() || i.mnemonic() == Mnemonic::Xchg) {
                let size = i.memory_size().size() as u32;
                let addr = X + i.memory_displacement32();
                assert_eq!(addr % size, 0, "{}: {i}", p.name);
                assert_eq!(addr / 64, (addr + size - 1) / 64, "{}: {i}", p.name);
            }
        }
    }

    #[test]
    fn generation_is_deterministic_and_valid() {
        for stream in [Stream::Int, Stream::Fp] {
            for k in 0..2000 {
                let a = random_program(stream, 7, k);
                let b = random_program(stream, 7, k);
                assert_eq!(a.case(), b.case());
                assert!(a.check().is_some());
                locked_accesses_are_aligned(&a);
            }
        }
        assert_ne!(
            random_program(Stream::Int, 7, 0).case().code,
            random_program(Stream::Int, 8, 0).case().code
        );
    }

    /// Every whitelisted mnemonic has at least one encoding.
    #[test]
    fn every_mnemonic_has_an_encoding() {
        let t = tables();
        for (name, v, n) in [
            ("int", &t.int, INT_MNEMONICS.len() + 32),
            ("consumers", &t.consumers, CONSUMER_MNEMONICS.len() + 32),
            ("x87", &t.x87, X87_MNEMONICS.len()),
            ("x87 loads", &t.x87_loads, X87_LOADS.len()),
            ("sse", &t.sse, SSE_MNEMONICS.len()),
            ("mmx", &t.mmx, MMX_MNEMONICS.len()),
            ("fp int", &t.fp_int, FP_INT_MNEMONICS.len() + 32),
        ] {
            let got: Vec<Mnemonic> = v.iter().map(|g| g[0].mnemonic()).collect();
            assert_eq!(got.len(), n, "{name}: {got:?}");
        }
    }

    /// A case whose lifted C does not compile is found by bisection and
    /// reported by name, with its listing, the compiler error and the seed.
    #[test]
    fn build_failures_are_bisected_and_reported() {
        if let Err(why) = crate::native_available() {
            eprintln!("skipping: {why}");
            return;
        }
        let cases = random_cases(0xC0FFEE, 40);
        let bad = cases[17].name.clone();
        let opts = RunOpts {
            break_c_of: Some(bad.clone()),
            ..RunOpts::default()
        };
        let m = run_in_scratch(&cases, 2, &opts);
        assert_eq!(m.len(), 1, "{m:#?}");
        assert_eq!(
            (m[0].case.as_str(), m[0].field.as_str()),
            (bad.as_str(), BUILD_FAILURE)
        );
        assert!(
            m[0].lifted.contains("injected build failure"),
            "{}",
            m[0].lifted
        );
        let report = failure_report(Stream::Int, 0xC0FFEE, &m);
        let listing = random_program(Stream::Int, 0xC0FFEE, 17).listing();
        for want in [
            bad.as_str(),
            "DIFFTEST_SEED=0xc0ffee",
            "injected build failure",
            listing.as_str(),
        ] {
            assert!(report.contains(want), "missing {want:?} in:\n{report}");
        }
    }
}
