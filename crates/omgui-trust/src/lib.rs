mod key;
mod scope;
mod store;
mod token;

#[cfg(test)]
mod tests;

pub use key::{Challenge, KeySource, NodeIdentity, Proof, PublicKey, load_app_identity, prove};
pub use scope::{Action, FILE_TREE_PREFIX, Request, Resource, Scope, SessionFacts, Target, is_file_tree, turn_of};
pub use store::{GrantSpec, GrantStore, IssuedGrant, IssuedRecord, Narrowing, ReceivedGrant};
pub use token::{GrantId, Link, VerifiedGrant};

pub const DEFAULT_TTL_MS: i64 = 10 * 60_000;

pub(crate) fn denied<T>(msg: impl Into<String>) -> omgui_util::error::Result<T> { omgui_util::error::fail(omgui_util::error::Errc::PermissionDenied, msg) }
