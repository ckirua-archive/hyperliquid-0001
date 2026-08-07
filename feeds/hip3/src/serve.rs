use std::net::SocketAddr;

use tokio::io::AsyncWriteExt;
use tokio::net::TcpListener;
use tokio::sync::broadcast;
use tracing::{info, warn};

pub async fn listen(addr: SocketAddr, tx: broadcast::Sender<String>) -> anyhow::Result<()> {
    let listener = TcpListener::bind(addr).await?;
    info!(%addr, "JSON-lines serve listening");
    loop {
        let (mut socket, peer) = listener.accept().await?;
        let mut rx = tx.subscribe();
        tokio::spawn(async move {
            info!(%peer, "client connected");
            loop {
                match rx.recv().await {
                    Ok(line) => {
                        if socket.write_all(line.as_bytes()).await.is_err()
                            || socket.write_all(b"\n").await.is_err()
                        {
                            break;
                        }
                    }
                    Err(broadcast::error::RecvError::Lagged(skipped)) => {
                        warn!(%peer, skipped, "client lagged");
                    }
                    Err(broadcast::error::RecvError::Closed) => break,
                }
            }
            info!(%peer, "client disconnected");
        });
    }
}
