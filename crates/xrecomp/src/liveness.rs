//! Per-function x86 flag liveness: a backward dataflow over the block CFG.
//!
//! The lifter emits C for an instruction's flag outputs only when the flag is
//! live after the instruction, so a flag wrongly reported dead is silent
//! miscompilation. Every approximation here therefore errs towards "live".
//!
//! Rulings baked in:
//! * DF is always live at `Ret`/`IndirectJump`/`Exit` and at every `call`
//!   (the ABI requires DF=0 there); `live_out_at_exit` controls only the six
//!   status flags there.
//! * `TailCall(T)` continues in T, so what is live there is T's entry
//!   live-in (R55), from the program-wide fixed point [`entry_live_ins`];
//!   a target with no known live-in has every flag live.
//! * A `call` reads DF and kills all six status flags (the callee defines
//!   them; a callee whose flags are outputs is `flags_live_out` in the
//!   profile, so its own exits keep them).
//! * `Halt` has nothing live after it.
//! * Anything iced reports in `rflags_modified()` (written, cleared, set,
//!   undefined) is a definition.
//! * `rcl`/`rcr` always read CF, whatever iced reports (R26).

use crate::discover::{Function, Program, Terminator};
use iced_x86::{FlowControl, Instruction, OpKind, RflagsBits};
use std::collections::{BTreeMap, BTreeSet, HashMap};
use std::ops::{BitAnd, BitOr, BitOrAssign, Not};

/// A set of x86 flags (CF PF AF ZF SF OF DF).
#[derive(Clone, Copy, PartialEq, Eq, Hash, Default)]
pub struct Flags(u8);

impl Flags {
    pub const NONE: Flags = Flags(0);
    pub const CF: Flags = Flags(1);
    pub const PF: Flags = Flags(1 << 1);
    pub const AF: Flags = Flags(1 << 2);
    pub const ZF: Flags = Flags(1 << 3);
    pub const SF: Flags = Flags(1 << 4);
    pub const OF: Flags = Flags(1 << 5);
    pub const DF: Flags = Flags(1 << 6);
    /// CF PF AF ZF SF OF.
    pub const ALL_STATUS: Flags = Flags(0b0011_1111);
    /// The six status flags plus DF.
    pub const ALL: Flags = Flags(0b0111_1111);

    pub fn is_empty(self) -> bool {
        self.0 == 0
    }

    /// True if every flag in `other` is in `self`.
    pub fn contains(self, other: Flags) -> bool {
        self.0 & other.0 == other.0
    }

    /// True if any flag in `other` is in `self`.
    pub fn intersects(self, other: Flags) -> bool {
        self.0 & other.0 != 0
    }
}

impl BitOr for Flags {
    type Output = Flags;
    fn bitor(self, r: Flags) -> Flags {
        Flags(self.0 | r.0)
    }
}
impl BitOrAssign for Flags {
    fn bitor_assign(&mut self, r: Flags) {
        self.0 |= r.0;
    }
}
impl BitAnd for Flags {
    type Output = Flags;
    fn bitand(self, r: Flags) -> Flags {
        Flags(self.0 & r.0)
    }
}
/// Complement within `ALL`.
impl Not for Flags {
    type Output = Flags;
    fn not(self) -> Flags {
        Flags(!self.0 & Flags::ALL.0)
    }
}

impl std::fmt::Debug for Flags {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        let names = [
            (Flags::CF, "CF"),
            (Flags::PF, "PF"),
            (Flags::AF, "AF"),
            (Flags::ZF, "ZF"),
            (Flags::SF, "SF"),
            (Flags::OF, "OF"),
            (Flags::DF, "DF"),
        ];
        let set: Vec<&str> = names
            .iter()
            .filter(|(m, _)| self.contains(*m))
            .map(|(_, n)| *n)
            .collect();
        write!(f, "Flags({})", set.join("|"))
    }
}

fn from_iced(bits: u32) -> Flags {
    let map = [
        (RflagsBits::CF, Flags::CF),
        (RflagsBits::PF, Flags::PF),
        (RflagsBits::AF, Flags::AF),
        (RflagsBits::ZF, Flags::ZF),
        (RflagsBits::SF, Flags::SF),
        (RflagsBits::OF, Flags::OF),
        (RflagsBits::DF, Flags::DF),
    ];
    map.iter()
        .filter(|(b, _)| bits & b != 0)
        .fold(Flags::NONE, |a, (_, f)| a | *f)
}

/// (uses, defs) of one instruction.
fn use_def(i: &Instruction) -> (Flags, Flags) {
    if matches!(
        i.flow_control(),
        FlowControl::Call | FlowControl::IndirectCall
    ) {
        return (Flags::DF, Flags::ALL_STATUS);
    }
    let mut uses = from_iced(i.rflags_read());
    // rcl/rcr always read CF (R26): iced reports no use for an 8/16-bit
    // count that rotates by 0, but the lifter still sets OF from CF there.
    if matches!(
        i.mnemonic(),
        iced_x86::Mnemonic::Rcl | iced_x86::Mnemonic::Rcr
    ) {
        uses |= Flags::CF;
    }
    if is_may_def(i) {
        return (uses, Flags::NONE);
    }
    (uses, from_iced(i.rflags_modified()))
}

/// Instructions whose flag writes depend on a runtime count: with a zero
/// count they leave the flags unchanged, so they must not kill incoming flags
/// (they only add to what is live via their reads).
fn is_may_def(i: &Instruction) -> bool {
    use iced_x86::Mnemonic::*;
    // Index of the count operand, if this is a shift/rotate.
    let count_op = match i.mnemonic() {
        Shl | Sal | Shr | Sar | Rol | Ror | Rcl | Rcr => 1,
        Shld | Shrd => 2,
        // ECX may be zero under any rep prefix.
        Cmpsb | Cmpsw | Cmpsd | Scasb | Scasw | Scasd => {
            return i.has_rep_prefix() || i.has_repe_prefix() || i.has_repne_prefix();
        }
        _ => return false,
    };
    match i.op_kind(count_op) {
        OpKind::Immediate8 => i.immediate8() & 31 == 0,
        // `cl`: unknown at lift time.
        _ => true,
    }
}

/// Result of [`analyze`]: the flags live immediately after each instruction.
pub struct Liveness {
    after: BTreeMap<u32, Flags>,
    entry: Flags,
}

impl Liveness {
    /// Flags live on entry to the analyzed function.
    pub fn live_in(&self) -> Flags {
        self.entry
    }

    /// Flags live immediately after the instruction at `inst_addr`.
    ///
    /// Panics if `inst_addr` is not an instruction of the analyzed function
    /// (a programmer error in the caller).
    pub fn live_after(&self, inst_addr: u32) -> Flags {
        *self.after.get(&inst_addr).unwrap_or_else(|| {
            panic!("live_after: {inst_addr:#x} is not an instruction of the analyzed function")
        })
    }
}

fn successors(t: &Terminator) -> Vec<u32> {
    match t {
        Terminator::Fallthrough(x) | Terminator::Jump(x) => vec![*x],
        Terminator::Branch { taken, not_taken } => vec![*taken, *not_taken],
        Terminator::Switch { targets, .. } => targets
            .iter()
            .copied()
            .collect::<BTreeSet<_>>()
            .into_iter()
            .collect(),
        Terminator::Ret { .. }
        | Terminator::TailCall(_)
        | Terminator::IndirectJump
        | Terminator::Halt
        | Terminator::Exit => vec![],
    }
}

/// [`analyze_with`] knowing no function's entry live-in: every flag is
/// live at a `TailCall`.
pub fn analyze(f: &Function, live_out_at_exit: bool) -> Liveness {
    analyze_with(f, live_out_at_exit, &|_| None)
}

/// Backward liveness fixed point over `f`. With `live_out_at_exit` the six
/// status flags are live at function exits; DF always is (see module docs).
/// `entry_live(T)` is what is live on entry to the function at `T` (`None`:
/// unknown, so every flag is live at `TailCall(T)`).
pub fn analyze_with(
    f: &Function,
    live_out_at_exit: bool,
    entry_live: &dyn Fn(u32) -> Option<Flags>,
) -> Liveness {
    let exit_live = if live_out_at_exit {
        Flags::ALL
    } else {
        Flags::DF
    };
    let term_live = |t: &Terminator| match t {
        Terminator::TailCall(t) => entry_live(*t).unwrap_or(Flags::ALL),
        Terminator::Ret { .. } | Terminator::IndirectJump | Terminator::Exit => exit_live,
        Terminator::Halt => Flags::NONE,
        Terminator::Fallthrough(_)
        | Terminator::Jump(_)
        | Terminator::Branch { .. }
        | Terminator::Switch { .. } => Flags::NONE,
    };

    // Transfer a block backwards from `out`, returning live-in and
    // (when `rec` is set) recording live-after for every instruction.
    let run = |start: u32, out: Flags, rec: Option<&mut BTreeMap<u32, Flags>>| -> Flags {
        let b = &f.blocks[&start];
        let mut live = out;
        let mut rec = rec;
        for i in b.insts.iter().rev() {
            if let Some(r) = rec.as_deref_mut() {
                r.insert(i.ip() as u32, live);
            }
            let (uses, defs) = use_def(i);
            live = (live & !defs) | uses;
        }
        live
    };

    let block_out = |start: u32, live_in: &BTreeMap<u32, Flags>| -> Flags {
        let t = &f.blocks[&start].term;
        let mut out = term_live(t);
        for s in successors(t) {
            // A successor outside the function would be a discovery bug;
            // be conservative rather than lose a flag.
            out |= live_in.get(&s).copied().unwrap_or(Flags::ALL);
        }
        out
    };

    let mut live_in: BTreeMap<u32, Flags> = f.blocks.keys().map(|&k| (k, Flags::NONE)).collect();
    loop {
        let mut changed = false;
        for &start in f.blocks.keys().rev() {
            let new = run(start, block_out(start, &live_in), None);
            if new != live_in[&start] {
                live_in.insert(start, new);
                changed = true;
            }
        }
        if !changed {
            break;
        }
    }

    let mut after = BTreeMap::new();
    for &start in f.blocks.keys() {
        run(start, block_out(start, &live_in), Some(&mut after));
    }
    let entry = live_in.get(&f.start).copied().unwrap_or(Flags::ALL);
    Liveness { after, entry }
}

/// The flags live on entry to every function of `p`: the least fixed point
/// of [`analyze_with`] over the tail-call graph (a function's live-in feeds
/// the `TailCall`s to it). `live_out(F)` says whether F's status flags are
/// live at its exits (the profile's `flags_live_out`).
pub fn entry_live_ins(p: &Program, live_out: &dyn Fn(u32) -> bool) -> BTreeMap<u32, Flags> {
    let mut tail_callers: HashMap<u32, BTreeSet<u32>> = HashMap::new();
    for f in p.functions.values() {
        for b in f.blocks.values() {
            if let Terminator::TailCall(t) = b.term {
                tail_callers.entry(t).or_default().insert(f.start);
            }
        }
    }
    let mut live: BTreeMap<u32, Flags> = p.functions.keys().map(|&k| (k, Flags::NONE)).collect();
    let mut work: BTreeSet<u32> = p.functions.keys().copied().collect();
    while let Some(s) = work.pop_first() {
        let l = {
            let get = |t: u32| live.get(&t).copied();
            analyze_with(&p.functions[&s], live_out(s), &get).live_in()
        };
        if l != live[&s] {
            live.insert(s, l);
            if let Some(c) = tail_callers.get(&s) {
                work.extend(c);
            }
        }
    }
    live
}
