//! In-process Rust route oracle. No database, environment config or listener.
use axum::{
    Json, Router,
    body::{Body, to_bytes},
    http::Request,
    routing::get,
};
use hmac::{Hmac, Mac};
use serde_json::json;
use tower::ServiceExt;

#[path = "../../../rust/src/browser_gateway_v1.rs"]
mod browser_gateway_v1;
#[path = "../../../rust/src/legacy_service_v1.rs"]
mod legacy_service_v1;
#[allow(dead_code)]
#[path = "../../../rust/src/parity.rs"]
mod parity;

// Minimal crate interfaces for the unmodified gateways and adapter catalog.
mod api {
    #[derive(Clone)]
    pub struct AppState {
        pub config: Config,
    }
    #[derive(Clone)]
    pub struct Config {
        pub legacy_internal_secret: Option<String>,
    }
}
#[derive(Debug)]
enum AppError {
    Invalid(String),
}
type AppResult<T> = Result<T, AppError>;
impl axum::response::IntoResponse for AppError {
    fn into_response(self) -> axum::response::Response {
        let Self::Invalid(reason) = self;
        panic!("unexpected fixture error: {reason}");
    }
}
mod legacy_contracts {
    use super::*;
    pub fn service_router() -> Router<api::AppState> {
        Router::new().route("/youtube/sources", get(|| async { Json(json!([])) }))
    }
    pub fn router() -> Router<api::AppState> {
        service_router()
    }
    pub async fn health() {}
}

#[tokio::main(flavor = "current_thread")]
async fn main() {
    let fixture = "offline-routes-contract-fixture";
    let state = api::AppState {
        config: api::Config {
            legacy_internal_secret: Some(fixture.into()),
        },
    };
    let mut mac = Hmac::<sha2::Sha256>::new_from_slice(fixture.as_bytes()).unwrap();
    mac.update(b"videoroll-internal-service:v1");
    let token = format!("v1.{}", hex::encode(mac.finalize().into_bytes()));
    let browser = Router::new()
        .nest("/api/v1", browser_gateway_v1::router(state.clone()))
        .with_state(state.clone());
    let service =
        legacy_service_v1::router(legacy_service_v1::LegacyService::YoutubeIngest, state).unwrap();
    for path in std::env::args().skip(1) {
        let mut request = Request::get(&path);
        let router = if path.starts_with("/api/v1/") {
            &browser // post-auth dispatch, no outer API middleware
        } else {
            request = request.header("x-videoroll-internal-token", &token);
            &service
        };
        let response = router
            .clone()
            .oneshot(request.body(Body::empty()).unwrap())
            .await
            .unwrap();
        let (parts, body) = response.into_parts();
        let body = to_bytes(body, 4096).await.unwrap();
        let media = parts
            .headers
            .get("content-type")
            .map(|v| v.to_str().unwrap());
        println!(
            "{}",
            json!([
                path,
                parts.status.as_u16(),
                media,
                std::str::from_utf8(&body).unwrap()
            ])
        );
    }
}
