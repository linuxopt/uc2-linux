pub mod callsites;
pub mod census;
pub mod checks;
pub mod discover;
pub mod eh;
pub mod emit;
pub mod identify;
pub mod image;
pub mod lift;
pub mod liveness;
pub mod profile;

/// The guest ABI version generated C is written for: `UC2RT_ABI_VERSION`
/// in `runtime/include/uc2rt/guest.h` (a test keeps them equal), written to
/// `report.json` as `abi_version`.
pub const UC2RT_ABI_VERSION: u32 = 5;

/// The one set of flags generated C is compiled with (difftest, the lift
/// tests, and `scripts/compile-check.sh` via `cflags.txt`).
pub const GENERATED_C_FLAGS: &[&str] = &[
    "-std=c11",
    "-O1",
    "-fPIC",
    "-fno-strict-aliasing",
    "-fwrapv",
    "-ffp-model=strict",
    "-mno-red-zone",
];
