//! Rust side of the C++/Rust interop suite. `loa_interop_tests` (C++) runs
//! this binary: one-shot subcommands write or read files with the Rust crates,
//! `peer` runs a Rust `loa_p2p::Node` driven by line commands on stdin,
//! `mcp-*` runs the Rust MCP client and servers, and `quic-*` runs the QUIC
//! transport and the relay path.

mod files;
mod mcp;
mod peer;
mod quic;

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let Some((command, rest)) = args.split_first() else {
        eprintln!("usage: loa-interop <command> [args..]");
        std::process::exit(2);
    };
    if command == "peer" {
        peer::run(rest);
    } else if command.starts_with("mcp-") {
        mcp::run(command, rest);
    } else if command.starts_with("quic-") {
        quic::run(command, rest);
    } else {
        files::run(command, rest);
    }
}
