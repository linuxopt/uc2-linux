//! The sharded C emitter, the `lift` command and `scripts/compile-check.sh`.

use sha1::{Digest, Sha1};
use std::collections::BTreeMap;
use std::path::{Path, PathBuf};
use std::process::Command;
use xrecomp::discover::{Program, discover};
use xrecomp::emit::{EmitError, emit, emit_with_threads};
use xrecomp::image::TestImage;
use xrecomp::lift::LiftCtx;
use xrecomp::profile::{FuncInfo, Profile};

const CODE: u32 = 0x0040_1000;
const N: u32 = 1203;

/// Entry calls the other 1 202 functions, each a lone `ret`.
fn big_program() -> Program {
    program(N)
}

/// Entry calls the other `n - 1` functions, each a lone `ret`.
fn program(n: u32) -> Program {
    let calls = n - 1;
    let entry_len = calls * 5 + 1;
    let mut code = Vec::new();
    for i in 0..calls {
        let target = CODE + entry_len + i;
        let next = CODE + (i + 1) * 5;
        code.push(0xE8);
        code.extend_from_slice(&target.wrapping_sub(next).to_le_bytes());
    }
    code.push(0xC3);
    code.extend(std::iter::repeat_n(0xC3, calls as usize));
    let img = TestImage {
        code: vec![(CODE, code)],
        data: vec![],
        entry: CODE,
    };
    let p = discover(&img, &[], &[]);
    assert_eq!(p.functions.len(), n as usize);
    p
}

fn profile_with(addr: u32, name: &str) -> Profile {
    Profile {
        name: "t".into(),
        xbe_sha1: "ab".repeat(20),
        code_sections: vec![],
        extra_entries: vec![],
        exclude_functions: vec![],
        allow: vec![],
        functions: BTreeMap::from([(
            addr,
            FuncInfo {
                name: name.into(),
                flags_live_out: false,
                hle: None,
                trace: false,
                hook: None,
                hook_exit: None,
            },
        )]),
    }
}

fn listing(dir: &Path) -> BTreeMap<String, Vec<u8>> {
    std::fs::read_dir(dir)
        .unwrap()
        .map(|e| e.unwrap())
        .filter(|e| e.path().is_file())
        .map(|e| {
            (
                e.file_name().to_string_lossy().into_owned(),
                std::fs::read(e.path()).unwrap(),
            )
        })
        .collect()
}

fn script() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR")).join("../../scripts/compile-check.sh")
}

#[test]
fn shards_table_symbols_report_and_compile() {
    let p = big_program();
    let prof = profile_with(CODE + 5 * N, "named_fn");
    let cx = LiftCtx {
        profile: Some(&prof),
        ..LiftCtx::default()
    };
    let t = tempfile::tempdir().unwrap();
    let out = t.path().join("out dir (x,y)");
    let r = emit(&p, &cx, &out, 500).unwrap();
    assert_eq!((r.functions, r.shards), (N as usize, 3));
    assert!(r.unimpl.is_empty());

    let files = listing(&out);
    let names: Vec<&str> = files.keys().map(|s| s.as_str()).collect();
    assert_eq!(
        names,
        [
            "cflags.txt",
            "functions.c",
            "report.json",
            "shard_0000.c",
            "shard_0001.c",
            "shard_0002.c",
            "symbols.tsv"
        ]
    );
    let s0 = String::from_utf8(files["shard_0000.c"].clone()).unwrap();
    assert!(s0.starts_with("#include <uc2rt/guest.h>\n"));
    assert_eq!(s0.matches(") {\n  (void)ctx;").count(), 500);

    // functions.c: strictly ascending addresses, count matches.
    let fc = String::from_utf8(files["functions.c"].clone()).unwrap();
    assert!(fc.starts_with("#include <uc2rt/guest.h>\n"));
    assert!(fc.contains(&format!("const uint32_t uc2_func_count = {N};")));
    let addrs: Vec<u32> = fc
        .lines()
        .filter_map(|l| l.trim().strip_prefix("{0x"))
        .map(|l| u32::from_str_radix(&l[..8], 16).unwrap())
        .collect();
    assert_eq!(addrs.len(), N as usize);
    assert!(addrs.windows(2).all(|w| w[0] < w[1]));
    assert!(fc.contains("const UC2FuncEntry uc2_func_table[] = {"));

    // symbols.tsv: header-less, ascending, profile name for one function.
    let sy = String::from_utf8(files["symbols.tsv"].clone()).unwrap();
    let lines: Vec<&str> = sy.lines().collect();
    assert_eq!(lines.len(), N as usize);
    assert_eq!(lines[0], "0x00401000\tf_00401000");
    assert!(lines.contains(&format!("0x{:08x}\tnamed_fn", CODE + 5 * N).as_str()));
    assert!(lines.windows(2).all(|w| w[0] < w[1]));

    // cflags.txt is the library constant, one flag per line.
    let cf = String::from_utf8(files["cflags.txt"].clone()).unwrap();
    assert_eq!(
        cf.lines().collect::<Vec<_>>(),
        xrecomp::GENERATED_C_FLAGS.to_vec()
    );

    let rep: serde_json::Value = serde_json::from_slice(&files["report.json"]).unwrap();
    assert_eq!(rep["functions"], N);
    assert_eq!(rep["blocks"], N);
    assert_eq!(rep["instructions"], 2 * N - 1);
    assert_eq!(rep["shards"], 3);
    assert_eq!(rep["xbe_sha1"], "ab".repeat(20));
    assert_eq!(rep["xrecomp_version"], env!("CARGO_PKG_VERSION"));
    assert_eq!(rep["abi_version"], xrecomp::UC2RT_ABI_VERSION);
    assert_eq!(rep["unimpl"], serde_json::json!({}));
    assert_eq!(rep["bad_decodes"], serde_json::json!([]));

    let o = Command::new("bash")
        .arg(script())
        .arg(&out)
        .output()
        .unwrap();
    assert!(
        o.status.success(),
        "compile-check failed:\n{}\n{}",
        String::from_utf8_lossy(&o.stdout),
        String::from_utf8_lossy(&o.stderr)
    );
    let so = String::from_utf8_lossy(&o.stdout);
    assert!(so.contains("elapsed=") && so.contains("objects=4"), "{so}");
    assert!(out.join("uc2_game_check.so").is_file());
}

#[test]
fn identical_input_gives_identical_files() {
    let p = big_program();
    let cx = LiftCtx::default();
    let t = tempfile::tempdir().unwrap();
    let (a, b) = (t.path().join("a"), t.path().join("b"));
    emit(&p, &cx, &a, 300).unwrap();
    emit(&p, &cx, &b, 300).unwrap();
    assert_eq!(listing(&a), listing(&b));
}

#[test]
fn reemit_removes_stale_generated_files_only() {
    let p = big_program();
    let cx = LiftCtx::default();
    let t = tempfile::tempdir().unwrap();
    let out = t.path().join("o");
    emit(&p, &cx, &out, 100).unwrap();
    std::fs::write(out.join("keep.txt"), "mine").unwrap();
    let r = emit(&p, &cx, &out, 1000).unwrap();
    assert_eq!(r.shards, 2);
    let l = listing(&out);
    assert!(l.contains_key("keep.txt") && !l.contains_key("shard_0002.c"));
    assert_eq!(l.keys().filter(|k| k.starts_with("shard_")).count(), 2);
}

// ---- CLI ---------------------------------------------------------------------------

fn sha1_hex(b: &[u8]) -> String {
    Sha1::digest(b).iter().map(|x| format!("{x:02x}")).collect()
}

/// Runs `xrecomp lift` on a one-function disc whose code is `code`.
fn lift_cli(code: &[u8], extra: &[&str]) -> (i32, String, String, PathBuf, tempfile::TempDir) {
    let t = tempfile::tempdir().unwrap();
    let xbe = xbe::testxbe::build_xbe(&[(".text", 0x11000, code, 0x1000)], 0x11000);
    let iso = xdvdfs::testimg::build_xiso(&[("default.xbe", &xbe)]);
    let ip = t.path().join("g (USA, Europe).iso");
    std::fs::write(&ip, iso).unwrap();
    let sha = sha1_hex(&xbe);
    let pd = t.path().join("profiles");
    std::fs::create_dir(&pd).unwrap();
    std::fs::write(
        pd.join(format!("{sha}.toml")),
        format!("name = \"T\"\nxbe_sha1 = \"{sha}\"\ncode_sections = [\".text\"]\n"),
    )
    .unwrap();
    let out = t.path().join("out");
    let o = Command::new(env!("CARGO_BIN_EXE_xrecomp"))
        .arg("lift")
        .arg(&ip)
        .arg("-o")
        .arg(&out)
        .args(extra)
        .env("UC2_PROFILES", &pd)
        .output()
        .unwrap();
    (
        o.status.code().unwrap(),
        String::from_utf8(o.stdout).unwrap(),
        String::from_utf8(o.stderr).unwrap(),
        out,
        t,
    )
}

#[test]
fn cli_clean_program_exits_0() {
    let (code, stdout, err, out, _t) = lift_cli(&[0x90, 0xC3], &["--shard", "7", "--check-ret"]);
    assert_eq!(code, 0, "{err}");
    assert_eq!(
        stdout,
        "functions=1 shards=1 unimpl=0 kinds=0 unallowed_check_hits=0 stale_allows=0\n"
    );
    assert!(out.join("shard_0000.c").is_file());
}

#[test]
fn cli_unimplemented_instruction_exits_3_but_writes_output() {
    // `into` is not lifted.
    let (code, stdout, err, out, _t) = lift_cli(&[0xCE, 0xC3], &[]);
    assert_eq!(code, 3, "{err}");
    // `into` reads OF, which nothing defined: an entry live-in hit.
    assert_eq!(
        stdout,
        "functions=1 shards=1 unimpl=1 kinds=1 unallowed_check_hits=1 stale_allows=0\n"
    );
    assert!(
        err.contains("check entry_flag_livein: 0x00011000 (not allowlisted)"),
        "{err}"
    );
    let rep: serde_json::Value =
        serde_json::from_slice(&std::fs::read(out.join("report.json")).unwrap()).unwrap();
    assert_eq!(rep["unimpl"]["Into"], 1);
    assert_eq!(
        rep["checks"]["entry_flag_livein"],
        serde_json::json!({"hits": [0x11000], "unallowed": [0x11000]})
    );
    assert!(rep["xbe_sha1"].as_str().unwrap().len() == 40);
}

// ---- review fixes ---------------------------------------------------------------------

#[test]
fn one_thread_and_eight_threads_write_identical_files() {
    let p = big_program();
    let prof = profile_with(CODE + 5 * N, "named_fn");
    let cx = LiftCtx {
        profile: Some(&prof),
        check_ret: true,
        ..LiftCtx::default()
    };
    let t = tempfile::tempdir().unwrap();
    let (a, b) = (t.path().join("a"), t.path().join("b"));
    let ra = emit_with_threads(&p, &cx, &a, 300, Some(1)).unwrap();
    let cx2 = LiftCtx {
        profile: Some(&prof),
        check_ret: true,
        ..LiftCtx::default()
    };
    let rb = emit_with_threads(&p, &cx2, &b, 300, Some(8)).unwrap();
    assert_eq!(ra, rb);
    assert_eq!(listing(&a), listing(&b));
}

#[test]
fn only_exact_generated_names_are_removed() {
    let p = big_program();
    let cx = LiftCtx::default();
    let t = tempfile::tempdir().unwrap();
    let out = t.path().join("o");
    std::fs::create_dir(&out).unwrap();
    for keep in [
        "shard_notes.c",
        "shard_12345.c",
        "shard_001.c",
        "functions.c.bak",
    ] {
        std::fs::write(out.join(keep), "mine").unwrap();
    }
    for stale in [
        "shard_0007.c",
        "report.json.123.4.tmp",
        "shard_0001.c.9.0.tmp",
    ] {
        std::fs::write(out.join(stale), "old").unwrap();
    }
    emit(&p, &cx, &out, 1000).unwrap();
    let l = listing(&out);
    for keep in [
        "shard_notes.c",
        "shard_12345.c",
        "shard_001.c",
        "functions.c.bak",
    ] {
        assert_eq!(l[keep], b"mine", "{keep}");
    }
    for gone in [
        "shard_0007.c",
        "report.json.123.4.tmp",
        "shard_0001.c.9.0.tmp",
    ] {
        assert!(!l.contains_key(gone), "{gone} survived");
    }
}

#[test]
fn failed_write_leaves_no_temp_file() {
    let p = big_program();
    let cx = LiftCtx::default();
    let t = tempfile::tempdir().unwrap();
    let out = t.path().join("o");
    // A directory where a generated file belongs makes the rename fail.
    std::fs::create_dir_all(out.join("functions.c")).unwrap();
    assert!(emit(&p, &cx, &out, 1000).is_err());
    let tmps: Vec<_> = std::fs::read_dir(&out)
        .unwrap()
        .map(|e| e.unwrap().file_name().to_string_lossy().into_owned())
        .filter(|n| n.ends_with(".tmp"))
        .collect();
    assert!(tmps.is_empty(), "{tmps:?}");
}

#[test]
fn more_than_9999_shards_is_an_error() {
    // shard_ + 4 digits: 10 000 one-function shards do not fit.
    let t = tempfile::tempdir().unwrap();
    let out = t.path().join("out");
    let p = program(10_000);
    let r = emit(&p, &LiftCtx::default(), &out, 1);
    assert!(
        matches!(r, Err(EmitError::TooManyShards { shards: 10_000 })),
        "{r:?}"
    );
    assert!(!out.exists(), "nothing is written");
    // 9 999 shards are fine.
    let p = program(9_999);
    let r = emit(&p, &LiftCtx::default(), &out, 1).unwrap();
    assert_eq!(r.shards, 9_999);
    assert!(out.join("shard_9998.c").is_file());
}

#[test]
fn cli_too_many_shards_exits_1() {
    // Entry calls 9 999 one-byte functions: 10 000 functions, --shard 1.
    let calls: u32 = 9_999;
    let entry_len = calls * 5 + 1;
    let mut code = Vec::new();
    for i in 0..calls {
        let rel = (entry_len + i).wrapping_sub((i + 1) * 5);
        code.push(0xE8);
        code.extend_from_slice(&rel.to_le_bytes());
    }
    code.push(0xC3);
    code.extend(std::iter::repeat_n(0xC3, calls as usize));
    let (code, stdout, err, out, _t) = lift_cli(&code, &["--shard", "1"]);
    assert_eq!(code, 1, "{stdout}{err}");
    assert!(err.contains("10000 shards"), "{err}");
    assert!(!out.exists());
}

/// `emit` computes the program-wide entry live-ins itself (R55): a
/// fall-through into a function that reads ZF keeps the `cmp`.
#[test]
fn emit_keeps_flags_live_into_a_tail_called_function() {
    // F: call G; cmp eax,ebx (3B C3)   G: mov esi,eax; jne L; inc eax; L: ret
    let code = vec![
        0xE8, 0x02, 0x00, 0x00, 0x00, // call G (CODE+7)
        0x3B, 0xC3, // cmp eax, ebx
        0x89, 0xC6, // G: mov esi, eax
        0x75, 0x01, // jne L
        0x40, // inc eax
        0xC3, // L: ret
    ];
    let img = TestImage {
        code: vec![(CODE, code)],
        data: vec![],
        entry: CODE,
    };
    let p = discover(&img, &[], &[]);
    assert_eq!(p.functions.len(), 2);
    let t = tempfile::tempdir().unwrap();
    emit(&p, &LiftCtx::default(), t.path(), 500).unwrap();
    let s = std::fs::read_to_string(t.path().join("shard_0000.c")).unwrap();
    let cmp = s.find("/* 00401005: cmp eax,ebx */").expect("cmp");
    let tail = s[cmp..].find("f_00401007(ctx);").expect("tail call") + cmp;
    assert!(s[cmp..tail].contains("ctx->zf ="), "{s}");
}

/// The ABI version written to report.json is guest.h's `UC2RT_ABI_VERSION`.
#[test]
fn abi_version_matches_guest_h() {
    let h = Path::new(env!("CARGO_MANIFEST_DIR")).join("../../runtime/include/uc2rt/guest.h");
    let h = std::fs::read_to_string(h).unwrap();
    let defs: Vec<&str> = h
        .lines()
        .filter_map(|l| l.trim().strip_prefix("#define UC2RT_ABI_VERSION "))
        .collect();
    assert_eq!(defs.len(), 1, "exactly one UC2RT_ABI_VERSION define");
    assert_eq!(defs[0].trim(), xrecomp::UC2RT_ABI_VERSION.to_string());
}

/// functions.c carries the header's ABI version at game build time (R6).
#[test]
fn functions_c_records_game_abi_version() {
    let t = tempfile::tempdir().unwrap();
    let p = program(3);
    emit(&p, &LiftCtx::default(), t.path(), 500).unwrap();
    let fc = std::fs::read_to_string(t.path().join("functions.c")).unwrap();
    assert!(
        fc.contains("const uint32_t uc2_game_abi_version = UC2RT_ABI_VERSION;\n"),
        "{fc}"
    );
}
