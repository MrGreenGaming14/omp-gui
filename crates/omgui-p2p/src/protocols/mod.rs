pub mod agent;
pub(crate) mod attachments;
pub mod control;
pub mod extra;
pub mod folder;
pub(crate) mod history;
pub mod session;

use crate::NodeId;
use crate::node::{Inner, Node};
use crate::transport::{Connection, Handler, Stream};
use crate::wire;
use futures::FutureExt;
use futures::future::BoxFuture;
use omgui_util::error::Result;
use std::sync::{Arc, Weak};

pub(crate) struct Protocol {
    pub label: &'static [u8],
    pub serve: fn(Node, Connection, Stream) -> BoxFuture<'static, Result<()>>,
}

pub(crate) static PROTOCOLS: &[Protocol] = &[
    Protocol { label: wire::CONTROL, serve: |node, conn, stream| control::serve(node, conn, stream).boxed() },
    Protocol { label: wire::SESSION, serve: |node, conn, stream| session::serve(node, conn, stream).boxed() },
    Protocol { label: wire::FOLDER, serve: |node, conn, stream| folder::serve(node, conn, stream).boxed() },
    Protocol { label: wire::AGENT, serve: |node, conn, stream| agent::serve(node, conn, stream).boxed() },
];

pub(crate) async fn open(node: &Node, peer: NodeId, label: &[u8], opening: &impl prost::Message) -> Result<(Connection, Stream)> {
    let conn = node.dial(peer, label).await?;
    let mut stream = conn.open_stream().await?;
    wire::send(&mut stream.send, opening).await?;
    node.0.grants.present(peer, &mut stream).await?;
    Ok((conn, stream))
}

pub(crate) fn handler<F>(node: Weak<Inner>, serve: F) -> Handler
where F: Fn(Node, Connection, Stream) -> BoxFuture<'static, Result<()>> + Send + Sync + 'static {
    let serve = Arc::new(serve);
    Arc::new(move |conn: Connection| {
        let (node, serve) = (node.clone(), Arc::clone(&serve));
        async move {
            while let Ok(stream) = conn.accept_stream().await {
                let Some(inner) = node.upgrade() else { return };
                let (serve, conn) = (Arc::clone(&serve), conn.clone());
                tokio::spawn(async move {
                    let peer = conn.remote();
                    if let Err(error) = serve(Node(inner), conn, stream).await {
                        tracing::debug!(%peer, %error, "peer stream ended");
                    }
                });
            }
        }
        .boxed()
    })
}
