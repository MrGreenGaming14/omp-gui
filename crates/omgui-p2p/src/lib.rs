mod agent_store;
mod auth;
mod client;
mod discovery;
mod history;
mod node;
mod peers_db;
mod projection;
mod protocols;
mod runner;
mod sessions;
mod source;
mod source_summary;
mod transport;
mod wire;

pub use auth::{GrantDirection, GrantInfo};
pub use client::{ClientResult, ClientSubmission};
pub use discovery::{Availability, NearbyPeer, NearbySource};
pub use history::{Checkpoint, EntryKind, FileTreeView, HistoryEntry, HistoryHash, HistoryRun, HistorySync, MAX_TREE_FILE_BYTES, ReplicaSet, TreeFile};
pub use history::model::is_portable_filename;
pub use omgui_settings::app::DEFAULT_PORT;
pub use omgui_trust::KeySource;
pub use node::{Endpoint, Node, NodeConfig, NodeEvent, NodeStatus, data_dir, local_protocols, resource_label};
pub use peers_db::{DiscoverySource, PeerInfo};
pub use protocols::agent::{AgentDecision, AgentDelivery, AgentDisposition, AgentReceipt, AgentReply, AgentReport, AgentRequest, AgentSubmission, CheckpointRef, DeliveryBody, ReportBody};
pub use protocols::extra::{AddedProtocol, NodeSlot, PeerHandler};
pub use protocols::folder::{FolderEntry, SharedFolder};
pub use protocols::session::{DriveOutcome, RemoteSession, RemoteView};
pub use runner::{Bid, EndAttempt, Handoff, InputPin, ManagedAssignment, Probe, ResumePoint, RunAttempt, RunPhase, RunState, RunnerExit, RunnerOp, RunnerProfile, RunnerWork, TaskSpec};
pub use sessions::{LocalSession, LocalTurn};
pub use source::SourceSummary;
pub use transport::{RelayConfig, Stream, TransportKind};

pub type NodeId = iroh::PublicKey;

use omgui_util::error::{Errc, Error};

pub(crate) fn protocol(msg: impl Into<String>) -> Error { Error::new(Errc::Protocol, msg) }

pub(crate) fn refused(msg: impl Into<String>) -> Error { Error::new(Errc::Rejected, msg) }
