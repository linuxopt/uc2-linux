use clap::{Parser, Subcommand};
use sha1::{Digest, Sha1};
use std::path::{Path, PathBuf};
use std::process::ExitCode;
use xrecomp::image::XbeImage;
use xrecomp::profile::{Profile, profiles_dir};

#[derive(Parser)]
#[command(name = "xrecomp", about = "Xbox static recompiler tools")]
struct Cli {
    #[command(subcommand)]
    cmd: Cmd,
}

#[derive(Subcommand)]
enum Cmd {
    /// Identify a disc image or folder and report whether a profile exists.
    Identify {
        /// Print a single JSON object on stdout.
        #[arg(long)]
        json: bool,
        path: PathBuf,
    },
    /// List the XBE's sections and linked library versions.
    Sections { path: PathBuf },
    /// Discover every function and basic block in a supported disc's XBE.
    Discover {
        path: PathBuf,
        /// Extra function entries: one hex address per line, `#` comments.
        #[arg(long)]
        hints: Option<PathBuf>,
        /// Write a JSON mnemonic census to this file.
        #[arg(long)]
        census: Option<PathBuf>,
    },
    /// Discover, lift and write the whole program as sharded C files.
    /// Exits 3 when some instructions are unimplemented (output is still
    /// written).
    Lift {
        path: PathBuf,
        /// Output directory (created if missing).
        #[arg(short, long)]
        out: PathBuf,
        /// Extra function entries: one hex address per line, `#` comments.
        #[arg(long)]
        hints: Option<PathBuf>,
        /// Check popped return addresses against the expected ones.
        #[arg(long)]
        check_ret: bool,
        /// Functions per shard file.
        #[arg(long, default_value_t = 500)]
        shard: usize,
        /// Trace entries into these functions (one hex address per line):
        /// a diagnostics build that logs each call through the runtime.
        #[arg(long)]
        trace: Option<PathBuf>,
    },
}

fn parse_hints(text: &str) -> Result<Vec<u32>, String> {
    text.lines()
        .map(|l| l.split('#').next().unwrap_or("").trim())
        .filter(|l| !l.is_empty())
        .map(|l| {
            let h = l
                .strip_prefix("0x")
                .or_else(|| l.strip_prefix("0X"))
                .unwrap_or(l);
            u32::from_str_radix(h, 16).map_err(|_| format!("bad hint address '{l}'"))
        })
        .collect()
}

/// Opens the disc, parses its XBE and loads the matching profile.
fn open_game(path: &Path) -> Result<(xbe::Xbe, Profile), String> {
    let fs = xdvdfs::open(path).map_err(|e| format!("{}: {e}", path.display()))?;
    let bytes = fs
        .read("default.xbe")
        .map_err(|e| format!("cannot read default.xbe: {e}"))?;
    let sha1: String = Sha1::digest(&bytes)
        .iter()
        .map(|b| format!("{b:02x}"))
        .collect();
    let x = xbe::Xbe::parse(bytes).map_err(|e| format!("default.xbe: {e}"))?;
    let profile = Profile::load_for(&sha1, &profiles_dir())
        .map_err(|e| e.to_string())?
        .ok_or_else(|| format!("no profile for XBE sha1 {sha1}"))?;
    Ok((x, profile))
}

fn read_hints(hints: Option<&Path>) -> Result<Vec<u32>, String> {
    match hints {
        Some(h) => {
            parse_hints(&std::fs::read_to_string(h).map_err(|e| format!("{}: {e}", h.display()))?)
        }
        None => Ok(Vec::new()),
    }
}

fn discover(path: &Path, hints: Option<&Path>, census: Option<&Path>) -> Result<(), String> {
    let (x, profile) = open_game(path)?;
    let hints = read_hints(hints)?;
    let img = XbeImage::new(&x, &profile);
    let p = xrecomp::discover::discover_excluding(
        &img,
        &profile.extra_entries,
        &hints,
        &profile.exclude_functions,
    );
    let blocks = p.functions.values().map(|f| f.blocks.len()).sum::<usize>();
    let insts = p
        .functions
        .values()
        .flat_map(|f| f.blocks.values())
        .map(|b| b.insts.len())
        .sum::<usize>();
    for a in &p.bad_decodes {
        eprintln!("bad decode at {a:#010x}");
    }
    println!(
        "functions={} blocks={blocks} instructions={insts} rejected_seeds={} bad_decodes={}",
        p.functions.len(),
        p.rejected_seeds,
        p.bad_decodes.len()
    );
    if let Some(c) = census {
        let json = serde_json::to_string_pretty(&xrecomp::census::census(&p)).expect("serialize");
        std::fs::write(c, json + "\n").map_err(|e| format!("{}: {e}", c.display()))?;
    }
    Ok(())
}

fn lift(
    path: &Path,
    out: &Path,
    hints: Option<&Path>,
    check_ret: bool,
    shard: usize,
    trace: Option<&Path>,
) -> Result<ExitCode, String> {
    let (x, mut profile) = open_game(path)?;
    let hints = read_hints(hints)?;
    for a in read_hints(trace)? {
        profile
            .functions
            .entry(a)
            .or_insert_with(|| xrecomp::profile::FuncInfo {
                name: format!("f_{a:08x}"),
                flags_live_out: false,
                hle: None,
                trace: false,
                hook: None,
                hook_exit: None,
            })
            .trace = true;
    }
    let img = XbeImage::new(&x, &profile);
    let (p, eh) =
        xrecomp::eh::discover_with_eh(&img, &profile.extra_entries, &hints, &profile.exclude_functions);
    let cx = xrecomp::lift::LiftCtx {
        kernel_thunk: xrecomp::image::Image::kernel_thunk(&img),
        kernel_slots: xrecomp::lift::kernel_slots_from_xbe(&x),
        profile: Some(&profile),
        check_ret,
        eh,
        ..Default::default()
    };
    let r = xrecomp::emit::emit(&p, &cx, out, shard).map_err(|e| e.to_string())?;
    let total: u64 = r.unimpl.values().sum();
    let unallowed: usize = r.unallowed.values().map(Vec::len).sum();
    println!(
        "functions={} shards={} unimpl={total} kinds={} unallowed_check_hits={unallowed} stale_allows={}",
        r.functions,
        r.shards,
        r.unimpl.len(),
        r.stale_allows.len()
    );
    for (check, addrs) in &r.unallowed {
        for a in addrs {
            eprintln!("check {check}: {a:#010x} (not allowlisted)");
        }
    }
    for (check, a) in &r.stale_allows {
        eprintln!("check {check}: allow entry {a:#010x} no longer hits");
    }
    Ok(if total == 0 {
        ExitCode::SUCCESS
    } else {
        ExitCode::from(3)
    })
}

fn main() -> ExitCode {
    match Cli::parse().cmd {
        Cmd::Identify { json, path } => {
            let id = xrecomp::identify::identify(&path);
            if json {
                println!("{}", serde_json::to_string(&id).expect("serialize"));
            } else if id.ok {
                println!(
                    "{} [{}] source={} sha1={} {}",
                    id.title.as_deref().unwrap_or("?"),
                    id.title_id.as_deref().unwrap_or("?"),
                    id.source.as_deref().unwrap_or("?"),
                    id.xbe_sha1.as_deref().unwrap_or("?"),
                    match &id.profile {
                        Some(p) => format!("supported ({p})"),
                        None => "unsupported (no profile)".into(),
                    }
                );
            } else {
                eprintln!("error: {}", id.error.as_deref().unwrap_or("unknown"));
            }
            ExitCode::from(match (id.ok, id.supported) {
                (true, true) => 0,
                (true, false) => 2,
                (false, _) => 1,
            })
        }
        Cmd::Sections { path } => {
            let fs = match xdvdfs::open(&path) {
                Ok(fs) => fs,
                Err(e) => {
                    eprintln!("error: {}: {e}", path.display());
                    return ExitCode::FAILURE;
                }
            };
            let x = match fs.read("default.xbe").map_err(|e| e.to_string()).and_then(|b| {
                xbe::Xbe::parse(b).map_err(|e| e.to_string())
            }) {
                Ok(x) => x,
                Err(e) => {
                    eprintln!("error: default.xbe: {e}");
                    return ExitCode::FAILURE;
                }
            };
            println!("{:<10} {:>10} {:>10} {:>10}", "section", "va", "end", "vsize");
            for s in &x.sections {
                println!("{:<10} 0x{:08x} 0x{:08x} 0x{:08x}", s.name, s.va, s.va + s.vsize, s.vsize);
            }
            for l in &x.libraries {
                println!("library {:<10} {}.{}.{}", l.name, l.major, l.minor, l.build);
            }
            ExitCode::SUCCESS
        }
        Cmd::Discover {
            path,
            hints,
            census,
        } => match discover(&path, hints.as_deref(), census.as_deref()) {
            Ok(()) => ExitCode::SUCCESS,
            Err(e) => {
                eprintln!("error: {e}");
                ExitCode::FAILURE
            }
        },
        Cmd::Lift {
            path,
            out,
            hints,
            check_ret,
            shard,
            trace,
        } => match lift(&path, &out, hints.as_deref(), check_ret, shard, trace.as_deref()) {
            Ok(c) => c,
            Err(e) => {
                eprintln!("error: {e}");
                ExitCode::FAILURE
            }
        },
    }
}
