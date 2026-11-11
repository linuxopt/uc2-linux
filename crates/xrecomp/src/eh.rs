//! MSVC x86 C++ exception handling: the code the exception tables name.
//!
//! A function with C++ exception frames registers a handler thunk
//! `mov eax, FuncInfo; jmp __CxxFrameHandler`. Its FuncInfo (magic
//! 0x19930520..=0x19930522) lists unwind actions (destructor funclets) and
//! try blocks with catch blocks. The CRT calls those through function
//! pointers, so discovery never sees them; a catch block returns the
//! address its parent function continues at (`mov eax, cont; ret`), which
//! the CRT jumps to. All three become function entries here, and the
//! continuations are written to the game library for the runtime's
//! non-local jump (see `uc2_land_push` in `guest.h`).
//!
//! SEH `__try` frames (VC7) are built by a helper, `__SEH_prolog`
//! (`push _except_handler3; mov eax, fs:[0]; ...`), that the function calls
//! as `push scopetable; call __SEH_prolog`. Scope table entries are
//! `{prev level, filter, handler}`: filters and `__finally` blocks (filter 0)
//! are called, `__except` blocks are jumped to, like continuations.

use crate::discover::{Function, Program, Terminator};
use crate::image::Image;
use iced_x86::{Code, MemorySize, OpKind, Register};
use std::collections::{BTreeMap, BTreeSet};

/// FuncInfo magic numbers (MSVC 6 to 7.1).
const MAGIC: std::ops::RangeInclusive<u32> = 0x1993_0520..=0x1993_0522;
/// Table sizes beyond these are not a FuncInfo.
const MAX_STATES: u32 = 4096;
const MAX_TRY_BLOCKS: u32 = 1024;
const MAX_CATCHES: u32 = 64;

/// The code named by the program's exception tables.
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct Funclets {
    /// Catch blocks (HandlerType::addressOfHandler).
    pub catches: BTreeSet<u32>,
    /// Unwind actions (UnwindMapEntry::action), SEH filters, `__finally`
    /// blocks and SEH frame handlers (`_except_handler3`): called code.
    pub unwinds: BTreeSet<u32>,
    /// SEH `__except` blocks: entered by a jump, like continuations.
    pub excepts: BTreeSet<u32>,
}

/// What the lifter needs to know about exception handling.
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct EhInfo {
    /// Addresses entered by a non-local jump: catch-block continuations and
    /// `__except` blocks (written to `uc2_eh_continuations`).
    pub continuations: BTreeSet<u32>,
    /// Functions that get a landing: they install an exception frame
    /// themselves or through an SEH prolog helper.
    pub landings: BTreeSet<u32>,
}

fn u32_at(img: &dyn Image, va: u32) -> Option<u32> {
    img.read(va, 4).map(|b| u32::from_le_bytes([b[0], b[1], b[2], b[3]]))
}

/// The FuncInfo of a frame-handler thunk starting function `f`, if it is one.
fn thunk_funcinfo(img: &dyn Image, f: &Function) -> Option<u32> {
    let b = f.blocks.get(&f.start)?;
    let [mov, jmp] = b.insts.as_slice() else {
        return None;
    };
    if mov.code() != Code::Mov_r32_imm32 || mov.op0_register() != Register::EAX {
        return None;
    }
    if !matches!(jmp.code(), Code::Jmp_rel32_32 | Code::Jmp_rel8_32) {
        return None;
    }
    let fi = mov.immediate32();
    MAGIC.contains(&u32_at(img, fi)?).then_some(fi)
}

/// Reads one FuncInfo's unwind actions and catch blocks into `out`.
fn read_funcinfo(img: &dyn Image, fi: u32, out: &mut Funclets) -> Option<()> {
    let max_state = u32_at(img, fi + 4)?;
    let unwind_map = u32_at(img, fi + 8)?;
    let n_try = u32_at(img, fi + 12)?;
    let try_map = u32_at(img, fi + 16)?;
    if max_state > MAX_STATES || n_try > MAX_TRY_BLOCKS {
        return None;
    }
    for s in 0..max_state {
        let action = u32_at(img, unwind_map + 8 * s + 4)?;
        if action != 0 && img.is_code(action) {
            out.unwinds.insert(action);
        }
    }
    for t in 0..n_try {
        let e = try_map + 20 * t;
        let n_catch = u32_at(img, e + 12)?;
        let handlers = u32_at(img, e + 16)?;
        if n_catch > MAX_CATCHES {
            return None;
        }
        for k in 0..n_catch {
            let addr = u32_at(img, handlers + 16 * k + 12)?;
            if img.is_code(addr) {
                out.catches.insert(addr);
            }
        }
    }
    Some(())
}

/// The frame handler an SEH prolog helper starting `f` installs
/// (`push handler; mov eax, fs:[0]`), if `f` is one.
fn seh_prolog_handler(img: &dyn Image, f: &Function) -> Option<u32> {
    let b = f.blocks.get(&f.start)?;
    let (push, load) = (b.insts.first()?, b.insts.get(1)?);
    if !matches!(push.code(), Code::Pushd_imm32) || !img.is_code(push.immediate32()) {
        return None;
    }
    let fs0 = load.op1_kind() == OpKind::Memory || load.code() == Code::Mov_EAX_moffs32;
    if !(fs0
        && load.mnemonic() == iced_x86::Mnemonic::Mov
        && load.op0_register() == Register::EAX
        && load.segment_prefix() == Register::FS
        && load.memory_base() == Register::None
        && load.memory_displacement32() == 0)
    {
        return None;
    }
    Some(push.immediate32())
}

/// The SEH prolog helpers of `p` (start address → the handler they install).
fn seh_prologs(img: &dyn Image, p: &Program) -> BTreeMap<u32, u32> {
    p.functions
        .values()
        .filter_map(|f| seh_prolog_handler(img, f).map(|h| (f.start, h)))
        .collect()
}

/// The scope table `f` passes to an SEH prolog helper
/// (`push scopetable; call helper`), if it calls one.
fn seh_scope_table(f: &Function, prologs: &BTreeMap<u32, u32>) -> Option<u32> {
    for b in f.blocks.values() {
        for w in b.insts.windows(2) {
            let (push, call) = (&w[0], &w[1]);
            if matches!(push.code(), Code::Pushd_imm32)
                && call.code() == Code::Call_rel32_32
                && prologs.contains_key(&call.near_branch32())
            {
                return Some(push.immediate32());
            }
        }
    }
    None
}

/// Reads an SEH scope table: entries `{prev level, filter, handler}` while
/// they look like one (prev is -1 or an earlier entry, handler is code).
fn read_scope_table(img: &dyn Image, t: u32, out: &mut Funclets) {
    for i in 0..MAX_CATCHES {
        let e = t + 12 * i;
        let (Some(prev), Some(filter), Some(handler)) = (u32_at(img, e), u32_at(img, e + 4), u32_at(img, e + 8))
        else {
            return;
        };
        if !(prev == u32::MAX || prev < i) || !img.is_code(handler) || (filter != 0 && !img.is_code(filter)) {
            return;
        }
        if filter == 0 {
            out.unwinds.insert(handler);  // __finally
        } else {
            out.unwinds.insert(filter);
            out.excepts.insert(handler);
        }
    }
}

/// The funclets of every frame-handler thunk and SEH scope table of `p`.
pub fn funclets(img: &dyn Image, p: &Program) -> Funclets {
    let mut out = Funclets::default();
    for f in p.functions.values() {
        if let Some(fi) = thunk_funcinfo(img, f) {
            let mut one = Funclets::default();
            if read_funcinfo(img, fi, &mut one).is_some() {
                out.catches.extend(one.catches);
                out.unwinds.extend(one.unwinds);
            }
        }
    }
    let prologs = seh_prologs(img, p);
    out.unwinds.extend(prologs.values());
    for f in p.functions.values() {
        if let Some(t) = seh_scope_table(f, &prologs) {
            read_scope_table(img, t, &mut out);
        }
    }
    out
}

/// The functions of `p` that get a landing.
pub fn landings(img: &dyn Image, p: &Program) -> BTreeSet<u32> {
    let prologs = seh_prologs(img, p);
    p.functions
        .values()
        .filter(|f| installs_frame(f) || seh_scope_table(f, &prologs).is_some())
        .map(|f| f.start)
        .collect()
}

/// The continuations the catch blocks of `p` return: `mov eax, imm32`
/// right before a `ret` of the catch block's function.
pub fn continuations(img: &dyn Image, p: &Program, catches: &BTreeSet<u32>) -> BTreeSet<u32> {
    let mut out = BTreeSet::new();
    for c in catches {
        let Some(f) = p.functions.get(c) else { continue };
        for b in f.blocks.values() {
            if !matches!(b.term, Terminator::Ret { .. }) {
                continue;
            }
            let n = b.insts.len();
            if n < 2 {
                continue;
            }
            let mov = &b.insts[n - 2];
            if mov.code() == Code::Mov_r32_imm32
                && mov.op0_register() == Register::EAX
                && img.is_code(mov.immediate32())
            {
                out.insert(mov.immediate32());
            }
        }
    }
    out
}

/// Whether `f` installs an exception frame (`mov fs:[0], esp`): such a
/// function gets a landing for continuations.
pub fn installs_frame(f: &Function) -> bool {
    f.blocks.values().flat_map(|b| &b.insts).any(|i| {
        i.code() == Code::Mov_rm32_r32
            && i.op0_kind() == OpKind::Memory
            && i.segment_prefix() == Register::FS
            && i.memory_base() == Register::None
            && i.memory_index() == Register::None
            && i.memory_displacement32() == 0
            && i.memory_size() == MemorySize::UInt32
            && i.op1_register() == Register::ESP
    })
}

/// Discovers `img` with the exception tables' code as extra entries: the
/// funclets, then the continuations their catch blocks return. Returns the
/// program and what the lifter needs.
pub fn discover_with_eh(
    img: &dyn Image,
    extra_entries: &[u32],
    hints: &[u32],
    exclude: &[u32],
) -> (Program, EhInfo) {
    let mut entries: Vec<u32> = extra_entries.to_vec();
    let mut p = crate::discover::discover_excluding(img, &entries, hints, exclude);
    // Funclets can name more funclets (a catch block with its own frame), so
    // repeat until nothing new turns up.
    for _ in 0..4 {
        let fl = funclets(img, &p);
        let mut conts = continuations(img, &p, &fl.catches);
        conts.extend(&fl.excepts);
        let new: Vec<u32> = fl
            .catches
            .iter()
            .chain(&fl.unwinds)
            .chain(&conts)
            .copied()
            .filter(|a| !p.functions.contains_key(a))
            .collect();
        if new.is_empty() {
            let landings = landings(img, &p);
            return (p, EhInfo { continuations: conts, landings });
        }
        entries.extend(new);
        p = crate::discover::discover_excluding(img, &entries, hints, exclude);
    }
    let fl = funclets(img, &p);
    let mut conts = continuations(img, &p, &fl.catches);
    conts.extend(&fl.excepts);
    let landings = landings(img, &p);
    (p, EhInfo { continuations: conts, landings })
}
