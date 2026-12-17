//! Function and basic-block discovery over 32-bit x86 guest code.
//!
//! Phase 1 computes the complete set of function entries to a fixed point:
//! definite seeds (entry, extra entries, hints, and every direct call target
//! reached from definite or accepted code) plus speculative seeds that sit
//! at a function-boundary position, are not excluded by the caller (the
//! profile's `exclude_functions`), and survive trial decoding without an
//! invalid or implausible instruction. The speculative seeds are
//! code-pointing immediates and the targets of aligned 32-bit code pointers
//! in data ranges, or in code ranges where no instruction or jump table of
//! the final code covers the pointer's bytes (data embedded in a code
//! section). A pointer in a run of at least two in data (a vtable) or an
//! immediate may follow a ret, jmp, ud2, hlt, padding or a code-range
//! start; a seed named only by lone pointers (R65) must follow padding, a
//! code-range start or a ret, or else start with `push ebp; mov ebp, esp`.
//! A speculative seed is also rejected when it lies strictly inside an
//! instruction of the final code (definite or accepted), or when an
//! instruction of that code that can fall through (anything but a jmp, ret,
//! switch or halt) ends exactly at it: such a seed is a data constant that
//! would split real code (R55).
//! `int 2Dh` immediately followed by `int3` is one 3-byte unit that falls
//! through past the CC (R56); a standalone `int3` ends its path.
//! Phase 2 builds every function's CFG against that final entry set. All
//! sets are ordered, so the result does not depend on seed order.

mod switch;

use crate::image::Image;
use iced_x86::{Code, Decoder, DecoderOptions, FlowControl, Instruction, Mnemonic, OpKind};
use std::collections::{BTreeMap, BTreeSet, HashMap};
use std::ops::Range;

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Terminator {
    Fallthrough(u32),
    Jump(u32),
    Branch {
        taken: u32,
        not_taken: u32,
    },
    /// `jmp [reg*4 + disp]`; `targets` is the whole table in index order
    /// (duplicates kept), starting at address `table`: `disp` itself, or
    /// below it when the table is also indexed negatively (the first case is
    /// then `(table - disp) / 4 < 0`). A bound check's default is the
    /// preceding `ja` edge.
    Switch {
        table: u32,
        targets: Vec<u32>,
    },
    Ret {
        pop: u16,
    },
    TailCall(u32),
    IndirectJump,
    Halt,
    /// End of a lifted snippet; never produced by `discover`.
    Exit,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Block {
    pub start: u32,
    pub insts: Vec<Instruction>,
    pub term: Terminator,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Function {
    pub start: u32,
    pub blocks: BTreeMap<u32, Block>,
}

#[derive(Debug, Clone, PartialEq, Eq, Default)]
pub struct Program {
    pub functions: BTreeMap<u32, Function>,
    /// Addresses in definite code that failed to decode, sorted.
    pub bad_decodes: Vec<u32>,
    /// Speculative seeds rejected (by any of the seed tests, including a
    /// failed trial decode).
    pub rejected_seeds: usize,
}

/// Disjoint, merged address ranges (jump tables).
#[derive(Debug, Clone, Default, PartialEq)]
struct RangeSet(BTreeMap<u32, u32>);

impl RangeSet {
    fn insert(&mut self, r: Range<u32>) {
        if r.is_empty() {
            return;
        }
        let (mut s, mut e) = (r.start, r.end);
        let hit: Vec<(u32, u32)> = self
            .0
            .range(..=e)
            .rev()
            .take_while(|&(_, &end)| end >= s)
            .map(|(&k, &v)| (k, v))
            .collect();
        for (k, v) in hit {
            self.0.remove(&k);
            s = s.min(k);
            e = e.max(v);
        }
        self.0.insert(s, e);
    }

    fn overlaps(&self, a: u32, len: u32) -> bool {
        self.0
            .range(..a.saturating_add(len))
            .next_back()
            .is_some_and(|(_, &e)| e > a)
    }
}

/// A recognised jump table.
struct Table {
    table: u32,
    targets: Vec<u32>,
    ranges: Vec<Range<u32>>,
}

/// What an instruction does to control flow.
enum Flow {
    /// Falls through (including indirect calls and other instructions).
    Next,
    /// Direct call; falls through.
    Call(u32),
    Jump(u32),
    Cond(u32),
    Switch(Table),
    Indirect,
    Ret(u16),
    Halt,
}

/// Decodes one instruction at `va`; `None` for an invalid opcode or any
/// byte outside a code range.
fn decode(img: &dyn Image, va: u32) -> Option<Instruction> {
    if !img.is_code(va) {
        return None;
    }
    let bytes = (1..=15usize).rev().find_map(|n| img.read(va, n))?;
    let i = Decoder::with_ip(32, bytes, va as u64, DecoderOptions::NONE).decode();
    if i.is_invalid() {
        return None;
    }
    let last = va.checked_add(i.len() as u32 - 1)?;
    img.is_code(last).then_some(i)
}

/// Whether `i` is `int 2Dh` (CD 2D) immediately followed by an `int3` (CC)
/// byte in code: the XAPI debug-service trap, after which the kernel
/// resumes past the CC (R56).
pub fn is_int2d_pair(img: &dyn Image, i: &Instruction) -> bool {
    i.code() == Code::Int_imm8
        && i.immediate8() == 0x2D
        && img.is_code(i.next_ip32())
        && img.read(i.next_ip32(), 1) == Some(&[0xCC][..])
}

/// Where control continues after `i` when it falls through: the next
/// instruction, or past the CC of an `int 2Dh; int3` pair, which is one
/// unit (the CC is never decoded as an instruction).
fn next_ip(img: &dyn Image, i: &Instruction) -> u32 {
    i.next_ip32() + is_int2d_pair(img, i) as u32
}

/// Instructions that end exactly at `end`, shortest first (decoding
/// backwards: each candidate depends only on the bytes).
fn ending_at(img: &dyn Image, end: u32) -> impl Iterator<Item = Instruction> + '_ {
    (1..=15u32).filter_map(move |k| {
        let i = decode(img, end.checked_sub(k)?)?;
        (i.len() as u32 == k).then_some(i)
    })
}

fn classify(img: &dyn Image, i: &Instruction) -> Flow {
    if i.mnemonic() == Mnemonic::Hlt {
        return Flow::Halt;
    }
    let near = i.op0_kind() == OpKind::NearBranch32;
    match i.flow_control() {
        FlowControl::Next | FlowControl::IndirectCall | FlowControl::XbeginXabortXend => Flow::Next,
        FlowControl::Call if near => Flow::Call(i.near_branch32()),
        FlowControl::Call => Flow::Next,
        FlowControl::UnconditionalBranch if near => Flow::Jump(i.near_branch32()),
        // A CS reload (`jmp far sel:off`): segments are flat, so control
        // continues at the offset.
        FlowControl::UnconditionalBranch if i.code() == Code::Jmp_ptr1632 => {
            Flow::Jump(i.far_branch32())
        }
        FlowControl::UnconditionalBranch => Flow::Indirect,
        FlowControl::ConditionalBranch => Flow::Cond(i.near_branch_target() as u32),
        FlowControl::IndirectBranch => match switch::analyze(img, i) {
            Some(t) => Flow::Switch(t),
            None => Flow::Indirect,
        },
        FlowControl::Return => Flow::Ret(if i.op_count() > 0 { i.immediate16() } else { 0 }),
        FlowControl::Interrupt if i.mnemonic() == Mnemonic::Int3 => Flow::Halt,
        FlowControl::Interrupt => Flow::Next,
        FlowControl::Exception => Flow::Halt,
    }
}

/// `push imm32`, `mov r32, imm32` and `mov [mem], imm32` immediates.
fn imm32_operand(i: &Instruction) -> Option<u32> {
    matches!(
        i.code(),
        Code::Pushd_imm32 | Code::Mov_r32_imm32 | Code::Mov_rm32_imm32
    )
    .then(|| i.immediate32())
}

/// Instructions compiled user code never contains; speculative code that
/// decodes one is rejected (definite code is not filtered).
fn implausible(i: &Instruction) -> bool {
    use Mnemonic::*;
    let far = matches!(
        i.code(),
        Code::Call_ptr1616
            | Code::Call_ptr1632
            | Code::Call_m1616
            | Code::Call_m1632
            | Code::Jmp_ptr1616
            | Code::Jmp_ptr1632
            | Code::Jmp_m1616
            | Code::Jmp_m1632
    );
    let ctrl_reg = i.mnemonic() == Mov
        && (0..i.op_count()).any(|k| {
            i.op_kind(k) == OpKind::Register && {
                let r = i.op_register(k);
                r.is_cr() || r.is_dr()
            }
        });
    let int_n = i.mnemonic() == Int && i.immediate8() != 3;
    far || ctrl_reg
        || int_n
        || matches!(
            i.mnemonic(),
            In | Out
                | Insb
                | Insw
                | Insd
                | Outsb
                | Outsw
                | Outsd
                | Hlt
                | Cli
                | Sti
                | Iret
                | Iretd
                | Iretq
                | Sgdt
                | Sidt
                | Lgdt
                | Lidt
                | Sldt
                | Lldt
                | Str
                | Ltr
                | Smsw
                | Lmsw
                | Rdmsr
                | Wrmsr
                | Invd
                | Wbinvd
                | Invlpg
                | Daa
                | Das
                | Aaa
                | Aas
                | Aam
                | Aad
                | Bound
                | Arpl
                | Into
                | Les
                | Lds
                | Lss
                | Lfs
                | Lgs
                | Retf
        )
}

/// A decoded instruction as phase 1 records it.
#[derive(Clone, Copy)]
struct Inst {
    len: u8,
    /// Control can continue at `start + len` (not a jmp, ret, switch or
    /// halt).
    falls: bool,
}

/// Whether a seed at `s` would split the code in `insts`: it lies strictly
/// inside one of its instructions, or one that can fall through ends at it.
fn splits(insts: &HashMap<u32, Inst>, s: u32) -> bool {
    (1..16u32).any(|k| {
        s.checked_sub(k)
            .and_then(|a| insts.get(&a))
            .is_some_and(|i| i.len as u32 > k || (i.len as u32 == k && i.falls))
    })
}

/// Whether an instruction in `insts` overlaps `[a, a + len)`.
fn covers(insts: &HashMap<u32, Inst>, a: u32, len: u32) -> bool {
    (0..len + 15).any(|k| {
        a.checked_add(len)
            .and_then(|e| e.checked_sub(k + 1))
            .and_then(|s| insts.get(&s).map(|i| (s, i)))
            .is_some_and(|(s, i)| s as u64 + i.len as u64 > a as u64)
    })
}

/// Aligned 32-bit code pointers in the image (speculative seeds).
#[derive(Default)]
struct Pointers {
    /// Targets of the pointers in data ranges that sit in a run of at least
    /// two (vtables).
    runs: BTreeSet<u32>,
    /// Targets of the other pointers in data ranges.
    lone: BTreeSet<u32>,
    /// Pointers in code ranges: location -> target. One counts only while
    /// its four bytes are not decoded code or table bytes.
    code: BTreeMap<u32, u32>,
}

/// The evidence that a seed starts a function (see [`Ctx::boundary`]).
#[derive(Clone, Copy, PartialEq, Eq)]
enum Boundary {
    /// Padding, a code-range start, or a ret ends at the seed.
    Strict,
    /// Only a jmp, ud2 or hlt ends at the seed.
    Jump,
}

/// Phase-1 exploration results: instruction starts, direct call targets,
/// code-pointing immediates and jump-table ranges.
#[derive(Default)]
struct Found {
    insts: HashMap<u32, Inst>,
    calls: BTreeSet<u32>,
    imms: BTreeSet<u32>,
    tables: Vec<Range<u32>>,
}

/// The result of one [`Ctx::pass`].
struct Pass {
    entries: BTreeSet<u32>,
    tables: RangeSet,
    rejected: usize,
    /// Every instruction decoded (definite and accepted code).
    good: HashMap<u32, Inst>,
    /// Entries accepted only as speculative seeds.
    speculative: BTreeSet<u32>,
    /// Locations of the code-range pointers that seeded this pass.
    code_ptrs: Vec<u32>,
}

struct Ctx<'a> {
    img: &'a dyn Image,
    thunk: Range<u32>,
    /// Speculative seeds never accepted.
    exclude: BTreeSet<u32>,
}

impl Ctx<'_> {
    fn is_code_ptr(&self, v: u32) -> bool {
        self.img.is_code(v) && !self.thunk.contains(&v)
    }

    /// Decodes everything reachable from `roots` (through calls as well as
    /// jumps), stopping at `known` instructions and `blocked` table bytes.
    /// In `trial` mode returns `false` at the first decode failure or table
    /// hit, or at an implausible instruction in the roots' own function
    /// bodies (callees are definite code, which is never filtered);
    /// otherwise such paths simply end.
    fn explore(
        &self,
        roots: impl IntoIterator<Item = u32>,
        known: &HashMap<u32, Inst>,
        blocked: &RangeSet,
        trial: bool,
        out: &mut Found,
    ) -> bool {
        // (address, reached without passing through a call). The roots' own
        // bodies are explored before any callee, so a callee decoded first
        // never hides own-body code from the implausible-instruction check.
        let mut work: Vec<(u32, bool)> = roots.into_iter().map(|r| (r, true)).collect();
        let mut callees: Vec<(u32, bool)> = Vec::new();
        while let Some((mut a, own)) = work.pop().or_else(|| callees.pop()) {
            loop {
                if known.contains_key(&a) || out.insts.contains_key(&a) {
                    break;
                }
                let i = match decode(self.img, a) {
                    Some(i) if trial && own && implausible(&i) => return false,
                    Some(i) if !blocked.overlaps(a, i.len() as u32) => i,
                    _ if trial => return false,
                    _ => break,
                };
                if let Some(v) = imm32_operand(&i).filter(|&v| self.is_code_ptr(v)) {
                    out.imms.insert(v);
                }
                let flow = classify(self.img, &i);
                let falls = matches!(flow, Flow::Next | Flow::Call(_) | Flow::Cond(_));
                out.insts.insert(
                    a,
                    Inst {
                        len: (next_ip(self.img, &i) - a) as u8,
                        falls,
                    },
                );
                match flow {
                    Flow::Next => {}
                    Flow::Call(t) => {
                        out.calls.insert(t);
                        if own {
                            callees.push((t, false));
                        } else {
                            work.push((t, false));
                        }
                    }
                    Flow::Cond(t) => work.push((t, own)),
                    Flow::Jump(t) => {
                        work.push((t, own));
                        break;
                    }
                    Flow::Switch(t) => {
                        work.extend(t.targets.iter().map(|&x| (x, own)));
                        out.tables.extend(t.ranges);
                        break;
                    }
                    Flow::Indirect | Flow::Ret(_) | Flow::Halt => break,
                }
                a = next_ip(self.img, &i);
            }
        }
        true
    }

    /// Every aligned code pointer in the image: those in data ranges, and
    /// those in code ranges by location (see [`Pointers`]).
    fn pointers(&self) -> Pointers {
        let mut p = Pointers::default();
        for (ranges, in_code) in [
            (self.img.data_ranges(), false),
            (self.img.code_ranges(), true),
        ] {
            for r in ranges {
                let start = r.start.next_multiple_of(4);
                if start >= r.end {
                    continue;
                }
                let Some(bytes) = self.img.read(start, (r.end - start) as usize) else {
                    continue;
                };
                let words = bytes.as_chunks::<4>().0;
                let ptr = |k: usize| {
                    let v = u32::from_le_bytes(*words.get(k)?);
                    self.is_code_ptr(v).then_some(v)
                };
                for k in 0..words.len() {
                    let Some(v) = ptr(k) else { continue };
                    if in_code {
                        p.code.insert(start + 4 * k as u32, v);
                    } else if k
                        .checked_sub(1)
                        .and_then(ptr)
                        .or_else(|| ptr(k + 1))
                        .is_some()
                    {
                        p.runs.insert(v);
                    } else {
                        p.lone.insert(v);
                    }
                }
            }
        }
        p
    }

    /// Phase 1: the final set of function entries, jump-table ranges and
    /// rejected-seed count. Tables found by one pass are blocked from the
    /// start of the next, until a pass finds no new table; the final pass
    /// thus checks every seed against the same table set, whatever the
    /// order in which seeds were tried.
    fn entries(&self, definite: &BTreeSet<u32>) -> (BTreeSet<u32>, RangeSet, usize) {
        let ptrs = self.pointers();
        let mut blocked = RangeSet::default();
        loop {
            let (entries, tables, rejected) = self.closure(definite, &ptrs, &blocked);
            if tables == blocked {
                return (entries, tables, rejected);
            }
            blocked = tables;
        }
    }

    /// One phase-1 pass with `blocked` table bytes never decoded.
    ///
    /// Runs [`Ctx::pass`] until no accepted speculative seed splits the
    /// pass's final code (see [`splits`]) and no code-range pointer that
    /// seeded the pass lies in that code or its tables; each such seed is
    /// vetoed, and each such pointer location dropped, for the following
    /// passes (R65). Both sets only grow, so this terminates, and each
    /// pass's result does not depend on seed order, so neither does the
    /// fixed point.
    fn closure(
        &self,
        definite: &BTreeSet<u32>,
        ptrs: &Pointers,
        blocked: &RangeSet,
    ) -> (BTreeSet<u32>, RangeSet, usize) {
        let mut vetoed = BTreeSet::new();
        let mut covered = BTreeSet::new();
        loop {
            let r = self.pass(definite, ptrs, blocked, &vetoed, &covered);
            let fresh: Vec<u32> = r
                .speculative
                .iter()
                .copied()
                .filter(|&s| splits(&r.good, s))
                .collect();
            let hidden: Vec<u32> = r
                .code_ptrs
                .iter()
                .copied()
                .filter(|&l| covers(&r.good, l, 4) || r.tables.overlaps(l, 4))
                .collect();
            if fresh.is_empty() && hidden.is_empty() {
                return (r.entries, r.tables, r.rejected);
            }
            vetoed.extend(fresh);
            covered.extend(hidden);
        }
    }

    /// One exploration pass: definite code, then speculative seeds (minus
    /// `vetoed`) in address order. The seeds are the targets of every code
    /// pointer in data, of every code-range pointer whose location is not
    /// in `covered`, definite code or its tables, and of every
    /// code-pointing immediate in definite or accepted code.
    ///
    /// A speculative seed is accepted only at a function-boundary position
    /// (see [`Ctx::boundary`]), if it does not split definite code (see
    /// [`splits`]), and if its trial decode is clean. A seed named only by
    /// lone pointers (not in a run in data, nor an immediate) at a
    /// [`Boundary::Jump`] position also needs a frame prologue (see
    /// [`Ctx::frame_prologue`]); if it fails only that, it is retried when
    /// an immediate in code accepted later names it (R65). Every test
    /// depends only on the bytes, the definite code, the blocked tables and
    /// the seed's sources, so the accepted set does not depend on the order
    /// seeds are tried.
    fn pass(
        &self,
        definite: &BTreeSet<u32>,
        ptrs: &Pointers,
        blocked: &RangeSet,
        vetoed: &BTreeSet<u32>,
        covered: &BTreeSet<u32>,
    ) -> Pass {
        let mut found = Found::default();
        self.explore(
            definite.iter().copied(),
            &HashMap::new(),
            blocked,
            false,
            &mut found,
        );
        let mut called = found.calls;
        let mut entries: BTreeSet<u32> = definite.iter().chain(&called).copied().collect();
        let definite_insts = found.insts;
        let mut good = definite_insts.clone();
        let mut tables = blocked.clone();
        for r in found.tables {
            tables.insert(r);
        }
        // Seeds with evidence beyond a lone pointer: vtable runs and
        // immediates. Any other seed also needs a strict boundary.
        let mut strong: BTreeSet<u32> = ptrs.runs.iter().chain(&found.imms).copied().collect();
        let mut pending = strong.clone();
        pending.extend(&ptrs.lone);
        let code_ptrs: Vec<u32> = ptrs
            .code
            .keys()
            .copied()
            .filter(|&l| {
                !covered.contains(&l) && !covers(&definite_insts, l, 4) && !tables.overlaps(l, 4)
            })
            .collect();
        pending.extend(code_ptrs.iter().map(|l| ptrs.code[l]));
        let mut rejected = BTreeSet::new();
        // Lone seeds that failed only the strict boundary: retried if an
        // immediate in accepted code names them later in the pass.
        let mut weak = BTreeSet::new();
        let mut speculative = BTreeSet::new();
        while let Some(s) = pending.pop_first() {
            if entries.contains(&s) || rejected.contains(&s) {
                continue;
            }
            let boundary = self.boundary(s);
            if self.exclude.contains(&s)
                || vetoed.contains(&s)
                || tables.overlaps(s, 1)
                || splits(&definite_insts, s)
                || boundary.is_none()
            {
                rejected.insert(s);
                continue;
            }
            if boundary == Some(Boundary::Jump) && !strong.contains(&s) && !self.frame_prologue(s) {
                weak.insert(s);
                continue;
            }
            if good.contains_key(&s) {
                entries.insert(s);
                speculative.insert(s);
                continue;
            }
            let mut t = Found::default();
            if !self.explore([s], &good, &tables, true, &mut t) {
                rejected.insert(s);
                continue;
            }
            entries.insert(s);
            speculative.insert(s);
            entries.extend(&t.calls);
            called.extend(t.calls);
            good.extend(t.insts);
            for r in t.tables {
                tables.insert(r);
            }
            strong.extend(&t.imms);
            pending.extend(t.imms);
        }
        let rejected = rejected.len()
            + weak
                .iter()
                .filter(|s| !entries.contains(s) && !rejected.contains(s))
                .count();
        // A seed accepted speculatively but also a direct call target of
        // accepted code is definite.
        speculative.retain(|s| !called.contains(s));
        Pass {
            entries,
            tables,
            rejected,
            good,
            speculative,
            code_ptrs,
        }
    }

    /// Whether `s` is at a function-boundary position, and how strong the
    /// evidence is: [`Boundary::Strict`] when the previous byte is 0xCC/0x90
    /// padding, `s` starts a code range, or a ret ends exactly at `s`;
    /// [`Boundary::Jump`] when only a jmp, ud2 or hlt does. The ending
    /// instruction is the last one of a preceding function, found by
    /// decoding backwards so it need not have been discovered.
    fn boundary(&self, s: u32) -> Option<Boundary> {
        let Some(prev) = s.checked_sub(1) else {
            return Some(Boundary::Strict);
        };
        if !self.img.is_code(prev)
            || self
                .img
                .read(prev, 1)
                .is_some_and(|b| matches!(b[0], 0xCC | 0x90))
        {
            return Some(Boundary::Strict);
        }
        let mut jump = false;
        for i in ending_at(self.img, s) {
            match i.code() {
                Code::Retnd | Code::Retnd_imm16 => return Some(Boundary::Strict),
                Code::Jmp_rel8_32 | Code::Jmp_rel32_32 | Code::Jmp_rm32 | Code::Ud2 | Code::Hlt => {
                    jump = true
                }
                _ => {}
            }
        }
        jump.then_some(Boundary::Jump)
    }

    /// `s` starts with `push ebp; mov ebp, esp` (55 8B EC).
    fn frame_prologue(&self, s: u32) -> bool {
        self.img.read(s, 3) == Some(&[0x55, 0x8B, 0xEC][..])
    }

    /// Phase 2: the CFG of the function at `s`.
    fn function(
        &self,
        s: u32,
        entries: &BTreeSet<u32>,
        tables: &RangeSet,
        bad: &mut BTreeSet<u32>,
    ) -> Function {
        let other_entry = |a: u32| a != s && entries.contains(&a);
        let mut insts: HashMap<u32, Instruction> = HashMap::new();
        let mut ends: HashMap<u32, Terminator> = HashMap::new();
        let mut leaders = BTreeSet::from([s]);
        let mut work = vec![s];
        while let Some(start) = work.pop() {
            let mut a = start;
            loop {
                if insts.contains_key(&a) {
                    leaders.insert(a);
                    break;
                }
                let first = a == start;
                // Falling into table bytes ends the path silently (e.g. after
                // a non-returning call); jumping into them is an error.
                if tables.overlaps(a, 1) {
                    if first {
                        bad.insert(a);
                    }
                    break;
                }
                let Some(i) = decode(self.img, a) else {
                    bad.insert(a);
                    break;
                };
                if tables.overlaps(a, i.len() as u32) {
                    break;
                }
                insts.insert(a, i);
                let next = next_ip(self.img, &i);
                let mut leader = |t: u32| {
                    if leaders.insert(t) {
                        work.push(t);
                    }
                };
                let term = match classify(self.img, &i) {
                    Flow::Next | Flow::Call(_) => None,
                    Flow::Jump(t) if other_entry(t) => Some(Terminator::TailCall(t)),
                    Flow::Jump(t) => {
                        leader(t);
                        Some(Terminator::Jump(t))
                    }
                    Flow::Cond(t) => {
                        leader(t);
                        leader(next);
                        Some(Terminator::Branch {
                            taken: t,
                            not_taken: next,
                        })
                    }
                    Flow::Switch(t) => {
                        for &x in &t.targets {
                            leader(x);
                        }
                        Some(Terminator::Switch {
                            table: t.table,
                            targets: t.targets,
                        })
                    }
                    Flow::Indirect => Some(Terminator::IndirectJump),
                    Flow::Ret(pop) => Some(Terminator::Ret { pop }),
                    Flow::Halt => Some(Terminator::Halt),
                };
                if let Some(t) = term {
                    ends.insert(a, t);
                    break;
                }
                if other_entry(next) {
                    break;
                }
                a = next;
            }
        }

        let mut blocks = BTreeMap::new();
        for &l in &leaders {
            let mut b = Block {
                start: l,
                insts: Vec::new(),
                term: Terminator::Halt,
            };
            let mut a = l;
            while let Some(i) = insts.get(&a) {
                b.insts.push(*i);
                if let Some(t) = ends.get(&a) {
                    b.term = t.clone();
                    break;
                }
                let n = next_ip(self.img, i);
                if other_entry(n) {
                    b.term = Terminator::TailCall(n);
                    break;
                }
                if leaders.contains(&n) {
                    b.term = Terminator::Fallthrough(n);
                    break;
                }
                a = n;
            }
            blocks.insert(l, b);
        }
        Function { start: s, blocks }
    }
}

/// Finds every function and basic block reachable from the image entry,
/// `extra_entries`, `hints`, and accepted speculative seeds.
pub fn discover(img: &dyn Image, extra_entries: &[u32], hints: &[u32]) -> Program {
    discover_excluding(img, extra_entries, hints, &[])
}

/// [`discover`] with the speculative seeds in `exclude` always rejected
/// (counted in [`Program::rejected_seeds`] when tried); definite entries
/// (image entry, extra entries, hints, direct call targets) are kept.
pub fn discover_excluding(
    img: &dyn Image,
    extra_entries: &[u32],
    hints: &[u32],
    exclude: &[u32],
) -> Program {
    let cx = Ctx {
        img,
        thunk: img.kernel_thunk(),
        exclude: exclude.iter().copied().collect(),
    };
    let definite: BTreeSet<u32> = std::iter::once(img.entry())
        .chain(extra_entries.iter().copied())
        .chain(hints.iter().copied())
        .collect();
    let (entries, tables, rejected_seeds) = cx.entries(&definite);
    let mut bad = BTreeSet::new();
    let functions = entries
        .iter()
        .map(|&s| (s, cx.function(s, &entries, &tables, &mut bad)))
        .collect();
    Program {
        functions,
        bad_decodes: bad.into_iter().collect(),
        rejected_seeds,
    }
}

/// The CFG of a self-contained code snippet at `va` (difftest cases): plain
/// recursive descent over exactly `code`, with no seed heuristics. Any edge
/// or fall-through to `va + code.len()` ends the snippet
/// (`Terminator::Exit`; a `Branch` or `Switch` to it targets an empty `Exit`
/// block there). An edge outside `[va, va + len]`, or an undecodable or
/// truncated instruction, ends its block with `Halt`. Calls do not end
/// blocks. Jump tables inside the snippet are recognised as in [`discover`]
/// (R29); their bytes are never decoded, and a switch with a target outside
/// the snippet stays an `IndirectJump`.
pub fn discover_snippet(code: &[u8], va: u32) -> Function {
    let img = crate::image::TestImage {
        code: vec![(va, code.to_vec())],
        data: vec![],
        entry: va,
    };
    // Tables found by one pass are blocked from the start of the next, until
    // a pass finds no new table.
    let mut blocked = RangeSet::default();
    loop {
        let (f, tables) = snippet_pass(&img, code.len() as u32, va, &blocked);
        if tables == blocked {
            return f;
        }
        blocked = tables;
    }
}

/// One [`discover_snippet`] pass with `blocked` table bytes never decoded;
/// also returns `blocked` plus the tables found.
fn snippet_pass(
    img: &crate::image::TestImage,
    len: u32,
    va: u32,
    blocked: &RangeSet,
) -> (Function, RangeSet) {
    let end = va.wrapping_add(len);
    let in_range = |t: u32| (va..=end).contains(&t);
    let mut tables = blocked.clone();
    let mut insts: HashMap<u32, Instruction> = HashMap::new();
    let mut ends: HashMap<u32, Terminator> = HashMap::new();
    let mut leaders = BTreeSet::from([va]);
    let mut work = vec![va];
    while let Some(start) = work.pop() {
        let mut a = start;
        while a != end {
            if insts.contains_key(&a) {
                // Reached already-decoded code: it starts a block.
                leaders.insert(a);
                break;
            }
            let Some(i) = decode(img, a) else { break };
            if blocked.overlaps(a, i.len() as u32) {
                break;
            }
            insts.insert(a, i);
            let next = next_ip(img, &i);
            let mut leader = |t: u32| {
                if leaders.insert(t) {
                    work.push(t);
                }
            };
            let term = match classify(img, &i) {
                Flow::Next | Flow::Call(_) if next == end => Some(Terminator::Exit),
                Flow::Next | Flow::Call(_) => None,
                Flow::Jump(t) if t == end => Some(Terminator::Exit),
                Flow::Jump(t) if in_range(t) => {
                    leader(t);
                    Some(Terminator::Jump(t))
                }
                Flow::Cond(t) if in_range(t) && in_range(next) => {
                    leader(t);
                    leader(next);
                    Some(Terminator::Branch {
                        taken: t,
                        not_taken: next,
                    })
                }
                Flow::Jump(_) | Flow::Cond(_) | Flow::Halt => Some(Terminator::Halt),
                Flow::Switch(t) if t.targets.iter().all(|&x| in_range(x)) => {
                    for &x in &t.targets {
                        leader(x);
                    }
                    for r in t.ranges {
                        tables.insert(r);
                    }
                    Some(Terminator::Switch {
                        table: t.table,
                        targets: t.targets,
                    })
                }
                Flow::Switch(_) | Flow::Indirect => Some(Terminator::IndirectJump),
                Flow::Ret(pop) => Some(Terminator::Ret { pop }),
            };
            if let Some(t) = term {
                ends.insert(a, t);
                break;
            }
            a = next;
        }
    }

    let mut blocks = BTreeMap::new();
    for &l in &leaders {
        let mut b = Block {
            start: l,
            insts: Vec::new(),
            term: if l == end {
                Terminator::Exit
            } else {
                Terminator::Halt
            },
        };
        let mut a = l;
        while let Some(i) = insts.get(&a) {
            b.insts.push(*i);
            if let Some(t) = ends.get(&a) {
                b.term = t.clone();
                break;
            }
            let n = next_ip(img, i);
            if leaders.contains(&n) {
                b.term = Terminator::Fallthrough(n);
                break;
            }
            a = n;
        }
        blocks.insert(l, b);
    }
    (Function { start: va, blocks }, tables)
}
