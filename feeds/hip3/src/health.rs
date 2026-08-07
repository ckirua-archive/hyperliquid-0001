use std::net::SocketAddr;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;

use axum::{extract::State, http::StatusCode, routing::get, Json, Router};
use serde_json::{json, Value};

#[derive(Clone)]
struct AppState {
    ready: Arc<AtomicBool>,
}

pub async fn serve(addr: SocketAddr, ready: Arc<AtomicBool>) -> anyhow::Result<()> {
    let app = Router::new()
        .route("/live", get(live))
        .route("/ready", get(ready_handler))
        .with_state(AppState { ready });
    let listener = tokio::net::TcpListener::bind(addr).await?;
    tracing::info!(%addr, "health listening");
    axum::serve(listener, app).await?;
    Ok(())
}

async fn live() -> (StatusCode, Json<Value>) {
    (StatusCode::OK, Json(json!({"live": true})))
}

async fn ready_handler(State(state): State<AppState>) -> (StatusCode, Json<Value>) {
    if state.ready.load(Ordering::SeqCst) {
        (StatusCode::OK, Json(json!({"ready": true})))
    } else {
        (
            StatusCode::SERVICE_UNAVAILABLE,
            Json(json!({"ready": false})),
        )
    }
}
