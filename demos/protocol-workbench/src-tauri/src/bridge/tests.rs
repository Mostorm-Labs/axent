use super::*;
use serde_json::json;
use std::{net::TcpListener, path::Path, process::Command, thread};
use tempfile::TempDir;

fn with_helper() -> (TempDir, Bridge) {
    let temp = TempDir::new().unwrap();
    let path = temp
        .path()
        .join(format!("peer{}", std::env::consts::EXE_SUFFIX));
    let source = Path::new(env!("CARGO_MANIFEST_DIR")).join("tests/fixtures/peer.rs");
    assert!(Command::new("rustc")
        .arg(source)
        .arg("-o")
        .arg(&path)
        .status()
        .unwrap()
        .success());
    (temp, Bridge::new(path))
}
fn port(ready: &Value) -> u16 {
    ready["hostInfo"]["port"].as_u64().unwrap() as u16
}
fn id(ready: &Value) -> &str {
    ready["connectionId"].as_str().unwrap()
}
fn call(name: &str) -> Value {
    json!({"op":"call","target":"device","method":name,"params":{}})
}

#[test]
fn simultaneous_calls_resolve_by_id_and_ack_loss_is_unknown() {
    let (_fixture, bridge) = with_helper();
    let ready = bridge
        .connect(None)
        .expect("local helper should become ready");
    assert_eq!(ready["hostInfo"]["local"], true);
    thread::scope(|scope| {
        let first = scope.spawn(|| bridge.request(id(&ready), call("first")));
        let second = scope.spawn(|| bridge.request(id(&ready), call("second")));
        assert_eq!(first.join().unwrap()["result"]["method"], "first");
        assert_eq!(second.join().unwrap()["result"]["method"], "second");
    });
    let lost = bridge.request(id(&ready), call("loseAck"));
    assert_eq!(lost["error"]["delivery"], "unknown");
    assert_eq!(lost["error"]["retryable"], false);
    let again = bridge.request(id(&ready), call("loseAck"));
    assert_eq!(again["error"]["delivery"], "not_sent");
}

#[test]
fn reconnect_reaps_previous_process_and_rejects_stale_ui_commands() {
    let (_fixture, bridge) = with_helper();
    let first = bridge.connect(None).expect("first helper");
    let remote = bridge
        .connect(Some("ws://127.0.0.1:6061".into()))
        .expect("remote helper");
    assert_ne!(id(&first), id(&remote));
    assert!(!remote["hostInfo"]["local"].as_bool().unwrap());
    assert!(TcpListener::bind(("127.0.0.1", port(&first))).is_ok());
    assert_eq!(
        bridge.request(id(&first), call("loseAck"))["error"]["code"],
        "stale_connection"
    );
    bridge.disconnect(id(&first));
    assert_eq!(
        bridge.request(id(&remote), json!({"op":"devices"}))["ok"],
        true
    );
    bridge.disconnect(id(&remote));
    assert!(TcpListener::bind(("127.0.0.1", port(&remote))).is_ok());
}

#[test]
fn startup_failure_preserves_helper_error_and_disallows_process_arguments() {
    let (_fixture, bridge) = with_helper();
    let rejected = bridge
        .connect(Some("ws://localhost/reject".into()))
        .unwrap_err();
    assert_eq!(rejected["code"], "incompatible_host");
    let invalid = bridge.connect(Some("--local".into())).unwrap_err();
    assert_eq!(invalid["delivery"], "not_sent");
    let ready = bridge.connect(None).unwrap();
    for bad in [
        json!({"op":"exec","command":"echo hello"}),
        json!({"op":"devices","id":1}),
    ] {
        assert_eq!(
            bridge.request(id(&ready), bad)["error"]["code"],
            "invalid_argument"
        );
    }
}

#[test]
fn window_shutdown_reaps_the_helper_and_returns_unknown_for_an_in_flight_write() {
    let (_fixture, bridge) = with_helper();
    let ready = bridge.connect(None).unwrap();
    thread::scope(|scope| {
        let write = scope.spawn(|| bridge.request(id(&ready), call("silent")));
        let start = std::time::Instant::now();
        loop {
            let ping = bridge.request(id(&ready), json!({"op":"devices"}));
            if ping["result"]["pending"] == true {
                break;
            }
            assert!(
                start.elapsed() < std::time::Duration::from_secs(3),
                "fixture never observed write"
            );
            thread::sleep(std::time::Duration::from_millis(5));
        }
        bridge.shutdown();
        let result = write.join().unwrap();
        assert_eq!(result["error"]["delivery"], "unknown");
        assert_eq!(result["error"]["retryable"], false);
    });
    assert!(TcpListener::bind(("127.0.0.1", port(&ready))).is_ok());
    assert_eq!(bridge.connect(None).unwrap_err()["delivery"], "not_sent");
}

#[test]
fn a_delayed_reply_cannot_complete_the_next_request() {
    let (_fixture, bridge) = with_helper();
    let ready = bridge.connect(None).unwrap();
    let mut silent = call("silent");
    silent["timeoutMs"] = json!(25);
    let result = bridge.request(id(&ready), silent);
    assert_eq!(result["error"]["code"], "timeout");
    assert_eq!(result["error"]["delivery"], "unknown");
    let reply = bridge.request(id(&ready), call("releaseLate"));
    assert_eq!(reply["result"]["method"], "current");
}
