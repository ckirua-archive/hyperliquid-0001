//! Public info + WebSocket ingest for HIP-3 markets.
//!
//! Scope is intentionally minimal: discover meta, subscribe to a small set of
//! public channels, and forward normalized JSON-lines. No signing, no keys.

use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::time::Duration;

use anyhow::{anyhow, Context};
use futures_util::{SinkExt, StreamExt};
use serde_json::{json, Value};
use tokio::sync::broadcast;
use tokio_tungstenite::{connect_async, tungstenite::Message};
use tracing::{info, warn};

use crate::normalize::normalized_event;

pub async fn run(
    info_url: &str,
    ws_url: &str,
    dex_filter: &str,
    tx: broadcast::Sender<String>,
    ready: Arc<AtomicBool>,
) -> anyhow::Result<()> {
    let coins = discover_coins(info_url, dex_filter).await?;
    info!(count = coins.len(), "discovered HIP-3 markets");
    let _ = tx.send(normalized_event(
        "universe",
        json!({"coins": coins, "dex": dex_filter}),
    ));

    if coins.is_empty() {
        ready.store(true, Ordering::SeqCst);
        loop {
            tokio::time::sleep(Duration::from_secs(30)).await;
        }
    }

    let (ws, _) = connect_async(ws_url)
        .await
        .with_context(|| format!("connect public ws {ws_url}"))?;
    let (mut write, mut read) = ws.split();

    for coin in coins.iter().take(8) {
        let sub = json!({
            "method": "subscribe",
            "subscription": {"type": "trades", "coin": coin}
        });
        write
            .send(Message::Text(sub.to_string().into()))
            .await
            .context("subscribe")?;
    }

    ready.store(true, Ordering::SeqCst);
    info!("feed ready");

    while let Some(message) = read.next().await {
        match message {
            Ok(Message::Text(text)) => {
                if let Ok(value) = serde_json::from_str::<Value>(&text) {
                    let kind = value
                        .get("channel")
                        .and_then(|v| v.as_str())
                        .unwrap_or("ws")
                        .to_string();
                    let _ = tx.send(normalized_event(&kind, value));
                }
            }
            Ok(Message::Ping(payload)) => {
                write.send(Message::Pong(payload)).await?;
            }
            Ok(Message::Close(_)) => break,
            Err(err) => {
                warn!(error = %err, "ws read error");
                break;
            }
            _ => {}
        }
    }
    ready.store(false, Ordering::SeqCst);
    Err(anyhow!("public websocket closed"))
}

async fn discover_coins(info_url: &str, dex_filter: &str) -> anyhow::Result<Vec<String>> {
    let body = if dex_filter.is_empty() {
        json!({"type": "metaAndAssetCtxs"})
    } else {
        json!({"type": "metaAndAssetCtxs", "dex": dex_filter})
    };

    let client = reqwest::Client::builder()
        .timeout(Duration::from_secs(15))
        .build()?;
    match client.post(info_url).json(&body).send().await {
        Ok(response) => {
            if !response.status().is_success() {
                warn!(status = %response.status(), "info discovery HTTP error");
                return Ok(Vec::new());
            }
            let value: Value = response.json().await.unwrap_or(Value::Null);
            Ok(extract_coins(&value))
        }
        Err(err) => {
            warn!(error = %err, "info discovery failed; continuing with empty universe");
            Ok(Vec::new())
        }
    }
}

fn extract_coins(value: &Value) -> Vec<String> {
    let mut coins = Vec::new();
    if let Some(meta) = value.as_array().and_then(|arr| arr.first()) {
        if let Some(universe) = meta.get("universe").and_then(|u| u.as_array()) {
            for item in universe {
                if let Some(name) = item.get("name").and_then(|n| n.as_str()) {
                    coins.push(name.to_string());
                }
            }
        }
    }
    coins
}
