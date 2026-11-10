//! Whole-program static semantic checks (R57), listed in `report.json`.
//!
//! Each check names addresses where the lifted program may be wrong in a way
//! no snippet difftest sees. A hit is either a bug to fix or a known benign
//! case, allowlisted in the profile (`[[allow]]`, see
//! [`crate::profile::Allow`]) with a reason:
//!
//! * [`ENTRY_FLAG_LIVEIN`]: functions with a status flag live on entry (the
//!   ABI passes none, so such a function reads a flag its caller did not
//!   define, or is entered by a fall-through split). Address: the function.
//! * [`CALLS_FLAGS_LIVE_AFTER`]: `call`s after which a status flag is live,
//!   whose callee is not `flags_live_out` in the profile (indirect and kernel
//!   calls included). Address: the call.
//! * [`FALLTHROUGH_SPLITS`]: a function's fall-through edge (not a `jmp`)
//!   that lands on another function's entry, where that entry has no other
//!   direct reference (`call`, `jmp`, `jcc`). Address: the entry.
//! * [`INT3_AFTER_INT2D`]: an `int3` that ends its path right after an
//!   `int 2Dh` (R56 makes the pair one unit). Address: the int3.

use crate::discover::{Program, Terminator};
use crate::liveness::{Flags, analyze_with};
use iced_x86::{Code, FlowControl, Mnemonic, OpKind};
use std::collections::{BTreeMap, BTreeSet};

pub const ENTRY_FLAG_LIVEIN: &str = "entry_flag_livein";
pub const CALLS_FLAGS_LIVE_AFTER: &str = "calls_flags_live_after";
pub const FALLTHROUGH_SPLITS: &str = "fallthrough_splits";
pub const INT3_AFTER_INT2D: &str = "int3_terminated_after_int2d";

/// Every check, in report order.
pub const CHECKS: [&str; 4] = [
    CALLS_FLAGS_LIVE_AFTER,
    ENTRY_FLAG_LIVEIN,
    FALLTHROUGH_SPLITS,
    INT3_AFTER_INT2D,
];

/// The hits of every check (each list sorted, every check present).
/// `entry_live` is [`crate::liveness::entry_live_ins`] of `p`; `live_out(F)`
/// is the profile's `flags_live_out` for F.
pub fn run(
    p: &Program,
    entry_live: &BTreeMap<u32, Flags>,
    live_out: &dyn Fn(u32) -> bool,
) -> BTreeMap<&'static str, Vec<u32>> {
    let mut hits: BTreeMap<&'static str, BTreeSet<u32>> =
        CHECKS.iter().map(|&c| (c, BTreeSet::new())).collect();
    let get = |t: u32| entry_live.get(&t).copied();

    // Direct references (call/jmp/jcc targets) and fall-through tail calls.
    let mut refs: BTreeSet<u32> = BTreeSet::new();
    let mut falls_into: BTreeSet<u32> = BTreeSet::new();
    let mut int2d: BTreeSet<u32> = BTreeSet::new();
    for f in p.functions.values() {
        for b in f.blocks.values() {
            for i in &b.insts {
                if i.op0_kind() == OpKind::NearBranch32 {
                    refs.insert(i.near_branch32());
                }
                if i.code() == Code::Int_imm8 && i.immediate8() == 0x2D {
                    int2d.insert(i.ip32());
                }
            }
            if let Terminator::TailCall(t) = b.term {
                let jumped = b.insts.last().is_some_and(|i| {
                    matches!(
                        i.flow_control(),
                        FlowControl::UnconditionalBranch | FlowControl::ConditionalBranch
                    )
                });
                if !jumped {
                    falls_into.insert(t);
                }
            }
        }
    }
    hits.get_mut(FALLTHROUGH_SPLITS)
        .unwrap()
        .extend(falls_into.difference(&refs));

    for f in p.functions.values() {
        if entry_live
            .get(&f.start)
            .is_some_and(|l| l.intersects(Flags::ALL_STATUS))
        {
            hits.get_mut(ENTRY_FLAG_LIVEIN).unwrap().insert(f.start);
        }
        let live = analyze_with(f, live_out(f.start), &get);
        for b in f.blocks.values() {
            for i in &b.insts {
                if matches!(
                    i.flow_control(),
                    FlowControl::Call | FlowControl::IndirectCall
                ) && live.live_after(i.ip32()).intersects(Flags::ALL_STATUS)
                    && !(i.code() == Code::Call_rel32_32 && live_out(i.near_branch32()))
                {
                    hits.get_mut(CALLS_FLAGS_LIVE_AFTER)
                        .unwrap()
                        .insert(i.ip32());
                }
            }
            if b.term == Terminator::Halt
                && let Some(i) = b.insts.last()
                && i.mnemonic() == Mnemonic::Int3
                && int2d.contains(&i.ip32().wrapping_sub(2))
            {
                hits.get_mut(INT3_AFTER_INT2D).unwrap().insert(i.ip32());
            }
        }
    }
    hits.into_iter()
        .map(|(k, v)| (k, v.into_iter().collect()))
        .collect()
}
