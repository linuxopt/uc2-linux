//! The whole-program semantic checks (R57) and their profile allowlist.

use std::collections::BTreeMap;
use xrecomp::checks::{
    CALLS_FLAGS_LIVE_AFTER, CHECKS, ENTRY_FLAG_LIVEIN, FALLTHROUGH_SPLITS, INT3_AFTER_INT2D, run,
};
use xrecomp::discover::{Program, discover};
use xrecomp::emit::emit;
use xrecomp::image::TestImage;
use xrecomp::lift::LiftCtx;
use xrecomp::liveness::entry_live_ins;
use xrecomp::profile::{Allow, FuncInfo, Profile};

const CODE: u32 = 0x10000;

fn program(code: Vec<u8>, hints: &[u32]) -> Program {
    let img = TestImage {
        code: vec![(CODE, code)],
        data: vec![],
        entry: CODE,
    };
    discover(&img, &[], hints)
}

fn hits(p: &Program, live_out: &[u32]) -> BTreeMap<&'static str, Vec<u32>> {
    let lo = |s: u32| live_out.contains(&s);
    let live = entry_live_ins(p, &lo);
    run(p, &live, &lo)
}

fn only(check: &'static str, addrs: Vec<u32>) -> BTreeMap<&'static str, Vec<u32>> {
    CHECKS
        .iter()
        .map(|&c| (c, if c == check { addrs.clone() } else { vec![] }))
        .collect()
}

#[test]
fn clean_program_has_no_hits() {
    // entry: call G; ret.   G: cmp eax,ebx; je L; inc eax; L: ret
    let p = program(
        vec![
            0xE8, 0x01, 0x00, 0x00, 0x00, 0xC3, // call G; ret
            0x39, 0xD8, 0x74, 0x01, 0x40, 0xC3, // G
        ],
        &[],
    );
    assert_eq!(hits(&p, &[]), only(ENTRY_FLAG_LIVEIN, vec![]));
}

#[test]
fn entry_flag_livein_and_calls_flags_live_after() {
    // entry: call G; je L; inc eax; L: ret.   G: jne M; inc ecx; M: ret
    // G reads ZF on entry; the entry reads ZF after `call G`.
    let code = vec![
        0xE8, 0x04, 0x00, 0x00, 0x00, // call G (CODE+9)
        0x74, 0x01, 0x40, 0xC3, // je L; inc eax; L: ret
        0x75, 0x01, 0x41, 0xC3, // G: jne M; inc ecx; M: ret
    ];
    let p = program(code, &[]);
    let g = CODE + 9;
    let h = hits(&p, &[]);
    assert_eq!(h[ENTRY_FLAG_LIVEIN], vec![g]);
    assert_eq!(h[CALLS_FLAGS_LIVE_AFTER], vec![CODE]);
    // A flags_live_out callee returns its flags: the call is not a hit.
    let h = hits(&p, &[g]);
    assert!(h[CALLS_FLAGS_LIVE_AFTER].is_empty());
}

#[test]
fn fallthrough_split_without_other_reference() {
    // entry: cmp eax,ebx; (falls into G)   G: mov esi,eax; ret
    // G is a hint (no call or jump reaches it): a split.
    let code = vec![0x39, 0xD8, 0x89, 0xC6, 0xC3];
    let g = CODE + 2;
    let h = hits(&program(code.clone(), &[g]), &[]);
    assert_eq!(h[FALLTHROUGH_SPLITS], vec![g]);
    // `call G; cmp eax,ebx; (falls into G)`: G also has a direct reference,
    // so the fall-through is an ordinary tail call into a real entry.
    let mut called = vec![0xE8, 0x02, 0x00, 0x00, 0x00]; // call G (CODE+7)
    called.extend(&code);
    let p = program(called, &[]);
    assert_eq!(
        p.functions[&CODE].blocks[&CODE].term,
        xrecomp::discover::Terminator::TailCall(CODE + 7)
    );
    let h = hits(&p, &[]);
    assert!(h[FALLTHROUGH_SPLITS].is_empty(), "{h:?}");
}

#[test]
fn int3_ending_path_after_int2d() {
    // test eax,eax; je X; int 2Dh; X: int3; ret.  The not-taken path runs
    // the pair as one unit; the taken path reaches the CC on its own.
    let code = vec![0x85, 0xC0, 0x74, 0x02, 0xCD, 0x2D, 0xCC, 0xC3];
    let h = hits(&program(code, &[]), &[]);
    assert_eq!(h[INT3_AFTER_INT2D], vec![CODE + 6]);
    // A standalone int3 is not a hit.
    let h = hits(&program(vec![0x90, 0xCC], &[]), &[]);
    assert!(h[INT3_AFTER_INT2D].is_empty());
}

#[test]
fn report_lists_hits_unallowed_and_stale_allows() {
    let code = vec![
        0xE8, 0x04, 0x00, 0x00, 0x00, 0x74, 0x01, 0x40, 0xC3, 0x75, 0x01, 0x41, 0xC3,
    ];
    let p = program(code, &[]);
    let allow = |check: &str, addr: u32| Allow {
        check: check.into(),
        addr,
        reason: "test".into(),
    };
    let prof = Profile {
        name: "t".into(),
        xbe_sha1: "ab".repeat(20),
        code_sections: vec![],
        extra_entries: vec![],
        exclude_functions: vec![],
        functions: BTreeMap::from([(
            0x99999,
            FuncInfo {
                name: "x".into(),
                flags_live_out: false,
                hle: None,
                trace: false,
                hook: None,
                hook_exit: None,
            },
        )]),
        allow: vec![
            allow(ENTRY_FLAG_LIVEIN, CODE + 9),
            allow(FALLTHROUGH_SPLITS, 0x12345),
        ],
    };
    let cx = LiftCtx {
        profile: Some(&prof),
        ..LiftCtx::default()
    };
    let t = tempfile::tempdir().unwrap();
    let r = emit(&p, &cx, t.path(), 500).unwrap();
    assert_eq!(
        r.unallowed,
        BTreeMap::from([(CALLS_FLAGS_LIVE_AFTER, vec![CODE])])
    );
    assert_eq!(
        r.stale_allows,
        vec![(FALLTHROUGH_SPLITS.to_string(), 0x12345)]
    );
    let rep: serde_json::Value =
        serde_json::from_slice(&std::fs::read(t.path().join("report.json")).unwrap()).unwrap();
    assert_eq!(
        rep["checks"],
        serde_json::json!({
            "calls_flags_live_after": {"hits": [CODE], "unallowed": [CODE]},
            "entry_flag_livein": {"hits": [CODE + 9], "unallowed": []},
            "fallthrough_splits": {"hits": [], "unallowed": []},
            "int3_terminated_after_int2d": {"hits": [], "unallowed": []},
        })
    );
    assert_eq!(
        rep["stale_allows"],
        serde_json::json!([{"check": "fallthrough_splits", "addr": 0x12345}])
    );
}
