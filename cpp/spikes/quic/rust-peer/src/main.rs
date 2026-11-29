//! Spike peer: iroh 1.5 endpoint, relays off, fixed seed, ALPN omp/control/1.
//!   listen <port> <seed-hex>                   print node id, echo one bi-stream message, exit
//!   dial <port> <seed-hex> <peer-id-hex> <ip:port> <msg>   send msg, print echo
use iroh::endpoint::{self as quic};
use iroh::{Endpoint, EndpointAddr, EndpointId, RelayMode, SecretKey};
use std::sync::Arc;

const ALPN: &[u8] = b"omp/control/1";

fn hex(s: &str) -> Vec<u8> { (0..s.len()).step_by(2).map(|i| u8::from_str_radix(&s[i..i + 2], 16).unwrap()).collect() }

async fn bind(port: u16, seed: &str) -> Endpoint {
    let seed: [u8; 32] = hex(seed).try_into().unwrap();
    quic::Builder::empty()
        .crypto_provider(Arc::new(rustls::crypto::ring::default_provider()))
        .clear_ip_transports()
        .bind_addr(std::net::SocketAddr::from(([127, 0, 0, 1], port)))
        .unwrap()
        .secret_key(SecretKey::from_bytes(&seed))
        .relay_mode(RelayMode::Disabled)
        .alpns(vec![ALPN.to_vec()])
        .keylog(true)
        .bind()
        .await
        .unwrap()
}

#[tokio::main]
async fn main() {
    tracing_subscriber::fmt().with_env_filter(tracing_subscriber::EnvFilter::from_default_env()).with_writer(std::io::stderr).init();
    let a: Vec<String> = std::env::args().skip(1).collect();
    let ep = bind(a[1].parse().unwrap(), &a[2]).await;
    println!("node {}", data_encoding::HEXLOWER.encode(ep.id().as_bytes()));
    println!("addr {:?}", ep.bound_sockets());
    match a[0].as_str() {
        "listen" => {
            let conn = ep.accept().await.unwrap().await.unwrap();
            println!("accepted remote={} alpn={}", conn.remote_id(), String::from_utf8_lossy(conn.alpn()));
            let (mut send, mut recv) = conn.accept_bi().await.unwrap();
            let msg = recv.read_to_end(1 << 16).await.unwrap();
            println!("recv {:?}", String::from_utf8_lossy(&msg));
            send.write_all(&msg).await.unwrap();
            send.finish().unwrap();
            conn.closed().await;
            println!("closed");
        }
        "dial" => {
            let peer = EndpointId::from_bytes(&hex(&a[3]).try_into().unwrap()).unwrap();
            let addr = EndpointAddr::new(peer).with_ip_addr(a[4].parse().unwrap());
            let conn = match ep.connect(addr, ALPN).await {
                Ok(c) => c,
                Err(e) => { println!("connect error: {e:?}"); std::process::exit(1) }
            };
            println!("connected remote={} alpn={}", conn.remote_id(), String::from_utf8_lossy(conn.alpn()));
            let (mut send, mut recv) = conn.open_bi().await.unwrap();
            send.write_all(a[5].as_bytes()).await.unwrap();
            send.finish().unwrap();
            let echo = recv.read_to_end(1 << 16).await.unwrap();
            println!("echo {:?}", String::from_utf8_lossy(&echo));
            conn.close(0u32.into(), b"done");
            ep.close().await;
        }
        _ => panic!("usage"),
    }
}
