//! `pulp-rs` binary entry point.
//!
//! This file is intentionally thin: parse flags with `clap`, pick the
//! right `cmd::*` dispatcher, map library errors to process exit codes
//! that match the C++ CLI.

use std::io;
use std::process::ExitCode;

use clap::{Parser, Subcommand};
use pulp_rs::cmd;
use pulp_rs::error::CliError;
use pulp_rs::help;

#[derive(Parser, Debug)]
#[command(
    // User-facing source builds produce `target/release/pulp`.
    // The C++ CLI is installed as `pulp-cpp` and is reached via the
    // fallthrough wrapper or the `PULP_USE_CPP=1` rollback.
    name = "pulp",
    about = "Pulp audio plugin framework CLI (Rust binary; C++ delegate is `pulp-cpp`)",
    disable_version_flag = true,
    disable_help_subcommand = true,
    // Prevent clap from printing its generated help banner when the
    // user invokes `pulp` with no args. The C++ CLI prints its own
    // usage banner and exits 0; we match that exactly by handling
    // `Option<Command>::None` in `real_main`.
    arg_required_else_help = false
)]
struct Cli {
    #[command(subcommand)]
    command: Option<Command>,
}

#[derive(Subcommand, Debug)]
enum Command {
    /// Print the usage banner and exit 0 — parity with C++ `pulp help`.
    Help,

    /// Print installed CLI + plugin versions, or `bump <component>`
    /// / `check [--with-bump-check]`.
    Version(PkgTailArgs),

    /// Environment diagnostics; Rust-native for `--versions --json`.
    Doctor(DoctorArgs),

    /// List checks with audio validate list, render offline and validate phase, group delay, latency, loudness, aliasing, sidebands and spectral differences.
    #[command(disable_help_flag = true)]
    Audio(PkgTailArgs),

    /// Run GPU probes or read GPU audio sessions. Delegates to C++.
    #[command(disable_help_flag = true)]
    Gpu(PkgTailArgs),

    /// Manage the `~/.pulp/projects.json` registry.
    Projects(ProjectsArgs),

    /// Per-project SDK pin: `pin`, `unpin`, `undo`.
    Project(ProjectArgs),

    /// File-enumerate VST3 / AU / AUv3 / CLAP / LV2 plug-in bundles
    /// without loading plug-ins or querying factories.
    Scan(ScanArgs),

    /// Read + write `~/.pulp/config.toml`.
    Config(ConfigArgs),

    /// Check for updates or install the CLI tools. Always uses the launcher, even with PULP_USE_CPP. Accepts --no-color. Project SDK pins stay unchanged.
    Upgrade(UpgradeArgs),

    /// Delegate to `shipyard pr`.
    Pr(PrArgs),

    /// Manage the Pulp SDK cache (`status`, `clean`, delegated install/listing).
    #[command(disable_help_flag = true)]
    Sdk(SdkArgs),

    /// Configure + build via `cmake`; watch/validate branches
    /// delegate to `pulp-cpp` when available.
    Build(BuildArgs),

    /// Run `ctest --output-on-failure`.
    Test(TestArgs),

    /// Print the targets and tests affected by the working diff.
    Affected(PkgTailArgs),

    /// Launch a standalone binary from the build tree.
    Run(RunArgs),

    /// Remove the `build/` directory.
    Clean,

    /// Print a short project-status summary.
    Status,

    /// Manage the `$PULP_HOME/cache/` directory.
    Cache(CacheArgs),

    /// Add a registry package to the project.
    Add(PkgTailArgs),

    /// Remove an installed package.
    Remove(PkgTailArgs),

    /// List installed packages (`--json` optional).
    List(PkgTailArgs),

    /// Fuzzy-search the package registry.
    Search(PkgTailArgs),

    /// Check / apply registry package upgrades.
    Update(PkgTailArgs),

    /// Recommend packages by description / file / alternative.
    Suggest(PkgTailArgs),

    /// Manage `[project].targets` in pulp.toml.
    Target(PkgTailArgs),

    /// Dependency audit: internal flags, or delegate to `tools/audit.py`.
    Audit(PkgTailArgs),

    /// Inspect and apply local Pulp package manifests. Delegates to C++.
    #[command(disable_help_flag = true)]
    Kit(PkgTailArgs),

    /// Validate and install data-only content packs. Delegates to C++.
    #[command(disable_help_flag = true)]
    Content(PkgTailArgs),

    /// Freeze a graph into a signed `.pulpbake` artifact, and verify one
    /// (`bake verify`). Delegates to the C++ `pulp-cpp` binary.
    #[command(disable_help_flag = true)]
    Bake(PkgTailArgs),

    /// Inspect and edit canonical timeline projects. Delegates to C++.
    #[command(disable_help_flag = true)]
    Seq(PkgTailArgs),

    /// Render a canonical timeline project to a WAV file. Delegates to C++.
    #[command(disable_help_flag = true)]
    Render(PkgTailArgs),

    /// Unified development loop: delegates live-watch workflows to
    /// `pulp-cpp`, with a Rust one-shot fallback.
    Dev(PkgTailArgs),

    /// Scaffold a new plugin project. The `--ci` non-interactive path
    /// is Rust-native; the interactive wizard delegates to `pulp-cpp`.
    #[command(disable_help_flag = true)]
    Create(PkgTailArgs),

    /// Local documentation reader: `index`, `search`, `open`, `show`,
    /// `check`, `build-site`, `build-api`.
    Docs(PkgTailArgs),

    /// Launch the design tool binary against a script; live-watch
    /// workflows delegate to `pulp-cpp` when available.
    Design(PkgTailArgs),

    /// Build or verify an imported UI source snapshot on the C++ delegate.
    Ui(PkgTailArgs),

    /// Manage third-party tools (`list`, `install`, `uninstall`, `path`,
    /// `run`, `doctor`). Archive installation delegates to `pulp-cpp`.
    Tool(PkgTailArgs),

    /// Canonical capability-control start/stop plus offline Perfetto query,
    /// fetch, doctor, and open. Legacy live query/snapshot/explain and raw
    /// Inspector discovery are rejected. Pairs with `/trace` and the
    /// canonical `pulp_trace_start` / `pulp_trace_stop` MCP tools.
    #[command(name = "trace")]
    Trace(PkgTailArgs),

    /// Manage `.pulp/identity.lock` — the committed pin of each
    /// plugin's AU 4CC, manufacturer code, AAX product code,
    /// optional VST3 FUID, and optional CLAP plugin id. See
    /// `docs/reference/identity-lock.md`.
    Identity(PkgTailArgs),
}

#[derive(Parser, Debug)]
#[command(name = "__control-broker-reconcile")]
struct ControlBrokerReconcileArgs {
    /// Separately staged broker payload from the verified release archive.
    #[arg(long)]
    broker: std::path::PathBuf,
    /// Separately staged broker-owned ordinary Standalone host.
    #[arg(long)]
    standalone_host: std::path::PathBuf,
    /// Signed capability sidecar for the staged Standalone host.
    #[arg(long)]
    standalone_manifest: std::path::PathBuf,
    /// Runtime library pinned beside the staged Standalone host.
    #[arg(long)]
    standalone_runtime: std::path::PathBuf,
    /// Explicitly accept a persistent service rooted outside `~/.pulp`.
    #[arg(long)]
    accept_custom_root: bool,
}

#[derive(clap::Args, Debug)]
struct PkgTailArgs {
    /// The full tail, parsed per-command so flag parity with the C++
    /// CLI stays byte-exact.
    #[arg(trailing_var_arg = true, allow_hyphen_values = true)]
    tail: Vec<String>,
}

#[derive(clap::Args, Debug)]
struct DoctorArgs {
    /// Report version mismatches without installing updates. Use `pulp upgrade --check-only` to check for a release.
    #[arg(long)]
    versions: bool,

    /// Emit JSON output instead of human-readable text.
    #[arg(long)]
    json: bool,

    /// Catch-all for flags / subcommands the Rust side doesn't
    /// declare (`--android`, `--ios`, `--fix`, `--ci`, `--dry-run`,
    /// `--scan-parents`). Kept as a trailing tail so `fallthrough`
    /// can forward the user's exact invocation to pulp-cpp without
    /// clap rejecting unknown flags at parse time.
    #[arg(trailing_var_arg = true, allow_hyphen_values = true)]
    tail: Vec<String>,
}

#[derive(clap::Args, Debug)]
struct ProjectsArgs {
    /// The subcommand word (`list`, `add`, `remove`, `prune`) plus
    /// any positional tail — e.g. `add /abs/path` or `remove
    /// /abs/path`.
    #[arg(trailing_var_arg = true, allow_hyphen_values = true)]
    tail: Vec<String>,

    /// Emit JSON instead of the human-readable table.
    #[arg(long)]
    json: bool,
}

#[derive(clap::Args, Debug)]
struct ProjectArgs {
    /// The subcommand word (`bump`, `undo`) plus any tail flags /
    /// positional arguments.
    #[arg(trailing_var_arg = true, allow_hyphen_values = true)]
    tail: Vec<String>,
}

#[derive(clap::Args, Debug)]
// Keep this visible flag list in sync with `cmd::scan::parse_args`.
#[command(
    after_help = "Flags:\n  --format <clap|vst3|au|auv3|lv2>, -f <fmt>\n      Restrict the filesystem inventory to one format.\n  --no-load\n      Compatibility no-op on Rust; Rust scan is already filesystem-only.\n\nNotes:\n  Names are filename-derived. Use `pulp-cpp scan` for rich PluginScanner\n  metadata when the C++ delegate is installed."
)]
struct ScanArgs {
    /// Scan options: `--format <fmt>`, `-f <fmt>`, or `--no-load`.
    #[arg(
        trailing_var_arg = true,
        allow_hyphen_values = true,
        value_name = "FLAGS"
    )]
    tail: Vec<String>,
}

#[derive(clap::Args, Debug)]
struct ConfigArgs {
    /// `list`, `get <section.key>`, or `set <section.key> <value>`.
    ///
    /// Parsed out of the positional tail so we can preserve the
    /// C++ `cmd_config.cpp` error text byte-for-byte. `clap` wouldn't
    /// hurt here, but the C++ surface is stable and the parity test
    /// greps these exact strings.
    #[arg(trailing_var_arg = true, allow_hyphen_values = true)]
    tail: Vec<String>,
}

// `UpgradeArgs` carries four independent action flags plus two
// overrides. clap-derive flattens everything into the struct; a
// state-machine refactor would force us to split `--json` across
// three separate sub-action enums. The C++ surface is stable and
// tested per flag, so suppress the pedantic lint per-site.
#[allow(clippy::struct_excessive_bools)]
#[derive(clap::Args, Debug)]
struct UpgradeArgs {
    /// Check for an update, using a fresh cache if available. Never install.
    #[arg(long)]
    check_only: bool,
    /// Report the migration hop. Use pulp-cpp upgrade --notes for the embedded index.
    #[arg(long)]
    notes: bool,
    /// Emit JSON output where applicable.
    #[arg(long)]
    json: bool,
    /// Verify the release and reserve the installation with .pulp-upgrade.lock before replacing the CLI tools. Run one updater at a time.
    #[arg(long)]
    install: bool,
    /// Override the version used in reports and migration notes.
    #[arg(long)]
    from: Option<String>,
    /// Use --to X.Y.Z to choose a release for --install or --notes. Release launchers require it for a downgrade, even with --from. Positional versions are rejected.
    #[arg(long, value_parser = clap::builder::NonEmptyStringValueParser::new())]
    to: Option<String>,
}

#[derive(clap::Args, Debug)]
struct PrArgs {
    /// Forwarded to `shipyard pr` after the Rust parser consumes
    /// `--native` and the Pulp-side `--workflow` selector.
    #[arg(trailing_var_arg = true, allow_hyphen_values = true)]
    tail: Vec<String>,
}

#[derive(clap::Args, Debug)]
struct SdkArgs {
    /// SDK subcommand and flags. `install` / `available` delegate to `pulp-cpp`.
    #[arg(trailing_var_arg = true, allow_hyphen_values = true)]
    tail: Vec<String>,
}

#[derive(clap::Args, Debug)]
struct BuildArgs {
    /// Flags forwarded to cmake / captured by `pulp build`'s parser.
    #[arg(trailing_var_arg = true, allow_hyphen_values = true)]
    tail: Vec<String>,
}

#[derive(clap::Args, Debug)]
struct TestArgs {
    /// Extra flags forwarded to `ctest`.
    #[arg(trailing_var_arg = true, allow_hyphen_values = true)]
    tail: Vec<String>,
}

#[derive(clap::Args, Debug)]
struct RunArgs {
    /// Target name + optional `-- args...` tail.
    #[arg(trailing_var_arg = true, allow_hyphen_values = true)]
    tail: Vec<String>,
}

#[derive(clap::Args, Debug)]
struct CacheArgs {
    /// Subcommand: `status`, `clean`, `fetch`, or empty for help.
    subcommand: Option<String>,
    /// Optional argument to the subcommand (e.g. fetch asset name).
    arg: Option<String>,
    /// Emit JSON output where supported.
    #[arg(long)]
    json: bool,
}

fn main() -> ExitCode {
    // Installer-only reconciliation must stay in the Rust binary even when a
    // user's environment enables the public C++ rollback lever. The legacy
    // binary does not implement this private command, and forwarding it would
    // silently bypass broker activation during an upgrade.
    if let Some(exit) = control_broker_reconcile_entrypoint() {
        return exit;
    }
    // A build-family command run with a CLI far older than the project it
    // runs in is re-run through the checkout's own CLI or refused, before
    // any dispatch (including the C++ rollback lever) can configure it.
    let argv: Vec<String> = std::env::args().skip(1).collect();
    if let Some(rc) = pulp_rs::stale_cli::preflight_system(&argv) {
        return ExitCode::from(u8::try_from(rc & 0xff).unwrap_or(1));
    }
    // Installers need the identity of this launcher even if rollback is
    // active or the native engine is missing.
    if matches!(argv.as_slice(), [flag] if flag == "--version" || flag == "-V") {
        println!("{}", pulp_rs::build_info::cli_version_string());
        return ExitCode::SUCCESS;
    }
    // A legacy engine can treat even an upgrade query as an install.
    // Keep the entire command, including help and parse errors, in Rust.
    if pulp_rs::stale_cli::first_command(&argv) != Some("upgrade")
        && std::env::var_os("PULP_USE_CPP").is_some_and(|v| !v.is_empty())
    {
        return force_cpp_fallthrough();
    }
    if std::env::args_os().nth(1).as_deref() == Some(std::ffi::OsStr::new("bench")) {
        return cpp_only_bench_fallthrough();
    }
    if std::env::args_os().nth(1).as_deref() == Some(std::ffi::OsStr::new("authority")) {
        return cpp_only_authority_fallthrough();
    }
    match real_main(&argv) {
        Ok(()) => ExitCode::SUCCESS,
        Err(code) => code,
    }
}

/// Delegate before startup services can perturb a quiet measurement or JSON output.
fn cpp_only_bench_fallthrough() -> ExitCode {
    let argv: Vec<String> = std::env::args().skip(1).collect();
    match pulp_rs::fallthrough::delegate_silent(&argv) {
        Ok(pulp_rs::fallthrough::Outcome::Delegated(rc)) => {
            ExitCode::from(u8::try_from(rc & 0xff).unwrap_or(2))
        }
        Ok(pulp_rs::fallthrough::Outcome::Disabled | pulp_rs::fallthrough::Outcome::NotFound) => {
            eprintln!("pulp: bench requires the installed pulp-cpp companion");
            ExitCode::from(2)
        }
        Err(error) => {
            eprintln!("pulp: bench delegation failed: {error}");
            ExitCode::from(2)
        }
    }
}

/// Delegate the C++-owned authority navigator before Rust startup services run.
/// This ordering is the side-effect boundary: authority cannot reconcile or
/// launch the optional broker even if future clap parsing recognizes it.
fn cpp_only_authority_fallthrough() -> ExitCode {
    let argv: Vec<String> = std::env::args().skip(1).collect();
    match pulp_rs::fallthrough::delegate_silent(&argv) {
        Ok(pulp_rs::fallthrough::Outcome::Delegated(rc)) => {
            ExitCode::from(u8::try_from(rc & 0xff).unwrap_or(1))
        }
        Ok(pulp_rs::fallthrough::Outcome::Disabled | pulp_rs::fallthrough::Outcome::NotFound) => {
            eprintln!("pulp: authority navigation requires the installed pulp-cpp companion");
            ExitCode::from(2)
        }
        Err(error) => {
            eprintln!("pulp: authority delegation failed: {error}");
            ExitCode::from(1)
        }
    }
}

/// Parse installer-only plumbing outside the public clap command enum. Keeping
/// this hook out of `Command` prevents it from entering the documented CLI,
/// slash-command, MCP-parity, and Vellum tooling inventories.
fn control_broker_reconcile_entrypoint() -> Option<ExitCode> {
    let mut argv = std::env::args_os();
    let program = argv.next()?;
    if argv.next().as_deref() != Some(std::ffi::OsStr::new("__control-broker-reconcile")) {
        return None;
    }
    let args =
        match ControlBrokerReconcileArgs::try_parse_from(std::iter::once(program).chain(argv)) {
            Ok(args) => args,
            Err(error) => {
                use clap::error::ErrorKind;
                let code = if matches!(
                    error.kind(),
                    ErrorKind::DisplayHelp | ErrorKind::DisplayVersion
                ) {
                    ExitCode::SUCCESS
                } else {
                    ExitCode::from(2)
                };
                let _ = error.print();
                return Some(code);
            }
        };
    Some(match reconcile_installer_control_broker(args) {
        Ok(()) => ExitCode::SUCCESS,
        Err(error) => map_err(&error),
    })
}

/// Honor `$PULP_USE_CPP=1` by exec'ing `pulp-cpp` with the user's
/// full argv (`std::env::args().skip(1)`). Returns a tool-use exit
/// code if the legacy binary isn't resolvable — the user needs a
/// clear "installation issue" message, not a silent no-op.
fn force_cpp_fallthrough() -> ExitCode {
    let argv: Vec<String> = std::env::args().skip(1).collect();
    let resolver = pulp_rs::fallthrough::SystemResolver;
    let spawner = pulp_rs::proc::SystemSpawner;
    match pulp_rs::fallthrough::delegate_with(&argv, &resolver, &spawner) {
        Ok(pulp_rs::fallthrough::Outcome::Delegated(rc)) => {
            ExitCode::from(u8::try_from(rc & 0xff).unwrap_or(1))
        }
        Ok(pulp_rs::fallthrough::Outcome::Disabled | pulp_rs::fallthrough::Outcome::NotFound) => {
            eprintln!(
                "pulp: PULP_USE_CPP=1 was set but pulp-cpp is not on PATH. \
                 Install the C++ binary or unset PULP_USE_CPP."
            );
            ExitCode::from(2)
        }
        Err(e) => {
            eprintln!("pulp: PULP_USE_CPP rollback failed: {e}");
            ExitCode::from(1)
        }
    }
}

fn reconcile_installer_control_broker(args: ControlBrokerReconcileArgs) -> Result<(), CliError> {
    let version = pulp_rs::build_info::cli_version_string();
    let plan = pulp_rs::install::InstallPlan::from_version(&version)?;
    let config =
        pulp_rs::install::control_broker_service_config_for_plan(&plan, args.accept_custom_root)?;
    pulp_rs::control_broker_service::verify_control_broker_payload(
        &args.broker,
        config.command_timeout,
    )
    .map_err(|error| {
        CliError::Other(format!(
            "control broker payload verification failed [{}]: {error}",
            error.code()
        ))
    })?;
    let result = pulp_rs::install::install_control_broker_path_with(
        &plan,
        &args.broker,
        &args.standalone_host,
        &args.standalone_manifest,
        &args.standalone_runtime,
        |_, rollback_binary| {
            pulp_rs::control_broker_service::reconcile_control_broker_service_transactional(
                &config,
                rollback_binary,
            )
            .map(|_| ())
            .map_err(|error| CliError::Other(error.to_string()))
        },
    )?;
    if result != pulp_rs::install::ControlBrokerInstall::NotPresent {
        println!("Control broker: reachable-unverified");
    }
    Ok(())
}

fn maybe_reconcile_control_broker_on_startup(argv: &[String]) -> Result<(), CliError> {
    if !cfg!(target_os = "macos") {
        return Ok(());
    }
    if !command_may_reconcile_control_broker(argv) {
        return Ok(());
    }
    let version = pulp_rs::build_info::cli_version_string();
    let plan = pulp_rs::install::InstallPlan::from_version(&version)?;
    let accept_custom_root = std::env::var("PULP_ACCEPT_CONTROL_BROKER_CUSTOM_INSTALL_ROOT")
        .ok()
        .as_deref()
        == Some("1");
    let config =
        pulp_rs::install::control_broker_service_config_for_plan(&plan, accept_custom_root)?;
    let broker = plan
        .self_path
        .parent()
        .map(|bin| bin.join(pulp_rs::install::control_broker_basename()));
    if broker.as_deref().is_some_and(std::path::Path::is_file) {
        let _ = pulp_rs::control_broker_service::bounded_lazy_start_control_broker_service(&config)
            .map_err(|error| {
                CliError::Other(format!(
                    "control broker activation failed [{}]: {error}",
                    error.code()
                ))
            })?;
        return Ok(());
    }

    let home = config.home.clone();
    let temporary = pulp_rs::install::private_temp_dir(&format!(
        "pulp-control-broker-transition-{}",
        std::process::id()
    ))?;
    let recovery = pulp_rs::install::recover_legacy_control_broker_once_with(
        &plan,
        &home,
        || {
            let archive = pulp_rs::install::fetch_and_extract(&plan, &temporary)?;
            if let Some(broker) = archive.new_control_broker.as_deref() {
                pulp_rs::control_broker_service::verify_control_broker_payload(
                    broker,
                    config.command_timeout,
                )
                .map_err(|error| {
                    CliError::Other(format!(
                        "control broker payload verification failed [{}]: {error}",
                        error.code()
                    ))
                })?;
            }
            Ok(archive)
        },
        |_, rollback_binary| {
            pulp_rs::control_broker_service::reconcile_control_broker_service_transactional(
                &config,
                rollback_binary,
            )
            .map(|_| ())
            .map_err(|error| {
                CliError::Other(format!(
                    "control broker activation failed [{}]: {error}",
                    error.code()
                ))
            })
        },
    );
    let _ = std::fs::remove_dir_all(&temporary);
    recovery.map(|_| ())
}

/// Keep diagnostic and installer-owned commands observational at process
/// startup. In particular, `status` and `doctor` may probe an existing carrier,
/// but must never install or start one as a side effect of observation.
fn command_may_reconcile_control_broker(argv: &[String]) -> bool {
    let mut words = pulp_rs::stale_cli::command_words(argv);
    if words.next() == Some("gpu") && words.next() == Some("sessions") {
        return false;
    }
    !matches!(
        pulp_rs::stale_cli::first_command(argv),
        None | Some(
            "__control-broker-reconcile" | "audio" | "doctor" | "help" | "status" | "upgrade"
        )
    )
}

fn parse_cli(argv: &[String]) -> Result<Cli, ExitCode> {
    if pulp_rs::stale_cli::first_command(argv) != Some("upgrade") {
        return Cli::try_parse().map_err(|error| clap_exit_code(&error));
    }
    // Keep clap errors local too. The general parser can delegate unknown arguments.
    let words = std::iter::once("pulp").chain(pulp_rs::stale_cli::command_words(argv));
    Cli::try_parse_from(words).map_err(|error| {
        let code = if error.use_stderr() { 2 } else { 0 };
        let _ = error.print();
        ExitCode::from(code)
    })
}

// The subcommand dispatch match is naturally linear — each arm is
// five to eight lines of clap-to-library shim. Splitting into
// per-command helpers would double the file with no readability win.
#[allow(clippy::too_many_lines)]
fn real_main(argv: &[String]) -> Result<(), ExitCode> {
    let cli = parse_cli(argv)?;

    if let Err(error) = maybe_reconcile_control_broker_on_startup(argv) {
        eprintln!(
            "pulp: warning: {error}. The optional local broker remains health-only; retry with `pulp upgrade --install --to {}` or run `pulp doctor --only 'Control broker'`.",
            pulp_rs::build_info::cli_version_string()
        );
    }

    let stdout = io::stdout();
    let mut out = stdout.lock();

    // Bare invocation — parity with C++ `pulp` (no args). The C++
    // CLI prints the usage banner and exits 0.
    let Some(command) = cli.command else {
        return match help::write_usage(&mut out) {
            Ok(()) => Ok(()),
            Err(e) => Err(map_err(&e)),
        };
    };

    match command {
        Command::Help => cmd::help::run(&mut out).map_err(|e| map_err(&e)),
        Command::Version(args) => {
            let parsed = match cmd::version::parse(&args.tail) {
                Ok(c) => c,
                Err(CliError::BadUsage(msg)) => {
                    eprintln!("{msg}");
                    eprintln!("{}", cmd::version::usage_hint());
                    return Err(ExitCode::from(2));
                }
                Err(other) => return Err(map_err(&other)),
            };
            map_exit(cmd::version::run_system(&parsed, &mut out))
        }
        Command::Doctor(args) => {
            if args.tail.first().is_some_and(|arg| arg == "gpu") {
                return delegate_gpu_doctor();
            }
            cmd::doctor::run(args.versions, args.json, &mut out).map_err(|e| map_err(&e))
        }
        Command::Projects(args) => {
            // With `trailing_var_arg`, clap's own `--json` flag is
            // only recognized BEFORE the first positional. Sweep it
            // out of the tail so users can type it in either spot.
            let mut json = args.json;
            let tail: Vec<String> = args
                .tail
                .into_iter()
                .filter(|a| {
                    if a == "--json" {
                        json = true;
                        false
                    } else {
                        true
                    }
                })
                .collect();
            // Treat `pulp-rs projects` with no subcommand as `list`.
            let list_fallback = vec!["list".to_owned()];
            let effective: &[String] = if tail.is_empty() {
                &list_fallback
            } else {
                &tail
            };
            let sub = cmd::projects::parse_sub(effective).map_err(|e| {
                if let CliError::BadUsage(msg) = e {
                    eprintln!("{msg}");
                } else {
                    eprintln!("pulp-rs projects: unknown subcommand");
                    eprintln!("  supported: list, add, remove, prune (ls/rm aliases accepted)");
                }
                ExitCode::from(2)
            })?;
            cmd::projects::run(sub, json, &mut out).map_err(|e| map_err(&e))
        }
        Command::Project(args) => {
            let sub = cmd::project::parse_sub(&args.tail).map_err(|e| match e {
                CliError::UnknownSubcommand => {
                    eprintln!("pulp-rs project: unknown subcommand");
                    eprintln!("  supported: pin, bump, unpin, undo, help");
                    ExitCode::from(2)
                }
                CliError::BadUsage(msg) => {
                    eprintln!("{msg}");
                    ExitCode::from(2)
                }
                other => {
                    eprintln!("pulp-rs project: {other}");
                    ExitCode::from(2)
                }
            })?;
            map_exit(cmd::project::run(sub, &mut out))
        }
        Command::Scan(args) => {
            let parsed = cmd::scan::parse_args(&args.tail).map_err(|e| {
                eprintln!("{e}");
                ExitCode::from(2)
            })?;
            cmd::scan::run(&parsed, &mut out).map_err(|e| map_err(&e))
        }
        Command::Config(args) => {
            let sub = cmd::config::parse_sub(&args.tail).map_err(|e| match e {
                CliError::UnknownSubcommand => {
                    eprintln!("Unknown config subcommand");
                    eprintln!("  supported: get, set, list");
                    ExitCode::from(2)
                }
                other => {
                    eprintln!("pulp-rs config: {other}");
                    ExitCode::from(2)
                }
            })?;
            // `Sub::Help` needs no config-path resolution. Route it
            // directly so `pulp-rs config` works even in a CI
            // sandbox where `$HOME` is unset.
            if matches!(sub, cmd::config::Sub::Help) {
                cmd::config::run_with_path(sub, std::path::Path::new(""), &mut out)
                    .map_err(|e| map_err(&e))
            } else {
                cmd::config::run(sub, &mut out).map_err(|e| map_err(&e))
            }
        }
        Command::Upgrade(args) => {
            let mut ua = cmd::upgrade::UpgradeArgs {
                check_only: args.check_only,
                notes: args.notes,
                json: args.json,
                install: args.install,
                from_override: args.from,
                to_override: args.to,
                force_refresh: false,
            };
            // With no action flag, check for a new release immediately.
            // Only --install can request replacement.
            if !ua.check_only && !ua.notes && !ua.install {
                ua.check_only = true;
                ua.force_refresh = true;
            }
            cmd::upgrade::run(&ua, &mut out).map_err(|e| map_err(&e))
        }
        Command::Pr(args) => {
            let parsed = cmd::pr::parse_args(&args.tail);
            let cwd = std::env::current_dir().ok();
            let root = cwd
                .as_deref()
                .and_then(pulp_rs::project::resolve)
                .map(|p| p.root);
            map_exit(cmd::pr::run(&parsed, root.as_deref(), &mut out))
        }
        Command::Sdk(args) => {
            let parsed = cmd::sdk::parse_args(&args.tail).map_err(|e| match e {
                CliError::UnknownSubcommand => {
                    eprintln!("pulp-rs sdk: unknown subcommand");
                    ExitCode::from(2)
                }
                CliError::BadUsage(msg) => {
                    eprintln!("{msg}");
                    ExitCode::from(2)
                }
                other => {
                    eprintln!("pulp-rs sdk: {other}");
                    ExitCode::from(2)
                }
            })?;
            map_exit(cmd::sdk::run_with_tail_exit(
                parsed.sub,
                parsed.json,
                &args.tail,
                &mut out,
            ))
        }
        Command::Build(args) => {
            let parsed = cmd::orchestrate::parse_build_args(&args.tail);
            let cwd = read_cwd()?;
            let spawner = pulp_rs::proc::SystemSpawner;
            map_exit(cmd::orchestrate::build(&cwd, &parsed, &spawner, &mut out))
        }
        Command::Test(args) => {
            let cwd = read_cwd()?;
            let spawner = pulp_rs::proc::SystemSpawner;
            map_exit(cmd::orchestrate::test(&cwd, &args.tail, &spawner, &mut out))
        }
        Command::Run(args) => {
            let parsed = cmd::orchestrate::parse_run_args(&args.tail);
            let cwd = read_cwd()?;
            let spawner = pulp_rs::proc::SystemSpawner;
            map_exit(cmd::orchestrate::run_cmd(&cwd, &parsed, &spawner, &mut out))
        }
        Command::Clean => {
            let cwd = read_cwd()?;
            cmd::orchestrate::clean(&cwd, &mut out).map_err(|e| map_err(&e))
        }
        Command::Status => {
            let cwd = read_cwd()?;
            cmd::orchestrate::status(&cwd, &mut out).map_err(|e| map_err(&e))
        }
        Command::Cache(args) => {
            let mut slice: Vec<String> = args.subcommand.clone().into_iter().collect();
            if let Some(ref a) = args.arg {
                slice.push(a.clone());
            }
            let sub = cmd::orchestrate::parse_cache_sub(&slice).map_err(|e| {
                match e {
                    CliError::UnknownSubcommand => eprintln!("pulp-rs cache: unknown subcommand"),
                    CliError::BadUsage(msg) => eprintln!("{msg}"),
                    other => eprintln!("pulp-rs cache: {other}"),
                }
                ExitCode::from(2)
            })?;
            cmd::orchestrate::cache(&sub, args.json, &mut out).map_err(|e| map_err(&e))
        }
        Command::Add(args) => {
            let parsed = cmd::pkg::parse_add_args(&args.tail);
            map_exit(cmd::pkg::run_add(&parsed, &mut out))
        }
        Command::Remove(args) => map_exit(cmd::pkg::run_remove(&args.tail, &mut out)),
        Command::List(args) => {
            let json = args.tail.iter().any(|a| a == "--json");
            cmd::pkg::run_list(json, &mut out).map_err(|e| map_err(&e))
        }
        Command::Search(args) => {
            if args
                .tail
                .iter()
                .any(|a| a == "--refresh" || a == "--allow-unsigned-registry")
            {
                let mut argv = vec!["search".to_owned()];
                argv.extend(args.tail);
                return map_exit(pulp_rs::fallthrough::delegate_or_stub(
                    &argv,
                    "pulp search --refresh / --allow-unsigned-registry is implemented by the C++ delegate. Build/install pulp-cpp to use the remote registry.",
                ));
            }
            let parsed = cmd::pkg::parse_search_args(&args.tail).map_err(|e| {
                eprintln!("{e}");
                ExitCode::from(2)
            })?;
            cmd::pkg::run_search(&parsed, &mut out).map_err(|e| map_err(&e))
        }
        Command::Update(args) => map_exit(cmd::pkg::run_update(&args.tail, &mut out)),
        Command::Suggest(args) => {
            let parsed = cmd::pkg::parse_suggest_args(&args.tail).map_err(|e| {
                eprintln!("{e}");
                ExitCode::from(2)
            })?;
            map_exit(cmd::pkg::run_suggest(&parsed, &mut out))
        }
        Command::Target(args) => {
            let sub = cmd::pkg::parse_target_sub(&args.tail);
            map_exit(cmd::pkg::run_target(&sub, &mut out))
        }
        Command::Audit(args) => {
            let (flags, rest) = cmd::audit::parse_args(&args.tail);
            let spawner = pulp_rs::proc::SystemSpawner;
            map_exit(cmd::audit::run(flags, &rest, &spawner, &mut out))
        }
        Command::Kit(args) => {
            let mut argv = vec!["kit".to_owned()];
            argv.extend(args.tail);
            map_exit(pulp_rs::fallthrough::delegate_or_stub(
                &argv,
                "pulp kit is implemented by the C++ delegate. Build/install pulp-cpp to use it.",
            ))
        }
        Command::Audio(args) => {
            let mut argv = vec!["audio".to_owned()];
            argv.extend(args.tail);
            map_exit(pulp_rs::fallthrough::delegate_or_stub(
                &argv,
                "Install pulp-cpp alongside pulp to render or analyze audio.",
            ))
        }
        Command::Gpu(args) => {
            let mut argv = vec!["gpu".to_owned()];
            argv.extend(args.tail);
            map_exit(pulp_rs::fallthrough::delegate_or_stub(
                &argv,
                "pulp gpu is implemented by the C++ delegate. Build/install pulp-cpp to run GPU evidence probes.",
            ))
        }
        Command::Content(args) => {
            let mut argv = vec!["content".to_owned()];
            argv.extend(args.tail);
            map_exit(pulp_rs::fallthrough::delegate_or_stub(
                &argv,
                "pulp content is implemented by the C++ delegate. Build/install pulp-cpp to use it.",
            ))
        }
        Command::Bake(args) => {
            let mut argv = vec!["bake".to_owned()];
            argv.extend(args.tail);
            map_exit(pulp_rs::fallthrough::delegate_or_stub(
                &argv,
                "pulp bake is implemented by the C++ delegate. Build/install pulp-cpp to use it.",
            ))
        }
        Command::Seq(args) => {
            let mut argv = vec!["seq".to_owned()];
            argv.extend(args.tail);
            map_exit(pulp_rs::fallthrough::delegate_or_stub(
                &argv,
                "pulp seq is implemented by the C++ delegate. Build/install pulp-cpp to use it.",
            ))
        }
        Command::Render(args) => {
            let mut argv = vec!["render".to_owned()];
            argv.extend(args.tail);
            map_exit(pulp_rs::fallthrough::delegate_or_stub(
                &argv,
                "pulp render is implemented by the C++ delegate. Build/install pulp-cpp to use it.",
            ))
        }
        Command::Affected(args) => {
            let cwd = read_cwd()?;
            let spawner = pulp_rs::proc::SystemSpawner;
            map_exit(cmd::affected::run_cmd(&cwd, &args.tail, &spawner, &mut out))
        }
        Command::Dev(args) => {
            let parsed = cmd::dev::parse_args(&args.tail);
            let cwd = read_cwd()?;
            let spawner = pulp_rs::proc::SystemSpawner;
            map_exit(cmd::dev::run(&cwd, &parsed, &spawner, &mut out))
        }
        Command::Create(args) => {
            let parsed = cmd::create::parse_args(&args.tail);
            let cwd = read_cwd()?;
            if cmd::create::template_points_to_local_package(&cwd, &parsed) {
                let mut argv = vec!["create".to_owned()];
                argv.extend(args.tail);
                return map_exit(pulp_rs::fallthrough::delegate_or_stub(
                    &argv,
                    "package-backed templates are implemented by the C++ delegate. Build/install pulp-cpp to use them.",
                ));
            }
            map_exit(cmd::create::run(&cwd, &parsed, &mut out))
        }
        Command::Docs(args) => {
            let sub = cmd::docs::parse_sub(&args.tail).map_err(|e| match e {
                CliError::UnknownSubcommand => {
                    eprintln!("Unknown docs subcommand");
                    ExitCode::from(2)
                }
                CliError::BadUsage(msg) => {
                    eprintln!("{msg}");
                    ExitCode::from(2)
                }
                other => {
                    eprintln!("pulp-rs docs: {other}");
                    ExitCode::from(2)
                }
            })?;
            let cwd = read_cwd()?;
            let spawner = pulp_rs::proc::SystemSpawner;
            map_exit(cmd::docs::run(&cwd, &sub, &spawner, &mut out))
        }
        Command::Design(args) => {
            let parsed = cmd::design::parse_args(&args.tail);
            let cwd = read_cwd()?;
            let spawner = pulp_rs::proc::SystemSpawner;
            map_exit(cmd::design::run(&cwd, &parsed, &spawner, &mut out))
        }
        Command::Ui(args) => {
            let mut argv = vec!["ui".to_owned()];
            argv.extend(args.tail);
            map_exit(pulp_rs::fallthrough::delegate_or_stub(
                &argv,
                "pulp ui is implemented by the C++ delegate. Build/install pulp-cpp to use it.",
            ))
        }
        Command::Tool(args) => {
            let sub = cmd::tool::parse_sub(&args.tail).map_err(|e| match e {
                CliError::UnknownSubcommand => {
                    eprintln!("pulp-rs tool: unknown subcommand");
                    ExitCode::from(2)
                }
                CliError::BadUsage(msg) => {
                    eprintln!("{msg}");
                    ExitCode::from(2)
                }
                other => {
                    eprintln!("pulp-rs tool: {other}");
                    ExitCode::from(2)
                }
            })?;
            let spawner = pulp_rs::proc::SystemSpawner;
            map_exit(cmd::tool::run(&sub, &spawner, &mut out))
        }
        Command::Identity(args) => {
            let parsed = cmd::identity::parse(&args.tail).map_err(|e| match e {
                CliError::BadUsage(msg) => {
                    eprintln!("{msg}");
                    ExitCode::from(2)
                }
                other => {
                    eprintln!("pulp identity: {other}");
                    ExitCode::from(2)
                }
            })?;
            let cwd = read_cwd()?;
            let Some(root) = pulp_rs::project::resolve(&cwd).map(|p| p.root) else {
                eprintln!("pulp identity: not in a Pulp project directory");
                return Err(ExitCode::from(1));
            };
            let cmake = root.join("CMakeLists.txt");
            map_exit(cmd::identity::run(&root, &cmake, &parsed, &mut out))
        }
        Command::Trace(args) => {
            let (sub, flags) = cmd::trace::parse(&args.tail).map_err(|e| match e {
                CliError::UnknownSubcommand => {
                    eprintln!("pulp trace: unknown subcommand");
                    eprintln!("  supported: start, stop, gpu-startup, gpu-health, gpu-probe, query, doctor, fetch, open");
                    ExitCode::from(2)
                }
                CliError::BadUsage(msg) => {
                    eprintln!("{msg}");
                    ExitCode::from(2)
                }
                other => {
                    eprintln!("pulp trace: {other}");
                    ExitCode::from(2)
                }
            })?;
            let talker = cmd::trace::SystemInspector;
            match cmd::trace::dispatch(&sub, &flags, &talker, &mut out) {
                Ok(cmd::trace::TraceCommandStatus::Success) => Ok(()),
                Ok(cmd::trace::TraceCommandStatus::Failed) => Err(ExitCode::from(1)),
                Ok(cmd::trace::TraceCommandStatus::Unavailable) => Err(ExitCode::from(2)),
                Err(error) => Err(map_err(&error)),
            }
        }
    }
}

#[cfg(test)]
mod control_broker_startup_tests {
    use clap::Parser;

    use super::command_may_reconcile_control_broker;

    #[test]
    fn observational_and_installer_owned_commands_do_not_reconcile() {
        let sessions = ["--no-color", "gpu", "sessions", "--json"].map(str::to_owned);
        assert!(!command_may_reconcile_control_broker(&sessions));
        for command in [
            None,
            Some("__control-broker-reconcile"),
            Some("doctor"),
            Some("audio"),
            Some("help"),
            Some("status"),
            Some("upgrade"),
        ] {
            let args: Vec<_> = command.into_iter().map(str::to_owned).collect();
            assert!(!command_may_reconcile_control_broker(&args));
            let mut prefixed = vec!["--no-color".to_owned(); 2];
            prefixed.extend(args);
            assert!(!command_may_reconcile_control_broker(&prefixed));
        }
    }

    #[test]
    fn operational_commands_may_reconcile() {
        for command in ["build", "run", "test"] {
            assert!(command_may_reconcile_control_broker(&[command.to_owned()]));
            assert!(command_may_reconcile_control_broker(&[
                "--no-color".to_owned(),
                command.to_owned()
            ]));
        }
    }

    #[test]
    fn installer_reconcile_arguments_remain_strict_and_private() {
        let parsed = super::ControlBrokerReconcileArgs::try_parse_from([
            "__control-broker-reconcile",
            "--broker",
            "/tmp/staged-broker",
            "--standalone-host",
            "/tmp/staged-host",
            "--standalone-manifest",
            "/tmp/staged-manifest",
            "--standalone-runtime",
            "/tmp/staged-runtime",
            "--accept-custom-root",
        ])
        .expect("valid installer arguments");
        assert_eq!(parsed.broker, std::path::Path::new("/tmp/staged-broker"));
        assert_eq!(
            parsed.standalone_host,
            std::path::Path::new("/tmp/staged-host")
        );
        assert_eq!(
            parsed.standalone_runtime,
            std::path::Path::new("/tmp/staged-runtime")
        );
        assert!(parsed.accept_custom_root);
        assert!(
            super::ControlBrokerReconcileArgs::try_parse_from(["__control-broker-reconcile"])
                .is_err()
        );
    }
}

/// Read the current working directory, mapping errors to exit code 1.
fn read_cwd() -> Result<std::path::PathBuf, ExitCode> {
    std::env::current_dir().map_err(|e| {
        eprintln!("pulp-rs: could not read cwd: {e}");
        ExitCode::from(1)
    })
}

/// Map a `pulp_rs::Result<i32>` return (child exit code + error) to a
/// `Result<(), ExitCode>`. Child exit 0 is success; non-zero is
/// surfaced as the matching `ExitCode`.
fn map_exit(res: pulp_rs::error::Result<i32>) -> Result<(), ExitCode> {
    match res {
        Ok(0) => Ok(()),
        Ok(code) => Err(ExitCode::from(u8::try_from(code).unwrap_or(1))),
        Err(e) => Err(map_err(&e)),
    }
}

/// Keep the GPU diagnostic on the installed C++ companion, which owns Dawn,
/// Skia, and the typed evidence contract. The silent delegation path prevents
/// `PULP_DEBUG` wrapper text from contaminating machine-readable diagnostics.
fn delegate_gpu_doctor() -> Result<(), ExitCode> {
    let argv = pulp_rs::fallthrough::current_argv_tail();
    match pulp_rs::fallthrough::delegate_silent(&argv) {
        Ok(pulp_rs::fallthrough::Outcome::Delegated(0)) => Ok(()),
        Ok(pulp_rs::fallthrough::Outcome::Delegated(code)) => {
            Err(ExitCode::from(u8::try_from(code & 0xff).unwrap_or(1)))
        }
        Ok(pulp_rs::fallthrough::Outcome::Disabled | pulp_rs::fallthrough::Outcome::NotFound) => {
            eprintln!("pulp: doctor gpu requires the installed pulp-cpp companion");
            Err(ExitCode::from(2))
        }
        Err(error) => {
            eprintln!("pulp: doctor gpu delegation failed: {error}");
            Err(ExitCode::from(1))
        }
    }
}

/// Map a `CliError` to the exit code the C++ CLI would use for the
/// same situation. Keeps bad-usage (exit 2) separate from runtime
/// failures (exit 1), which the parity tests rely on.
fn map_err(err: &CliError) -> ExitCode {
    match err {
        CliError::UnknownSubcommand | CliError::BadUsage(_) => {
            eprintln!("pulp-rs: {err}");
            ExitCode::from(2)
        }
        _ => {
            eprintln!("pulp-rs: {err}");
            ExitCode::from(1)
        }
    }
}

fn clap_exit_code(err: &clap::error::Error) -> ExitCode {
    use clap::error::ErrorKind;
    match err.kind() {
        ErrorKind::InvalidSubcommand | ErrorKind::UnknownArgument => {
            // Commands the Rust dispatch doesn't declare (`ship`,
            // `validate`, `host`, `inspect`, `import-design`,
            // `export-tokens`, `design-debug`, plus any future
            // C++-only subcommand) must still work for users and the
            // Pulp Claude plugin. Route them through pulp-cpp when
            // available before falling back to the fuzzy suggester.
            let argv: Vec<String> = std::env::args().skip(1).collect();
            let outcome = pulp_rs::fallthrough::delegate(&argv);
            if let Ok(pulp_rs::fallthrough::Outcome::Delegated(rc)) = outcome {
                return ExitCode::from(u8::try_from(rc & 0xff).unwrap_or(1));
            }
            let delegation_disabled =
                matches!(outcome, Ok(pulp_rs::fallthrough::Outcome::Disabled));

            // No pulp-cpp on PATH (or fallthrough disabled). A
            // command the CLI itself lists gets the missing-delegate
            // diagnostic below; anything else matches the C++ CLI's
            // fuzzy suggester: print "Unknown command:
            // …\nDid you mean: pulp <closest>?" so a user who
            // typed `buld` gets pointed at `build`. Falls back to
            // `Run `pulp help` for usage` when no candidate is
            // within the distance-3 threshold (C++ uses the same
            // inclusive bound in `pulp_cli.cpp`).
            //
            // Exit code mirrors the C++ CLI: 1 for unknown-command
            // (parity with `pulp xyz` → `Unknown command: xyz` +
            // exit 1). `clap` defaults to 2 for every parse error; we
            // override here so parity tests can grep for `exit 1`.
            extract_typed_token(err).map_or_else(
                || {
                    eprintln!("unknown subcommand");
                    ExitCode::from(2)
                },
                |typed| {
                    // A command the banner lists is spelled correctly
                    // by definition, so the fuzzy suggester would
                    // answer with the very command that just failed.
                    // Report the unreachable delegate instead.
                    if help::is_known_command(&typed) {
                        eprint!("{}", delegate_unavailable_hint(&typed, delegation_disabled));
                        return ExitCode::from(1);
                    }
                    let hint = help::suggest_hint(&typed, "pulp", 3);
                    eprint!("{hint}");
                    ExitCode::from(1)
                },
            )
        }
        ErrorKind::DisplayHelp | ErrorKind::DisplayVersion => {
            let _ = err.print();
            ExitCode::SUCCESS
        }
        _ => {
            let _ = err.print();
            ExitCode::from(2)
        }
    }
}

/// Render the "delegate binary unavailable" diagnostic for a known
/// command, resolving the sibling path the delegate was expected at.
fn delegate_unavailable_hint(typed: &str, disabled: bool) -> String {
    let program = pulp_rs::fallthrough::configured_cpp_binary();
    // Resolved from the configured name rather than
    // `install::sibling_cpp_path`, so a `PULP_RS_CPP_BINARY` override
    // is reported at the path actually probed.
    let searched = pulp_rs::install::current_executable_path()
        .ok()
        .and_then(|exe| exe.parent().map(|dir| dir.join(&program)));
    pulp_rs::fallthrough::delegate_unavailable_hint(
        typed,
        "pulp",
        &program,
        searched.as_deref(),
        disabled,
    )
}

/// Pluck the typo'd token out of a clap error. clap's public API
/// doesn't expose the offending arg directly, so we read it out of
/// `ContextKind::InvalidArg` / `ContextKind::InvalidSubcommand`. When
/// the error doesn't carry a recognisable token we return `None`
/// and the caller falls back to the generic message.
fn extract_typed_token(err: &clap::error::Error) -> Option<String> {
    use clap::error::ContextKind;
    use clap::error::ContextValue;

    let kinds = [ContextKind::InvalidSubcommand, ContextKind::InvalidArg];
    for kind in kinds {
        if let Some(v) = err.get(kind) {
            match v {
                ContextValue::String(s) => return Some(s.clone()),
                ContextValue::Strings(v) if !v.is_empty() => return Some(v[0].clone()),
                _ => {}
            }
        }
    }
    None
}
