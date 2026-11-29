//! QUIC-level interop with the C++ transport: an echo node on the Rust
//! `loa_p2p` QUIC transport (optionally with a self-hosted relay), and a raw
//! iroh dialer that reaches a node through a relay only.
//!
//!   quic-serve <seed-hex> [relay-url]       prints `READY <key> <udp-addr>`, then
//!                                           `ACCEPTED <key> <kind>` per connection; echoes
//!                                           every stream on omp/control/1 and omp/bench/1
//!                                           until stdin closes
//!   quic-dial <relay-url> <key> <bytes>     dials <key> through the relay alone on
//!                                           omp/control/1, echoes <bytes> bytes and prints
//!                                           `DIALED relay=<bool> echo=<bool>`

use std::sync::Arc;

use async_trait::async_trait;
use iroh::endpoint::{self as quic};
use iroh::{EndpointAddr, EndpointId, RelayMode, RelayUrl, SecretKey};
use loa_p2p::TransportKind;
use loa_p2p::transport::{Connection, ProtocolHandler, Quic, RelayConfig, Router, Stream, Transport};
use tokio::io::{AsyncBufReadExt, AsyncReadExt, AsyncWriteExt};

const CONTROL: &[u8] = b"omp/control/1";
const BENCH: &[u8] = b"omp/bench/1";

fn seed(hex: &str) -> [u8; 32] {
    let bytes: Vec<u8> = (0..hex.len()).step_by(2).map(|i| u8::from_str_radix(&hex[i..i + 2], 16).unwrap()).collect();
    bytes.try_into().expect("a 32-byte seed")
}

fn kind(kind: TransportKind) -> &'static str {
    match kind {
        TransportKind::Quic => "quic",
        TransportKind::Relay => "relay",
        TransportKind::Tcp => "tcp",
    }
}

fn pattern(n: usize) -> Vec<u8> { (0..n).map(|i| (i % 251) as u8).collect() }

struct Echo;

#[async_trait]
impl ProtocolHandler for Echo {
    async fn handle(&self, conn: Connection) {
        println!("ACCEPTED {} {}", conn.remote(), kind(conn.kind()));
        while let Ok(Stream { mut send, mut recv }) = conn.accept_stream().await {
            tokio::spawn(async move {
                let mut buf = vec![0u8; 65536];
                loop {
                    match recv.read(&mut buf).await {
                        Ok(0) | Err(_) => break,
                        Ok(n) => {
                            if send.write_all(&buf[..n]).await.is_err() {
                                return;
                            }
                        }
                    }
                }
                let _ = send.shutdown().await;
            });
        }
    }
}

#[tokio::main(flavor = "multi_thread", worker_threads = 4)]
pub async fn run(command: &str, args: &[String]) {
    match command {
        "quic-serve" => serve(&args[0], args.get(1)).await,
        "quic-dial" => dial(&args[0], &args[1], args[2].parse().unwrap()).await,
        other => panic!("unknown command {other}"),
    }
}

async fn serve(seed_hex: &str, relay: Option<&String>) {
    let relay = relay.map_or(RelayConfig::Off, |url| RelayConfig::SelfHosted(url.clone()));
    let echo: Arc<dyn ProtocolHandler> = Arc::new(Echo);
    let router = Router::default().handler(CONTROL, Arc::clone(&echo)).handler(BENCH, echo);
    let quic = Quic::bind(seed(seed_hex), "127.0.0.1:0".parse().unwrap(), relay, router).await.unwrap();
    let key = SecretKey::from_bytes(&seed(seed_hex)).public();
    println!("READY {} {}", key, quic.local_addrs()[0]);
    // Serve until the test closes stdin.
    let mut lines = tokio::io::BufReader::new(tokio::io::stdin()).lines();
    while let Ok(Some(_)) = lines.next_line().await {}
    quic.close().await;
}

async fn dial(relay: &str, key: &str, bytes: usize) {
    let url: RelayUrl = relay.parse().unwrap();
    // Relay only: no IP transport, so the relay is the one path.
    let endpoint = quic::Builder::empty()
        .crypto_provider(Arc::new(rustls::crypto::ring::default_provider()))
        .clear_ip_transports()
        .secret_key(SecretKey::generate())
        .relay_mode(RelayMode::custom([url.clone()]))
        .bind()
        .await
        .unwrap();
    endpoint.online().await;
    let peer: EndpointId = key.parse().unwrap();
    let conn = endpoint.connect(EndpointAddr::new(peer).with_relay_url(url), CONTROL).await.unwrap();
    let data = pattern(bytes);
    let (mut send, mut recv) = conn.open_bi().await.unwrap();
    let writer = {
        let data = data.clone();
        tokio::spawn(async move {
            send.write_all(&data).await.unwrap();
            send.finish().unwrap();
        })
    };
    let echoed = recv.read_to_end(bytes + 1).await.unwrap();
    writer.await.unwrap();
    let relay = conn.paths().iter().any(|path| path.is_selected() && path.is_relay());
    println!("DIALED relay={relay} echo={}", echoed == data);
    conn.close(0u32.into(), b"done");
    endpoint.close().await;
}
