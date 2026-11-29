#![cfg(feature = "desktop")]

use axent_workbench::bridge::{sibling_helper, Bridge};
use serde_json::json;
use std::{
    io::{BufRead, BufReader},
    path::Path,
    process::{Child, Command, Stdio},
    sync::mpsc,
    thread,
    time::Duration,
};

struct MockHost(Child);
impl Drop for MockHost {
    fn drop(&mut self) {
        let _ = self.0.kill();
        let _ = self.0.wait();
    }
}

#[test]
fn debug_executable_locates_bundled_client_and_queries_a_mock_device() {
    let executable = Path::new(env!("CARGO_BIN_EXE_axent-workbench"));
    let helper = sibling_helper(executable).unwrap();
    let daemon = executable.with_file_name(format!("axentd{}", std::env::consts::EXE_SUFFIX));
    let directory = tempfile::tempdir().unwrap();
    let mut host = MockHost(
        Command::new(daemon)
            .args(["--control", "axtp-ws", "--port", "0"])
            .current_dir(directory.path())
            .stdout(Stdio::piped())
            .spawn()
            .expect("bundled axentd"),
    );
    let stdout = host.0.stdout.take().unwrap();
    let (tx, rx) = mpsc::channel();
    let reader = thread::spawn(move || {
        for line in BufReader::new(stdout).lines().map_while(Result::ok) {
            if let Some((_, address)) = line.split_once(" axentd listening on ") {
                let address = address.split_whitespace().next().unwrap().to_owned();
                let _ = tx.send(address);
            }
        }
    });
    let address = rx
        .recv_timeout(Duration::from_secs(10))
        .expect("mock axentd did not start");
    let bridge = Bridge::new(helper);
    let connected = bridge
        .connect(Some(format!("ws://{address}")))
        .expect("bundled client connection");
    let connection = connected["connectionId"].as_str().unwrap();
    let devices = bridge.request(connection, json!({"op":"devices"}));
    assert!(devices["result"]["devices"]
        .as_array()
        .unwrap()
        .iter()
        .any(|item| item["endpointId"] == "endpoint/mock-primary"));
    let info = bridge.request(
        connection,
        json!({"op":"call","target":"endpoint/mock-primary","method":"device.getInfo","params":{}}),
    );
    assert_eq!(info["result"]["product"]["model"], "MockCam", "{info}");
    bridge.disconnect(connection);
    drop(host);
    reader.join().unwrap();
}
