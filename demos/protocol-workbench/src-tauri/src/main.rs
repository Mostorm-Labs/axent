#![cfg_attr(
    all(not(debug_assertions), target_os = "windows"),
    windows_subsystem = "windows"
)]

use axent_workbench::bridge::{error, sibling_helper, Bridge};
use serde_json::{json, Value};
use std::sync::Arc;
use tauri::{Manager, State};

#[tauri::command]
async fn connect_host(url: Option<String>, bridge: State<'_, Arc<Bridge>>) -> Result<Value, Value> {
    let bridge = bridge.inner().clone();
    tauri::async_runtime::spawn_blocking(move || bridge.connect(url))
        .await
        .map_err(|e| error("client_start_failed", &e.to_string(), false))?
}

#[tauri::command]
async fn request(
    connection_id: String,
    request: Value,
    bridge: State<'_, Arc<Bridge>>,
) -> Result<Value, Value> {
    let bridge = bridge.inner().clone();
    Ok(
        tauri::async_runtime::spawn_blocking(move || bridge.request(&connection_id, request))
            .await
            .unwrap_or_else(
                |e| json!({"ok":false,"error":error("bridge_error", &e.to_string(), true)}),
            ),
    )
}

#[tauri::command]
async fn disconnect_host(
    connection_id: String,
    bridge: State<'_, Arc<Bridge>>,
) -> Result<(), Value> {
    let bridge = bridge.inner().clone();
    tauri::async_runtime::spawn_blocking(move || bridge.disconnect(&connection_id))
        .await
        .map_err(|e| error("bridge_error", &e.to_string(), false))
}

fn main() {
    let helper = sibling_helper(&std::env::current_exe().expect("Workbench executable"))
        .expect("Workbench helper directory");
    let app = tauri::Builder::default()
        .manage(Arc::new(Bridge::new(helper)))
        .invoke_handler(tauri::generate_handler![
            connect_host,
            request,
            disconnect_host
        ])
        .on_window_event(|window, event| {
            if window.label() == "main" && matches!(event, tauri::WindowEvent::Destroyed) {
                let bridge = window.state::<Arc<Bridge>>().inner().clone();
                tauri::async_runtime::spawn_blocking(move || bridge.shutdown());
            }
        })
        .build(tauri::generate_context!())
        .expect("Workbench startup");
    app.run(|handle, event| {
        if let tauri::RunEvent::Exit = event {
            handle.state::<Arc<Bridge>>().shutdown();
        }
    });
}
