# UC2 Native M0–M1: Foundation and Recompiler — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Read the user's UC2 disc, identify it, and statically recompile every function of `default.xbe` into C that compiles for x86-64 Linux, proven instruction-by-instruction against the real CPU, plus a launcher skeleton and an AppImage pipeline.

**Architecture:** A Rust workspace holds the disc reader (`xdvdfs`), XBE parser (`xbe`), and recompiler (`xrecomp`, library + CLI). Generated C targets a C ABI header (`runtime/include/uc2rt/guest.h`) that the M2 runtime will implement; in M1 a stub runtime makes it link. A differential test harness runs the original x86 bytes natively in a 32-bit process and compares against the lifted C. A Qt 6 QML launcher calls `xrecomp identify`. A shell script packages everything as an AppImage.

**Tech Stack:** Rust 1.99 (`iced-x86` with `decoder`, `instr_info`, `code_asm`, `block_encoder`; `clap`; `serde`/`serde_json`; `toml`; `sha1`; `thiserror`), C11 via clang 23 (`-m32` for the native runner), C++20 + Qt 6 Quick/QuickControls2/Test, toml++ v3.4.0, CMake, linuxdeploy + linuxdeploy-plugin-qt + appimagetool.

**Spec:** `docs/superpowers/specs/2026-11-09-uc2-native-design.md`

## Scope

In: spec §11 M0 and M1; §3 reference values; §4.1 recompiler (minus library signature matching); §4.3 launcher setup page (identify only); §4.4 packaging (launcher + `xrecomp`).
Deferred, explicitly: library signature matching and HLE routing (M2 plan, needs runtime), bundled clang in the AppImage and the recompile-on-first-run flow (M2, when there is a runtime to load the `.so`), old-glibc build container (M9), art extraction (M9), every other launcher tab beyond placeholders.

## Global Constraints

- The repository and AppImage contain **no game code or assets**. Tests that need the disc read it from `UC2_ISO` at run time and are `#[ignore]`d / skipped when unset. Never commit generated C from the real XBE.
- Reference disc: Redump ISO SHA-1 `3CA8B220D516AD8023BFB45A456F7CF7309D3474`; `default.xbe` SHA-1 `1f6e3417b6a912b5d3503593fd54d9b7a92c4bd0`.
- Redump game-partition offset for this disc: `0x18300000`; XDVDFS volume descriptor at partition sector 32 (`+0x10000`), magic `MICROSOFT*XBOX*MEDIA`.
- Guest memory model: one reserved 4 GiB host region; guest address `a` ↔ `uc2_mem + (uint32_t)a`.
- Generated C compile flags (exact): `-std=c11 -O1 -fPIC -fno-strict-aliasing -fwrapv -ffp-model=strict -mno-red-zone`.
- Generated function naming: `f_%08x` of the guest start address, lowercase hex.
- User data paths (XDG): config `~/.config/uc2-native/`, data `~/.local/share/uc2-native/`. Nothing is written inside the AppImage or next to the ISO.
- Profile file name: `profiles/<xbe-sha1-lowercase>.toml`.
- Code sections for the reference XBE come from the profile (XBE section flags mark `.rdata` executable, so flags are not used): `.text XMV D3DX DSOUND XNET XONLINE WMADEC XACTENG XGRPH D3D XPP`.

## Review Focus

1. **Xbox paths in any case and separator** (`\System\Default.ini`, `system/default.ini`, `DEFAULT.XBE`) must resolve in ISO and folder sources — XDVDFS is case-insensitive. Test added in Task 1.
2. **ISO paths containing spaces, commas, and parentheses** (the reference disc's own filename) must work through the CLI and the launcher's `QProcess` (argument list, never a shell string). Tests added in Tasks 3 and 4.
3. **Wrong or damaged input** (truncated ISO, non-Xbox ISO, random file, folder without `default.xbe`) must produce a clean error message, never a panic or hang. Tests added in Tasks 1, 2 and 3.
4. **Data or jump tables inside code sections and jumps into the middle of a function** must not produce decoded garbage or lost code: discovery only decodes reachable paths, and a jump target inside another function becomes a block of the jumping function. Test added in Task 7.
5. **Flags read across a basic block boundary** (e.g. `cmp` in one block, `jcc` after a fall-through label) must stay live; liveness is per-function, not per-block. Test added in Task 8.

---

## M0 — Foundation

### Task 1: Workspace and `xdvdfs` disc reader

**Files:**
- Create: `Cargo.toml` (workspace: `crates/*`), `.gitignore` (`target/`, `build/`, `out/`, `*.AppImage`), `crates/xdvdfs/Cargo.toml`, `crates/xdvdfs/src/lib.rs`, `crates/xdvdfs/src/iso.rs`, `crates/xdvdfs/src/folder.rs`, `crates/xdvdfs/src/testimg.rs` (`#[cfg(any(test, feature = "testimg"))]` image builder)
- Test: `crates/xdvdfs/tests/reader.rs`, `crates/xdvdfs/tests/real_disc.rs`

**Interfaces:**
- Produces:
  - `pub fn open(path: &Path) -> Result<Box<dyn GameFs>, FsError>` — detects folder, XISO (magic at `0x10000`), or Redump (magic at `offset + 0x10000` for offsets `0x18300000`, `0x0FD90000`, `0x02080000`).
  - `pub trait GameFs: Send + Sync { fn kind(&self) -> SourceKind; fn read(&self, path: &str) -> Result<Vec<u8>, FsError>; fn read_at(&self, path: &str, offset: u64, buf: &mut [u8]) -> Result<usize, FsError>; fn list(&self, dir: &str) -> Result<Vec<DirEntry>, FsError>; fn size(&self, path: &str) -> Result<u64, FsError>; }`
  - `pub enum SourceKind { Redump { partition_offset: u64 }, XIso, Folder }`
  - `pub struct DirEntry { pub name: String, pub is_dir: bool, pub size: u64 }`
  - `pub enum FsError { Io(std::io::Error), NotXbox, NotFound(String), Corrupt(String) }` (thiserror, `Display` is a user-readable sentence)
  - Path rules: `/` and `\` both separators, leading separator optional, case-insensitive (ASCII uppercase compare, matching XDVDFS tree order).
  - `testimg::build_xiso(files: &[(&str, &[u8])]) -> Vec<u8>` (feature `testimg`, used by `xbe` and `xrecomp` tests too)

- [ ] **Step 1: Write failing tests** in `tests/reader.rs`:

```rust
#[test] fn xiso_reads_nested_file_any_case() {
    let img = build_xiso(&[("default.xbe", b"XBEH1234"), ("System/Default.ini", b"[x]\n")]);
    let p = write_temp("t.iso", &img);
    let fs = xdvdfs::open(&p).unwrap();
    assert!(matches!(fs.kind(), SourceKind::XIso));
    assert_eq!(fs.read("\\SYSTEM\\default.INI").unwrap(), b"[x]\n");
    assert_eq!(fs.read("/system/default.ini").unwrap(), b"[x]\n");
    assert_eq!(fs.read("DEFAULT.XBE").unwrap(), b"XBEH1234");
}
#[test] fn redump_offset_detected() {   // pad 0x18300000 zero bytes before an XISO image (sparse temp file)
    let fs = xdvdfs::open(&write_sparse_redump(&build_xiso(&[("a.txt", b"hi")]), 0x18300000)).unwrap();
    assert!(matches!(fs.kind(), SourceKind::Redump { partition_offset: 0x18300000 }));
    assert_eq!(fs.read("a.txt").unwrap(), b"hi");
}
#[test] fn folder_source_case_insensitive() { /* tempdir with DEFAULT.XBE and System/default.ini; read("default.xbe"), read("\\system\\DEFAULT.INI") succeed; kind()==Folder */ }
#[test] fn list_root() { /* list("") on the xiso above returns names {"default.xbe","System"} with is_dir set for System */ }
#[test] fn missing_file_is_not_found() { assert!(matches!(fs.read("nope.bin"), Err(FsError::NotFound(_)))); }
#[test] fn random_file_is_not_xbox() { assert!(matches!(xdvdfs::open(&write_temp("r.iso", &[0x55; 70000])), Err(FsError::NotXbox))); }
#[test] fn truncated_image_is_corrupt_not_panic() { /* build_xiso then truncate to 0x10800 bytes; open() Ok or Err allowed, but read("default.xbe") must be Err(Corrupt|Io), never panic */ }
```

`tests/real_disc.rs` (`#[ignore]` unless `UC2_ISO` set — use an early `return` with `eprintln!` when unset):

```rust
#[test] fn real_disc() {
    let fs = xdvdfs::open(Path::new(&std::env::var("UC2_ISO").unwrap())).unwrap();
    assert!(matches!(fs.kind(), SourceKind::Redump { partition_offset: 0x18300000 }));
    assert_eq!(sha1_hex(&fs.read("default.xbe").unwrap()), "1f6e3417b6a912b5d3503593fd54d9b7a92c4bd0");
    let root: Vec<String> = fs.list("").unwrap().into_iter().map(|e| e.name).collect();
    for n in ["System", "XboxMaps", "default.xbe", "Movies"] { assert!(root.contains(&n.to_string())); }
    assert!(fs.read("System\\Default.ini").unwrap().windows(15).any(|w| w == b"FovAngleDegrees"));
}
```

- [ ] **Step 2: Run** `cargo test -p xdvdfs` — Expected: compile errors / FAIL (crate empty).
- [ ] **Step 3: Implement** the reader. XDVDFS facts: sector size 2048; volume descriptor at sector 32 holds magic (20 bytes), root dir sector (u32 LE), root dir size (u32), filetime (u64), and the magic again at byte `0x7EC`. A directory is a binary tree of entries: `left: u16, right: u16` (offsets in 4-byte units from the directory start, `0` = none, `0xFFFF` = padding/end), `start_sector: u32, size: u32, attrs: u8 (0x10 = directory), name_len: u8, name[name_len]`, each entry 4-byte aligned. Walk the tree with an explicit stack (no recursion depth risk); bound every offset by the directory size and every sector by the file length, returning `Corrupt` otherwise. Use `std::os::unix::fs::FileExt::read_at` for random access. `build_xiso` writes a valid image with each directory as a right-leaning chain sorted by uppercase name.
- [ ] **Step 4: Run** `cargo test -p xdvdfs` — Expected: PASS. Then `UC2_ISO="<path to ISO>" cargo test -p xdvdfs --test real_disc -- --ignored` — Expected: PASS.
- [ ] **Step 5: Commit** `feat(xdvdfs): read Xbox discs from Redump ISO, XISO, or folder`

### Task 2: `xbe` parser

**Files:**
- Create: `crates/xbe/Cargo.toml`, `crates/xbe/src/lib.rs`, `crates/xbe/src/testxbe.rs` (feature `testxbe`: `build_xbe(sections: &[(&str, u32 /*va*/, &[u8], u32 /*flags*/)], entry: u32) -> Vec<u8>`)
- Test: `crates/xbe/tests/parse.rs`, `crates/xbe/tests/real_xbe.rs`

**Interfaces:**
- Consumes: `xdvdfs::open`, `GameFs::read` (real test only).
- Produces:
  - `pub struct Xbe { pub base: u32, pub entry: u32, pub kind: XbeKind, pub kernel_thunk: u32, pub tls: u32, pub cert: Certificate, pub sections: Vec<Section>, pub libraries: Vec<LibVersion>, pub kernel_imports: Vec<u32> /* ordinals, thunk order */ }`
  - `impl Xbe { pub fn parse(bytes: Vec<u8>) -> Result<Xbe, XbeError>; pub fn read_va(&self, va: u32, len: usize) -> Option<&[u8]>; pub fn read_u32(&self, va: u32) -> Option<u32>; pub fn section_at(&self, va: u32) -> Option<&Section>; pub fn section(&self, name: &str) -> Option<&Section>; pub fn title_image(&self) -> Option<&[u8]> /* $$XTIMAGE */ }`
  - `pub struct Section { pub name: String, pub flags: u32, pub va: u32, pub vsize: u32, pub raw_off: u32, pub raw_size: u32 }` — bytes in `[va+raw_size, va+vsize)` read as zero.
  - `pub struct Certificate { pub title_id: u32, pub title_name: String, pub region: u32, pub version: u32 }`
  - `pub struct LibVersion { pub name: String, pub major: u16, pub minor: u16, pub build: u16, pub flags: u16 }`
  - `pub enum XbeKind { Retail, Debug }`; `pub enum XbeError { BadMagic, Truncated, BadAddress(u32) }`

- [ ] **Step 1: Write failing tests.** `parse.rs`: a `build_xbe` image round-trips sections/entry; `read_va` across the raw/virtual boundary returns zero fill; `Xbe::parse(vec![0; 100])` → `Err(BadMagic)`; a valid header with section table pointing past EOF → `Err(Truncated)` (no panic). `real_xbe.rs` (gated on `UC2_ISO`):

```rust
assert_eq!((x.base, x.entry, x.kernel_thunk, x.tls), (0x10000, 0x26867f, 0x39d460, 0x39dd24));
assert!(matches!(x.kind, XbeKind::Retail));
assert_eq!(x.sections.len(), 18);
assert_eq!(x.section(".text").map(|s| (s.va, s.vsize, s.raw_off)), Some((0x11000, 0x2b422c, 0x1000)));
assert_eq!(x.section(".rdata").map(|s| (s.va, s.raw_off)), Some((0x39d460, 0x38f000)));
assert_eq!((x.cert.title_id, x.cert.title_name.as_str(), x.cert.region), (0x4D570021, "Unreal Championship 2", 7));
assert_eq!(x.libraries.len(), 13);
assert!(x.libraries.iter().all(|l| l.build == 5849));
assert_eq!(x.kernel_imports.len(), 156);
assert_eq!(*x.kernel_imports.iter().max().unwrap(), 360);
assert_eq!(x.title_image().map(|b| b.len()), Some(0x2800));
```

- [ ] **Step 2: Run** `cargo test -p xbe` — Expected: FAIL.
- [ ] **Step 3: Implement.** Header offsets: magic `XBEH` @0, base @0x104, headers size @0x108, cert addr @0x118, section count @0x11C, section headers addr @0x120, entry (XOR) @0x128, TLS @0x12C, kernel thunk (XOR) @0x158, library count @0x160, library addr @0x164. Section header = 56 bytes: flags, va, vsize, raw_off, raw_size, name_addr, …. Header-region VAs map to file offset `va - base`; section VAs map through `raw_off`. Keys: retail entry `0xA8FC57AB` / thunk `0x5B6D40B6`; debug entry `0x94859D4B` / thunk `0xEFB1F152`; choose the kind whose decoded entry lies in a section. Kernel imports: read u32s from the thunk address until 0, ordinal = value & `0x7FFFFFFF`. Cert: title id @+8, UTF-16LE name 40 chars @+0x0C, region @+0xA0, version @+0xAC.
- [ ] **Step 4: Run** `cargo test -p xbe` and the gated real test — Expected: PASS.
- [ ] **Step 5: Commit** `feat(xbe): parse XBE headers, sections, certificate, kernel imports`

### Task 3: Profiles and `xrecomp identify`

**Files:**
- Create: `crates/xrecomp/Cargo.toml` (lib + `[[bin]] xrecomp`), `crates/xrecomp/src/lib.rs`, `crates/xrecomp/src/profile.rs`, `crates/xrecomp/src/identify.rs`, `crates/xrecomp/src/main.rs`, `profiles/1f6e3417b6a912b5d3503593fd54d9b7a92c4bd0.toml`
- Test: `crates/xrecomp/tests/identify_cli.rs`

**Interfaces:**
- Consumes: `xdvdfs::open`, `Xbe::parse`.
- Produces:
  - Profile TOML schema: `name = "..."`, `xbe_sha1 = "..."`, `code_sections = [..]`, `extra_entries = [0x..]`, `[functions."0x00123456"] name = "..." flags_live_out = false`.
  - `pub struct Profile { pub name: String, pub xbe_sha1: String, pub code_sections: Vec<String>, pub extra_entries: Vec<u32>, pub functions: BTreeMap<u32, FuncInfo> }`, `pub struct FuncInfo { pub name: String, pub flags_live_out: bool }`
  - `pub fn profiles_dir() -> PathBuf` — `$UC2_PROFILES`, else `<exe>/../share/uc2-native/profiles`, else `<CARGO_MANIFEST_DIR>/../../profiles`.
  - `pub fn Profile::load_for(sha1: &str, dir: &Path) -> Result<Option<Profile>, ProfileError>`
  - `pub fn identify(path: &Path) -> Identity`; `#[derive(Serialize)] pub struct Identity { pub ok: bool, pub error: Option<String>, pub source: Option<String> /* "redump"|"xiso"|"folder" */, pub xbe_sha1: Option<String>, pub title: Option<String>, pub title_id: Option<String> /* "4D570021" */, pub supported: bool, pub profile: Option<String> }`
  - CLI: `xrecomp identify [--json] <path>`; exit 0 when `ok && supported`, 2 when `ok && !supported`, 1 on error. `--json` prints exactly one JSON object on stdout.

- [ ] **Step 1: Write failing tests** (`assert_cmd`-style via `std::process::Command::new(env!("CARGO_BIN_EXE_xrecomp"))`):
  - `identify_unsupported_test_image`: test XISO (dir name `my game (USA, Europe) (En,Fr)`, file name with spaces/commas) containing a `build_xbe` XBE → exit 2, JSON `ok=true, supported=false, source="xiso"`, `xbe_sha1` = sha1 of the XBE bytes.
  - `identify_garbage_file`: 70 000 random bytes → exit 1, JSON `ok=false`, `error` contains `"not an Xbox disc"`.
  - `identify_folder_without_xbe`: empty tempdir → exit 1, `error` contains `"default.xbe"`.
  - `identify_supported_with_temp_profile`: write `<sha1>.toml` into a temp dir, set `UC2_PROFILES` → exit 0, `supported=true`, `profile` = profile name.
  - gated `identify_real_disc`: exit 0, `title="Unreal Championship 2"`, `title_id="4D570021"`, `source="redump"`.
- [ ] **Step 2: Run** `cargo test -p xrecomp --test identify_cli` — Expected: FAIL.
- [ ] **Step 3: Implement** `profile.rs`, `identify.rs`, CLI with `clap` derive (subcommands added in later tasks reuse this `Cli` enum). Reference profile: `name = "Unreal Championship 2 (USA, Europe) — Redump"`, the code section list from Global Constraints, empty functions table.
- [ ] **Step 4: Run** tests (plain + gated) — Expected: PASS.
- [ ] **Step 5: Commit** `feat(xrecomp): game profiles and identify command`

### Task 4: Launcher skeleton (Qt 6 QML)

**Files:**
- Create: `launcher/CMakeLists.txt` (targets `uc2-launcher`, `tst_gameidentifier`; toml++ v3.4.0 via `FetchContent` pinned by tag), `launcher/src/main.cpp`, `launcher/src/GameIdentifier.h/.cpp`, `launcher/src/Settings.h/.cpp`, `launcher/qml/Main.qml`, `launcher/qml/Theme.qml` (singleton), `launcher/qml/SetupPage.qml`, `launcher/qml/MainPage.qml`, `launcher/assets/background-default.svg` (original art: dark metallic gradient with abstract arena lines — no UC2 imagery)
- Test: `launcher/tests/tst_gameidentifier.cpp`, `launcher/tests/fake-xrecomp.sh`

**Interfaces:**
- Consumes: `xrecomp identify --json <path>` (Task 3 JSON).
- Produces:
  - `class GameIdentifier : QObject` — `Q_INVOKABLE void identify(const QString &path)`; signal `finished(QVariantMap result)` with the JSON keys of `Identity`; xrecomp path = `$UC2_XRECOMP`, else `QCoreApplication::applicationDirPath() + "/xrecomp"`. Uses `QProcess::start(program, QStringList{"identify","--json",path})`. Process failure or non-JSON stdout → `{ok:false, error:"<readable>"}`.
  - `class Settings : QObject` — `Q_PROPERTY(QString isoPath ...)`; reads/writes `~/.config/uc2-native/settings.toml` (`[game] iso_path = "..."`), honoring `$XDG_CONFIG_HOME`.
  - QML: `Main.qml` shows `SetupPage` when `settings.isoPath` is empty or unsupported, else `MainPage` with tab bar **Play, Graphics, Gameplay, Controls, Cheats, Saves, About** (placeholders in M0). `SetupPage`: title, "Select your UC2 disc image or folder" button (`FileDialog`, filters `*.iso` + folder mode), status card showing title/version/supported, "Continue" enabled only when supported.
  - Theme: background `#0b0d12`, panel `#161a22cc` with blur, accent `#e0a020`, text `#e8ecf2`, font Inter→sans fallback; panel fade/slide-in animation 200 ms.

- [ ] **Step 1: Write failing test** `tst_gameidentifier.cpp` (QtTest): with `UC2_XRECOMP` pointed at `fake-xrecomp.sh` (echoes its argv count and the JSON `{"ok":true,"supported":true,"title":"T","title_id":"4D570021","source":"xiso","xbe_sha1":"ab","profile":"P","error":null}`), calling `identify("/tmp/a b, (c).iso")` emits `finished` with `title=="T"`, `supported==true`, and the fake script receives exactly 3 args with the third equal to the path (proves no shell splitting). Second case: fake prints `garbage` → `ok==false`, `error` non-empty. Third: `UC2_XRECOMP=/nonexistent` → `ok==false`.
- [ ] **Step 2: Run** `cmake -S launcher -B build/launcher -G Ninja && cmake --build build/launcher && ctest --test-dir build/launcher --output-on-failure` — Expected: FAIL.
- [ ] **Step 3: Implement** the classes and QML above.
- [ ] **Step 4: Run** ctest — Expected: PASS. Manual: `UC2_XRECOMP=target/debug/xrecomp build/launcher/uc2-launcher`, choose the real ISO → status card shows "Unreal Championship 2 — supported".
- [ ] **Step 5: Commit** `feat(launcher): Qt QML launcher skeleton with disc identification`

### Task 5: AppImage pipeline

**Files:**
- Create: `packaging/build-appimage.sh`, `packaging/tools.lock` (`name url sha256` per line), `packaging/AppRun`, `packaging/uc2-native.desktop`, `packaging/icon.svg` (original generic icon: stylised controller + bolt; no UC2 marks), `packaging/check-no-game-data.sh`
- Test: the scripts themselves (Step 4)

**Interfaces:**
- Consumes: `cargo build --release -p xrecomp`, launcher CMake build, `profiles/`.
- Produces: `out/UC2-Native-x86_64.AppImage` with layout `usr/bin/{uc2-launcher,xrecomp}`, `usr/share/uc2-native/profiles/*.toml`, Qt libs/plugins from linuxdeploy-plugin-qt. `AppRun` execs `usr/bin/uc2-launcher` with `UC2_PROFILES` set to the bundled profiles dir.

- [ ] **Step 1: Ask the user** to approve downloading linuxdeploy, linuxdeploy-plugin-qt and appimagetool (x86_64 release AppImages from their GitHub releases) into `build/tools/`. Record URL + sha256 of each in `tools.lock`; the script verifies hashes and refuses to run on mismatch.
- [ ] **Step 2: Write** `build-appimage.sh` (`set -euo pipefail`; builds release Rust + launcher into `build/appdir`, runs linuxdeploy with `--plugin qt` and `QML_SOURCES_PATHS=launcher/qml`, then appimagetool into `out/`).
- [ ] **Step 3: Write** `check-no-game-data.sh <AppImage>`: extracts with `--appimage-extract` into a temp dir and fails if any file matches `*.xbe *.iso *.u *.ukx *.usx *.utx *.uax *.ut2 *.xmv *.xpr`, or contains the bytes `XBEH` at offset 0, or the string `MICROSOFT*XBOX*MEDIA`.
- [ ] **Step 4: Run** `packaging/build-appimage.sh && packaging/check-no-game-data.sh out/UC2-Native-x86_64.AppImage` — Expected: both exit 0. Then `out/UC2-Native-x86_64.AppImage` opens the launcher; selecting the real ISO shows "supported".
- [ ] **Step 5: Commit** `build: AppImage packaging with game-data guard`

---

## M1 — Recompiler

### Task 6: Guest ABI header and stub runtime

**Files:**
- Create: `runtime/include/uc2rt/guest.h`, `runtime/stub/stub_runtime.c`
- Test: `runtime/tests/guest_abi_test.c`, `runtime/tests/run.sh`

**Interfaces:**
- Produces (the contract every later lifter task emits against):

```c
enum { EAX, ECX, EDX, EBX, ESP, EBP, ESI, EDI };          /* iced-x86 order */
typedef union { float f[4]; uint32_t u[4]; uint64_t q[2]; } uc2_xmm;
typedef struct GuestContext {
  uint32_t r[8];
  uint8_t cf, pf, af, zf, sf, of, df;
  uint32_t eflags_rest;          /* non-status EFLAGS bits for pushfd/popfd */
  long double st[8]; uint32_t ftop; uint16_t fcw, fsw, ftw;   /* ST(i) = st[(ftop+i)&7] */
  uc2_xmm xmm[8]; uint32_t mxcsr;
  uint64_t mm[8];
  uint32_t fs_base;
  uint32_t eip;                  /* last popped return address / fault address */
} GuestContext;
extern uint8_t *uc2_mem;
/* M8/M16/M32/M64/MF32/MF64/MF80 lvalue macros over uc2_mem + (uint32_t)(a) */
uint32_t uc2_eflags_get(const GuestContext *c);  void uc2_eflags_set(GuestContext *c, uint32_t v);
void uc2_set_host_fcw(uint16_t fcw);             void uc2_set_host_mxcsr(uint32_t v);
/* runtime-provided (stubbed in M1): */
void uc2_call_indirect(GuestContext *c, uint32_t target);   /* return address already pushed */
void uc2_jump_indirect(GuestContext *c, uint32_t target);   /* tail position */
void uc2_kernel_call(GuestContext *c, uint32_t ordinal);
void uc2_unimpl(GuestContext *c, uint32_t addr, const char *what);
void uc2_privileged(GuestContext *c, uint32_t addr, const char *what);
void uc2_cpuid(GuestContext *c);  uint64_t uc2_rdtsc(GuestContext *c);
void uc2_ret_mismatch(GuestContext *c, uint32_t expected, uint32_t got);
typedef void (*uc2_fn)(GuestContext *);
typedef struct { uint32_t addr; uc2_fn fn; } UC2FuncEntry;
```
  - `uc2_eflags_get` composes bit 0 CF, 2 PF, 4 AF, 6 ZF, 7 SF, 10 DF, 11 OF with `eflags_rest` (bit 1 always set); `set` is the inverse.
  - Stub runtime: every runtime-provided function prints its name + args to stderr and calls `abort()`, except `uc2_cpuid` (returns Pentium III values: max leaf 2, vendor `GenuineIntel`, leaf 1 EAX `0x0000068A`, EDX `0x0383F9FF`) and `uc2_rdtsc` (733 MHz from `clock_gettime(CLOCK_MONOTONIC)`).

- [ ] **Step 1: Write failing test** `guest_abi_test.c`: `uc2_eflags_set(c, 0x8D5)` then each flag field and `uc2_eflags_get(c) == 0x8D7`; `M32` writes at guest `0x100000` read back as `M8` bytes little-endian on a 4 GiB `mmap(PROT_NONE)` region with that page made RW; `sizeof(long double) == 16`; `uc2_cpuid` with EAX=0 returns EBX/EDX/ECX spelling `GenuineIntel`.
- [ ] **Step 2: Run** `runtime/tests/run.sh` (clang with the Global Constraints flags, links stub) — Expected: FAIL.
- [ ] **Step 3: Implement** `guest.h` and `stub_runtime.c`.
- [ ] **Step 4: Run** `runtime/tests/run.sh` — Expected: PASS.
- [ ] **Step 5: Commit** `feat(runtime): guest ABI header and stub runtime`

### Task 7: Disassembly and function discovery

**Files:**
- Create: `crates/xrecomp/src/image.rs`, `crates/xrecomp/src/discover.rs`, `crates/xrecomp/src/census.rs`; add `discover` subcommand to `main.rs`
- Test: `crates/xrecomp/tests/discover.rs`, `crates/xrecomp/tests/real_discover.rs`

**Interfaces:**
- Consumes: `Xbe`, `Profile`.
- Produces:
  - `pub trait Image { fn read(&self, va: u32, len: usize) -> Option<&[u8]>; fn is_code(&self, va: u32) -> bool; fn data_ranges(&self) -> Vec<Range<u32>>; fn entry(&self) -> u32; fn kernel_thunk(&self) -> Range<u32>; }` plus `XbeImage::new(&Xbe, &Profile)` and `TestImage { code: Vec<(u32, Vec<u8>)>, data: Vec<(u32, Vec<u8>)>, entry: u32 }`.
  - `pub struct Program { pub functions: BTreeMap<u32, Function>, pub bad_decodes: Vec<u32> }`
  - `pub struct Function { pub start: u32, pub blocks: BTreeMap<u32, Block> }`
  - `pub struct Block { pub start: u32, pub insts: Vec<iced_x86::Instruction>, pub term: Terminator }`
  - `pub enum Terminator { Fallthrough(u32), Jump(u32), Branch { taken: u32, not_taken: u32 }, Switch { table: u32, targets: Vec<u32> }, Ret { pop: u16 }, TailCall(u32), IndirectJump, Halt, Exit /* snippet end */ }`
  - `pub fn discover(img: &dyn Image, extra_entries: &[u32], hints: &[u32]) -> Program`
  - `pub fn census(p: &Program) -> BTreeMap<String /* iced Mnemonic Debug name */, u64>`
  - CLI: `xrecomp discover <path> [--hints <file>]` prints `functions=<n> blocks=<n> instructions=<n>` and writes census JSON with `--census <file>`.

Discovery rules (decide nothing else):
1. Seeds: entry, `extra_entries`, `hints`, every direct `call` target found while decoding, every u32 in data ranges that points into code **and** sits in a run of ≥2 consecutive code pointers (vtables), and every `push imm32` / `mov r32, imm32` / `mov [mem], imm32` immediate that points into code.
2. Per function, recursive descent over `jmp`/`jcc` edges; blocks split at every branch target; a block ends at `jmp`, `jcc`, `ret`, `hlt`, `int3`, `ud2`, or when the next address is another block's start.
3. `jmp` to a seed address → `TailCall`. `jmp` elsewhere → block of the current function (even if inside another function's range).
4. `jmp [reg*4 + disp]` → `Switch`: bound from the nearest preceding `cmp reg, imm` + `ja` in the same or predecessor block (entries = imm + 1); with a preceding `movzx reg, byte [reg2 + idx]` the byte table has `imm+1` entries and target count = max byte + 1. No bound found → read entries while they point into code, max 1024. Other indirect `jmp` → `IndirectJump`.
5. A decode failure (invalid opcode) ends the block with `Halt` and records the address in `Program::bad_decodes`.

- [ ] **Step 1: Write failing tests** (`discover.rs`, code assembled with `iced_x86::code_asm::CodeAssembler::new(32)`):
  - `finds_call_targets_and_tail_calls`: entry calls F1, jmps to F2 → functions {entry, F1, F2}; entry's last block term `TailCall(F2)`.
  - `jump_table_with_bound`: `cmp eax,3; ja def; jmp [eax*4+T]` with a 4-entry table **placed inside the code section** right after the jmp → `Switch` with 4 targets, and no block starts inside the table bytes (Review Focus 4).
  - `byte_indexed_jump_table`: two-level MSVC pattern → correct target set.
  - `vtable_in_data_seeds_functions`: data range holds 3 consecutive code pointers → 3 functions; a lone code-like pointer is not a seed.
  - `jump_into_other_function_body`: F1 `jmp` into the middle of F2 (not F2's start) → that target is a block of F1; F2 unchanged (Review Focus 4).
  - `invalid_opcode_halts`: bytes `0F 0B`-free garbage after a jmp target → `Halt`, address in `bad_decodes`.
  - gated `real_discover.rs`: `functions.len() > 10_000`, entry `0x26867f` is a function, `bad_decodes.is_empty()`; print counts.
- [ ] **Step 2: Run** `cargo test -p xrecomp --test discover` — Expected: FAIL.
- [ ] **Step 3: Implement** per the rules above.
- [ ] **Step 4: Run** tests + gated test — Expected: PASS. Save the real census output to `docs/notes/census-1f6e3417.json` (mnemonic counts only — no code bytes; commit is allowed).
- [ ] **Step 5: Commit** `feat(xrecomp): function discovery and instruction census`

### Task 8: Flag liveness

**Files:**
- Create: `crates/xrecomp/src/liveness.rs`
- Test: `crates/xrecomp/tests/liveness.rs`

**Interfaces:**
- Consumes: `Function`, `Profile::functions[..].flags_live_out`.
- Produces: `bitflags`-style `pub struct Flags(u8)` with `CF PF AF ZF SF OF DF`; `pub fn analyze(f: &Function, live_out_at_exit: bool) -> Liveness`; `impl Liveness { pub fn live_after(&self, inst_addr: u32) -> Flags }`.
  - Per instruction: reads/writes from iced `rflags_read()`, `rflags_modified()` (written, cleared, set, undefined — undefined counts as written).
  - Backward fixed-point dataflow over the block CFG. At `Ret`, `TailCall`, `IndirectJump`, `Exit`: live-out = all flags if `live_out_at_exit`, else none. `call` instructions: flags read = none, written = all (MSVC ABI). `pushfd`/`lahf` read all.

- [ ] **Step 1: Write failing tests:**
  - `dead_flags_removed`: `add eax,1; add eax,2; ret` → `live_after(first add)` is empty.
  - `cmp_then_fallthrough_label_then_jcc` (Review Focus 5): `cmp eax,ebx` at end of block A; block B (fall-through, also a jump target) starts with `jz` → `live_after(cmp)` contains ZF.
  - `loop_carried_carry`: `adc` in a loop body whose CF comes from the previous iteration's `adc` → CF live at loop back-edge.
  - `pushfd_reads_all`: `add; pushfd` → all status flags live after `add`.
  - `live_out_profile_flag`: `stc; ret` with `live_out_at_exit = true` → CF live after `stc`.
- [ ] **Step 2: Run** `cargo test -p xrecomp --test liveness` — Expected: FAIL.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** — Expected: PASS.
- [ ] **Step 5: Commit** `feat(xrecomp): per-function flag liveness`

### Task 9: Lifter skeleton and differential test harness

**Files:**
- Create: `crates/xrecomp/src/lift/mod.rs`, `crates/xrecomp/src/lift/operand.rs`, `crates/difftest/Cargo.toml`, `crates/difftest/src/lib.rs` (case model, runners, compare), `crates/difftest/harness/native32.c`, `crates/difftest/harness/native32_tramp.S`, `crates/difftest/harness/lifted_main.c`
- Test: `crates/difftest/tests/basic.rs`

**Interfaces:**
- Consumes: `discover`, `liveness::analyze`, `guest.h`.
- Produces:
  - `pub fn lift_function(p: &Program, f: &Function, cx: &LiftCtx) -> Result<String, LiftError>` — C text of `void f_xxxxxxxx(GuestContext *ctx)`; unsupported instructions emit `uc2_unimpl(ctx, 0x..., "<mnemonic>");` and are counted in `cx.unimpl`.
  - `pub struct LiftCtx<'a> { pub kernel_thunk: Range<u32>, pub profile: Option<&'a Profile>, pub check_ret: bool, pub unimpl: RefCell<BTreeMap<String, u64>> }`
  - `pub fn lift_snippet(code: &[u8], va: u32) -> Result<String, LiftError>` — treats `va + code.len()` as `Exit` (emits `return;`).
  - `lift/operand.rs`: `fn ea(op) -> String` (C expr for an effective address, including `ctx->fs_base +` for `fs:`), `fn read(op, size) -> String`, `fn write(op, size, expr) -> String`.
  - difftest: `pub struct Case { pub name: String, pub code: Vec<u8>, pub init: CpuState, pub mem: Vec<(u32, Vec<u8>)>, pub flags_mask: u32, pub fp_ulps: u32 }`; `pub struct CpuState { pub regs: [u32; 8], pub eflags: u32, pub fx: [u8; 512] /* FXSAVE image: x87 80-bit regs, FCW/FSW/FTW, MXCSR, xmm */ }`; `pub fn run_cases(cases: &[Case]) -> Vec<Mismatch>`; `pub fn case_from_asm(name, |a: &mut CodeAssembler| ...) -> Case` (default init: regs pseudo-random, `EBX = 0x00108000`, `ESP = 0x0020F000`, FCW `0x027F`, MXCSR `0x1F80`).
  - Fixed test layout: data page `0x00100000` (64 KiB), stack `0x00200000` (64 KiB), code `0x00300000`. Native runner maps these with `MAP_FIXED_NOREPLACE` in a `-m32` process, loads state with `fxrstor` + `popfd` + GPR loads, jumps to the code, which ends in a `jmp rel32` to an exit stub that stores GPRs, `pushfd`, `fxsave`. Lifted runner (64-bit) loads the same state into `GuestContext` (x87 regs converted from 80-bit to `long double`, FCW/MXCSR synced to host), calls the lifted function, writes the same result format. Both runners read cases from and write results to binary files passed by path; `run_cases` compiles them once per test run into `target/difftest/`.
  - Compare: GPRs; `eflags & flags_mask` (mask defaults to status flags minus iced `rflags_undefined()` of every instruction in the case); data and stack pages; FTOP, FSW C0–C3, logical ST(i) bit-exact unless `fp_ulps > 0`; xmm registers; MXCSR exception flags.

- [ ] **Step 1: Write failing tests** `basic.rs`: cases `mov eax, ebx`, `mov [ebx+8], ecx`, `add eax, ecx` (all flags compared), `nop` — `run_cases(..)` returns empty; a deliberately wrong case (expected built by hand, harness `self_check` mode flips a result bit) returns exactly one mismatch naming the register — proves the comparer can fail.
- [ ] **Step 2: Run** `cargo test -p difftest` — Expected: FAIL.
- [ ] **Step 3: Implement** the lifter skeleton (`mov`, `add`, `nop` only, per-flag assignments emitted only for flags live after the instruction — for snippets, live-out at `Exit` = all flags), operand helpers, and the harness.
- [ ] **Step 4: Run** `cargo test -p difftest` — Expected: PASS.
- [ ] **Step 5: Commit** `feat(xrecomp): lifter skeleton with native differential testing`

### Task 10: Integer instructions

**Files:**
- Create: `crates/xrecomp/src/lift/int.rs`, `crates/xrecomp/src/lift/flags.rs` (per-flag C expression templates per operation kind and width)
- Test: `crates/difftest/tests/int.rs`

**Interfaces:**
- Consumes: Task 9 lifter and harness.
- Produces: lifting of, in 8/16/32-bit forms where they exist: `mov movzx movsx lea xchg push pop pushad popad add adc sub sbb cmp inc dec neg and or xor not test shl shr sar rol ror rcl rcr shld shrd mul imul(1/2/3 operand) div idiv cbw cwde cwd cdq setcc cmovcc bt bts btr btc bsf bsr bswap xadd cmpxchg cmpxchg8b lahf sahf pushfd popfd clc stc cmc cld std leave enter`.
  - Shift/rotate counts masked to 5 bits; count 0 leaves flags unchanged (emit conditional flag update).
  - `div`/`idiv` faults call `uc2_unimpl(ctx, addr, "divide error")` (difftest cases avoid faulting inputs).

- [ ] **Step 1: Write failing tests:** one table-driven test per family in `int.rs`, each running every listed mnemonic × each width × register and `[ebx+disp]` memory operand forms × 16 fixed input vectors per operand slot: `0, 1, 0x7F, 0x80, 0xFF, 0x7FFF, 0x8000, 0xFFFF, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0x12345678, 0xDEADBEEF, 31, 32, 33`, with CF both 0 and 1. Assertion: `assert!(run_cases(&cases).is_empty(), "{mismatches:#?}")`.
- [ ] **Step 2: Run** `cargo test -p difftest --test int` — Expected: FAIL.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** — Expected: PASS.
- [ ] **Step 5: Commit** `feat(xrecomp): lift integer instructions`

### Task 11: Control flow, calls, and kernel thunks

**Files:**
- Create: `crates/xrecomp/src/lift/control.rs`
- Test: `crates/difftest/tests/control.rs`, `crates/xrecomp/tests/lift_control.rs`

**Interfaces:**
- Consumes: `Terminator`, `Program`, `LiftCtx`.
- Produces (exact C shapes):
  - Blocks → labels `L_xxxxxxxx:`; `jcc` → `if (<cond over flag fields>) goto L_taken;`; all 16 conditions; `loop loope loopne jecxz`.
  - Direct `call T` → `ctx->r[ESP] -= 4; M32(ctx->r[ESP]) = <ret>u; f_T(ctx);` followed, when `check_ret`, by `if (ctx->eip != <ret>u) uc2_ret_mismatch(ctx, <ret>u, ctx->eip);`.
  - `call [K]` where K is in `kernel_thunk` → push return address, `uc2_kernel_call(ctx, <ordinal>)` (ordinal from the slot's static value); `mov r32, [K]` → `ctx->r[..] = M32(K)` (runtime fills slots in M2).
  - Other indirect `call` → push, `uc2_call_indirect(ctx, <target expr>)`.
  - `ret`/`ret n` → `ctx->eip = M32(ctx->r[ESP]); ctx->r[ESP] += 4 + n; return;`.
  - `TailCall(T)` → `f_T(ctx); return;` `IndirectJump` → `uc2_jump_indirect(ctx, <expr>); return;` `Switch` → C `switch` on the index register with `goto` per target and the bound's default.
  - `Halt` → `uc2_unimpl(ctx, addr, "halt"); return;`

- [ ] **Step 1: Write failing tests:** difftest `control.rs` — every jcc condition taken/not-taken over the 16 vectors (snippet: `cmp`, `jcc +2`, `inc ecx`), `loop` with ECX 0/1/5, `jecxz`, an in-snippet `switch` with a jump table in the data page. `lift_control.rs` (text assertions on generated C for a `TestImage` program): direct call emits `f_00401000(ctx);` preceded by the push of the return address; `call dword ptr [thunk+8]` emits `uc2_kernel_call(ctx, <ordinal>)`; `ret 8` emits `ctx->r[ESP] += 12`; the whole program's C compiles with clang and the Global Constraints flags plus `stub_runtime.c` (test shells out to clang).
- [ ] **Step 2: Run** `cargo test -p difftest --test control && cargo test -p xrecomp --test lift_control` — Expected: FAIL.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** — Expected: PASS.
- [ ] **Step 5: Commit** `feat(xrecomp): lift control flow, calls, and kernel thunks`

### Task 12: String, atomic, segment, and system instructions

**Files:**
- Create: `crates/xrecomp/src/lift/string.rs`, `crates/xrecomp/src/lift/system.rs`
- Test: `crates/difftest/tests/string_system.rs`

**Interfaces:**
- Produces:
  - `movs stos lods cmps scas` (8/16/32) with `rep`/`repe`/`repne`, honoring DF.
  - `lock`-prefixed RMW instructions and `xchg` with memory → `__atomic_*` builtins on `&M32(ea)` (sequentially consistent).
  - `fs:` overrides through `ctx->fs_base` (operand helper from Task 9).
  - `cpuid` → `uc2_cpuid(ctx)`; `rdtsc` → `uc2_rdtsc`, split into EDX:EAX.
  - `cli sti hlt in out wbinvd invd invlpg rdmsr wrmsr mov crN mov drN lgdt lidt` → `uc2_privileged(ctx, addr, "<mnemonic>")`; `int3` → `uc2_unimpl(.., "int3")`.

- [ ] **Step 1: Write failing tests:** difftest for each string op × width × DF 0/1 × prefixes with ECX ∈ {0, 1, 7} over buffers in the data page (memory compared); `lock xadd`, `lock cmpxchg` success/fail, `lock inc`; `mov eax, fs:[4]` with `fs_base` set in both runners (native runner sets FS via `set_thread_area` LDT entry; if that is unavailable, test is skipped with a printed reason — lifted side still asserts `M32(fs_base+4)` read via a text test). Text tests: `cpuid` emits `uc2_cpuid(ctx);`, `wrmsr` emits `uc2_privileged`.
- [ ] **Step 2: Run** — Expected: FAIL.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** — Expected: PASS.
- [ ] **Step 5: Commit** `feat(xrecomp): lift string, atomic, fs, and system instructions`

### Task 13: x87 FPU

**Files:**
- Create: `crates/xrecomp/src/lift/x87.rs`, add x87 helpers to `runtime/include/uc2rt/guest.h` (`uc2_fpu_push/pop`, tag updates, `uc2_fcom_flags`, transcendental wrappers using host inline asm `fsin fcos fsincos fptan fpatan fyl2x fyl2xp1 f2xm1 fscale fprem fprem1 frndint fxtract`)
- Test: `crates/difftest/tests/x87.rs`

**Interfaces:**
- Produces: `fisttp` is not a Pentium III instruction and stays `uc2_unimpl`; `fbld`/`fbstp` are lifted only if the Task 7 census lists them. Lifting of `fld fild fst fstp fist fistp fxch fadd faddp fiadd fsub fsubp fsubr fsubrp fisub fisubr fmul fmulp fimul fdiv fdivp fdivr fdivrp fidiv fidivr fchs fabs fsqrt frndint fscale fprem fprem1 fxtract fsin fcos fsincos fptan fpatan fyl2x fyl2xp1 f2xm1 fcom fcomp fcompp fucom fucomp fucompp ficom ficomp fcomi fcomip fucomi fucomip ftst fxam fld1 fldz fldpi fldl2e fldl2t fldlg2 fldln2 fnstsw fnstcw fldcw fnclex fninit fwait ffree fnstenv fldenv fnsave frstor fcmov*`.
  - `fldcw` → store `ctx->fcw` and `uc2_set_host_fcw`; arithmetic on `long double` so the host x87 applies the guest's precision and rounding control.
  - `fnstsw ax` composes FSW from `ctx->fsw` with TOP = `ctx->ftop`.

- [ ] **Step 1: Write failing tests:** for each arithmetic/compare op: inputs from `{0, -0, 1, -1, 0.5, 3, 1e-310 (denormal), 1e300, inf, -inf, NaN, π}` as f32/f64/m80/int16/int32 memory operands and ST(i); FCW precision 24/53/64-bit × all 4 rounding modes for `fadd fmul fdiv fsqrt fistp frndint`. Bit-exact compare (`fp_ulps = 0`) for all except transcendentals (`fp_ulps = 0` too, since both sides execute the same host instruction — keep 0 and only relax with a recorded reason). MSVC compare idiom test: `fld; fcomp [m]; fnstsw ax; test ah, 0x41; jnz` gives same branch.
- [ ] **Step 2: Run** `cargo test -p difftest --test x87` — Expected: FAIL.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** — Expected: PASS.
- [ ] **Step 5: Commit** `feat(xrecomp): lift x87 FPU with host extended precision`

### Task 14: SSE1 and MMX

**Files:**
- Create: `crates/xrecomp/src/lift/sse.rs`, `crates/xrecomp/src/lift/mmx.rs`
- Test: `crates/difftest/tests/sse_mmx.rs`

**Interfaces:**
- Produces: all SSE1 instructions (`movaps movups movss movlps movhps movlhps movhlps movmskps addps/ss subps/ss mulps/ss divps/ss sqrtps/ss rcpps/ss rsqrtps/ss maxps/ss minps/ss cmpps/ss comiss ucomiss andps andnps orps xorps shufps unpcklps unpckhps cvtpi2ps cvtsi2ss cvtps2pi cvttps2pi cvtss2si cvttss2si ldmxcsr stmxcsr prefetch* sfence movntps movntq maskmovq pshufw pextrw pinsrw pmovmskb pminub pmaxub pminsw pmaxsw pavgb pavgw psadbw pmulhuw`) via `<xmmintrin.h>` intrinsics on `ctx->xmm`, plus MMX (`movd movq pack* punpck* padd* psub* pmul* pand pandn por pxor pcmp* psll* psrl* psra* emms`) on `ctx->mm` via `<mmintrin.h>`-equivalent scalar C. `ldmxcsr` syncs host MXCSR. `rcpps/rsqrtps` use host instructions so results match bit-exactly.
  - MMX/x87 aliasing: MMX writes set `ftw` to all-valid and `ftop = 0`; `emms` sets `ftw` to empty. MMX register values are not mirrored into `st[]` (documented limitation; census shows whether any function mixes them — if any does, add a test and mirror).

- [ ] **Step 1: Write failing tests:** every listed instruction × register/memory forms × vectors including ±0, denormals, inf, NaN (quiet/signalling), max/min int; MXCSR with FTZ/DAZ on and off and all 4 rounding modes for conversions.
- [ ] **Step 2: Run** `cargo test -p difftest --test sse_mmx` — Expected: FAIL.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** — Expected: PASS.
- [ ] **Step 5: Commit** `feat(xrecomp): lift SSE1 and MMX`

### Task 15: Random-sequence fuzzing

**Files:**
- Create: `crates/difftest/src/fuzz.rs`
- Test: `crates/difftest/tests/fuzz.rs`

**Interfaces:**
- Produces: `pub fn random_cases(seed: u64, n: usize) -> Vec<Case>` — sequences of 1–8 instructions drawn from the mnemonics implemented in Tasks 10–14; operands from EAX/ECX/EDX/ESI/EDI/EBP (EBX reserved as memory base, never a destination; ESP only via push/pop with net-zero depth by appending matching pops) and `[ebx + disp8]`; division preceded by `xor edx, edx` and `or <divisor>, 1`.

- [ ] **Step 1: Write failing test** `fuzz.rs`: `run_cases(&random_cases(seed, 20_000))` is empty for `seed` from `$DIFFTEST_SEED` or `0xC0FFEE`; on failure print the seed and the shrunk case (drop instructions one at a time while it still mismatches).
- [ ] **Step 2: Run** `cargo test -p difftest --test fuzz --release` — Expected: FAIL (module missing).
- [ ] **Step 3: Implement**; fix every lifter bug the fuzzer finds by first adding the shrunk case to the matching family test file from Tasks 10–14.
- [ ] **Step 4: Run** with seeds `0xC0FFEE`, `1`, `2`, `3` — Expected: PASS.
- [ ] **Step 5: Commit** `test(difftest): random instruction-sequence fuzzing`

### Task 16: Emitter and `xrecomp lift`

**Files:**
- Create: `crates/xrecomp/src/emit.rs`; add `lift` subcommand to `main.rs`; `scripts/compile-check.sh`
- Test: `crates/xrecomp/tests/emit.rs`

**Interfaces:**
- Consumes: `discover`, `lift_function`, `census`, `Profile`.
- Produces:
  - `pub fn emit(p: &Program, cx: &LiftCtx, out: &Path, shard: usize) -> Result<EmitReport, EmitError>` writing `out/shard_NNNN.c` (`shard` functions each, default 500, each file starts with `#include <uc2rt/guest.h>` and forward declarations of every callee), `out/functions.c` (`const UC2FuncEntry uc2_func_table[]` sorted by address, `const uint32_t uc2_func_count`), `out/symbols.tsv` (`addr\tname`, names from profile else `f_xxxxxxxx`), `out/report.json` (`functions, blocks, instructions, unimpl: {mnemonic: count}, bad_decodes: [..]`).
  - `pub struct EmitReport { pub functions: usize, pub shards: usize, pub unimpl: BTreeMap<String, u64> }`
  - CLI: `xrecomp lift <path> -o <dir> [--hints <file>] [--check-ret] [--shard N]`; exit 0 when `unimpl` is empty, 3 otherwise (output still written).
  - `scripts/compile-check.sh <dir>`: compiles all shards in parallel (`xargs -P"$(nproc)"`) with the Global Constraints flags and `-I runtime/include`, links them with `functions.c` and `runtime/stub/stub_runtime.c` into `<dir>/uc2_game_check.so`, prints elapsed seconds; exit non-zero on any compiler error.

- [ ] **Step 1: Write failing test** `emit.rs`: a `TestImage` program with 1 203 tiny functions and `shard = 500` → 3 shard files; `functions.c` table strictly ascending; `symbols.tsv` uses a profile name for one function; `compile-check.sh` on the output exits 0.
- [ ] **Step 2: Run** `cargo test -p xrecomp --test emit` — Expected: FAIL.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** — Expected: PASS.
- [ ] **Step 5: Commit** `feat(xrecomp): sharded C emitter and lift command`

### Task 17: Full-game recompile check (M1 exit)

**Files:**
- Create: `crates/xrecomp/tests/real_full_lift.rs`, `docs/notes/m1-results.md`
- Modify: lifter modules for any instruction the census shows that Tasks 10–14 missed (each with its difftest case first).

**Interfaces:**
- Consumes: everything above.

- [ ] **Step 1: Write gated test** `real_full_lift.rs`: runs `xrecomp lift "$UC2_ISO" -o target/uc2-gen --check-ret` and `scripts/compile-check.sh target/uc2-gen`; asserts lift exit code 0 (`unimpl` empty), `bad_decodes` empty, compile-check exit 0. Output stays under `target/` (git-ignored; never committed).
- [ ] **Step 2: Run** `UC2_ISO=… cargo test -p xrecomp --test real_full_lift --release -- --ignored --nocapture` — Expected: FAIL initially, listing missing mnemonics or compile errors.
- [ ] **Step 3: Fix** each gap: add a difftest case for the missing instruction to the right family file, see it fail, implement, see it pass. Repeat until the gated test passes.
- [ ] **Step 4: Run** the whole suite: `cargo test --workspace --release`, the gated tests with `UC2_ISO`, `runtime/tests/run.sh`, launcher `ctest`. Expected: all PASS. Record in `docs/notes/m1-results.md`: function/block/instruction counts, shard count, `.so` size, compile time on this machine (24 cores), and any documented limitation hit (e.g. MMX/x87 mixing).
- [ ] **Step 5: Commit** `test: full UC2 recompile compiles cleanly (M1 complete)`
