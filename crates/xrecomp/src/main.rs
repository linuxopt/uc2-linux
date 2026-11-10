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

fn discover(path: &Path, hints: Option<&Path>, census: Option<&Path>) -> Result<(), String> {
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
    let hints = match hints {
        Some(h) => {
            parse_hints(&std::fs::read_to_string(h).map_err(|e| format!("{}: {e}", h.display()))?)?
        }
        None => Vec::new(),
    };
    let img = XbeImage::new(&x, &profile);
    let p = xrecomp::discover::discover(&img, &profile.extra_entries, &hints);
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
    }
}
