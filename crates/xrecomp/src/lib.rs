pub mod census;
pub mod checks;
pub mod discover;
pub mod emit;
pub mod identify;
pub mod image;
pub mod lift;
pub mod liveness;
pub mod profile;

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
