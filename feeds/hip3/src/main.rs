//! Public-only HIP-3 market-data feed.
//!
//! No private keys. No order submission. Strategies consume the local serve
//! protocol independently of central-engine.

mod health;
mod normalize;
mod serve;
mod upstream;

use std::net::SocketAddr;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;

use clap::Parser;
use tokio::sync::broadcast;
use tracing::{info, warn};

#[derive(Debug, Parser)]
#[command(name = "hip3-feed", about = "Public-only Hyperliquid HIP-3 market data")]
struct Args {
    /// Hyperliquid info HTTP base (public).
    #[arg(long, env = "HIP3_INFO_URL", default_value = "https://api.hyperliquid-testnet.xyz/info")]
    info_url: String,

    /// Public WebSocket URL.
    #[arg(long, env = "HIP3_WS_URL", default_value = "wss://api.hyperliquid-testnet.xyz/ws")]
    ws_url: String,

    /// Optional HIP-3 dex name filter (empty = all discovered HIP-3 markets).
    #[arg(long, env = "HIP3_DEX", default_value = "")]
    dex: String,

    /// Local JSON-lines TCP serve bind.
    #[arg(long, env = "HIP3_SERVE_ADDR", default_value = "127.0.0.1:9100")]
    serve_addr: SocketAddr,

    /// Loopback health HTTP bind (/live, /ready).
    #[arg(long, env = "HIP3_HEALTH_ADDR", default_value = "127.0.0.1:9101")]
    health_addr: SocketAddr,

    /// Run without upstream (local contract / dry skeleton).
    #[arg(long, env = "HIP3_OFFLINE", default_value_t = false)]
    offline: bool,
}

#[tokio::main]
async fn main() -> anyhow::Result<()> {
    tracing_subscriber::fmt()
        .with_env_filter(
            tracing_subscriber::EnvFilter::try_from_default_env()
                .unwrap_or_else(|_| tracing_subscriber::EnvFilter::new("info")),
        )
        .init();

    let args = Args::parse();
    let ready = Arc::new(AtomicBool::new(false));
    let (tx, _rx) = broadcast::channel::<String>(1024);

    let health_ready = Arc::clone(&ready);
    let health_addr = args.health_addr;
    tokio::spawn(async move {
        if let Err(err) = health::serve(health_addr, health_ready).await {
            warn!(error = %err, "health server exited");
        }
    });

    let serve_tx = tx.clone();
    let serve_addr = args.serve_addr;
    tokio::spawn(async move {
        if let Err(err) = serve::listen(serve_addr, serve_tx).await {
            warn!(error = %err, "serve listener exited");
        }
    });

    if args.offline {
        info!("offline mode: marking ready without upstream");
        let hello = normalize::normalized_event("feed.status", serde_json::json!({"state":"offline"}));
        let _ = tx.send(hello);
        ready.store(true, Ordering::SeqCst);
        tokio::signal::ctrl_c().await?;
        return Ok(());
    }

    info!(%args.info_url, %args.ws_url, "starting public HIP-3 ingest");
    match upstream::run(
        &args.info_url,
        &args.ws_url,
        args.dex.as_str(),
        tx.clone(),
        Arc::clone(&ready),
    )
    .await
    {
        Ok(()) => Ok(()),
        Err(err) => {
            warn!(error = %err, "upstream ended; keeping process alive for health");
            ready.store(false, Ordering::SeqCst);
            tokio::signal::ctrl_c().await?;
            Ok(())
        }
    }
}
