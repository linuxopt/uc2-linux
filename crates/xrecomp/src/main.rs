use clap::{Parser, Subcommand};
use std::path::PathBuf;
use std::process::ExitCode;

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
    }
}
