//! Jams (#781): a shared board per root session, saved agent graphs, and the pure scheduler that runs them.
//! No UI and no harness access here: `omgui-ui-tools` drives sessions and `omgui-ui-jam` draws.

pub mod board;
pub mod graph;
pub mod run;

/// Member id of the human user on every board.
pub const USER: &str = "user";
/// The channel every jam has, open to all members.
pub const MAIN: &str = "#main";
