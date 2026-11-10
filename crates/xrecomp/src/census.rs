//! Instruction census: how often each mnemonic occurs in discovered code.

use crate::discover::Program;
use std::collections::{BTreeMap, HashMap};

/// Mnemonic (iced `Mnemonic` Debug name) → instruction count over every
/// block of every function.
pub fn census(p: &Program) -> BTreeMap<String, u64> {
    let mut counts = HashMap::new();
    for i in p
        .functions
        .values()
        .flat_map(|f| f.blocks.values())
        .flat_map(|b| &b.insts)
    {
        *counts.entry(i.mnemonic()).or_insert(0u64) += 1;
    }
    counts
        .into_iter()
        .map(|(m, n)| (format!("{m:?}"), n))
        .collect()
}
