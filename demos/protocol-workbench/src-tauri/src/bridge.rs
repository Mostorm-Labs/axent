use serde_json::{json, Value};
use std::{
    collections::HashMap,
    ffi::OsString,
    io::{self, BufRead, BufReader, Read, Write},
    path::{Path, PathBuf},
    process::{Child, ChildStdin, ChildStdout, Command, Stdio},
    sync::{mpsc, Arc, Mutex},
    thread,
    time::{Duration, Instant},
};

const MAX_REQUEST_BYTES: usize = 1024 * 1024;
const MAX_REPLY_BYTES: u64 = 16 * 1024 * 1024;
const MAX_PENDING: usize = 8;
const START_TIMEOUT: Duration = Duration::from_secs(12);
// Give the helper time to return its own AXTP timeout and precise delivery status.
const REPLY_GRACE: Duration = Duration::from_millis(500);

pub fn error(code: &str, message: &str, attempted: bool) -> Value {
    json!({"code":code,"message":message,"delivery":if attempted {"unknown"} else {"not_sent"},"retryable":false})
}

fn failure(detail: Value) -> Value {
    json!({"ok":false,"error":detail})
}

fn invalid(message: &str) -> Value {
    error("invalid_argument", message, false)
}

fn closed(attempted: bool) -> Value {
    error(
        "connection_closed",
        "The Workbench client connection closed.",
        attempted,
    )
}

pub fn sibling_helper(executable: &Path) -> io::Result<PathBuf> {
    let parent = executable
        .parent()
        .filter(|p| p.is_absolute())
        .ok_or_else(|| io::Error::other("Workbench executable directory unavailable"))?;
    Ok(parent.join(format!(
        "axent-workbench-client{}",
        std::env::consts::EXE_SUFFIX
    )))
}

fn arguments(helper: &Path, url: Option<&str>) -> Result<Vec<OsString>, Value> {
    if let Some(text) = url {
        let url = url::Url::parse(text).map_err(|_| invalid("Expected a ws:// URL."))?;
        if !text.starts_with("ws://")
            || text.chars().any(|ch| ch.is_control() || ch.is_whitespace())
            || url.host().is_none()
            || !url.username().is_empty()
            || url.password().is_some()
        {
            return Err(invalid("Expected a ws:// URL with a host."));
        }
        return Ok(vec!["--connect".into(), text.into()]);
    }
    let daemon = helper.with_file_name(format!("axentd{}", std::env::consts::EXE_SUFFIX));
    Ok(vec![
        "--local".into(),
        "--daemon".into(),
        daemon.into_os_string(),
    ])
}

pub struct Bridge {
    helper: PathBuf,
    state: Mutex<Connections>,
}

#[derive(Default)]
struct Connections {
    generation: u64,
    active: Option<Arc<Session>>,
    stopped: bool,
}

impl Bridge {
    pub fn new(helper: PathBuf) -> Self {
        Self {
            helper,
            state: Mutex::new(Connections::default()),
        }
    }

    pub fn connect(&self, url: Option<String>) -> Result<Value, Value> {
        let args = arguments(&self.helper, url.as_deref())?;
        let (generation, previous) = {
            let mut state = self.state.lock().unwrap();
            if state.stopped {
                return Err(closed(false));
            }
            state.generation = state
                .generation
                .checked_add(1)
                .expect("connection ID exhausted");
            (state.generation, state.active.take())
        };
        if let Some(session) = previous {
            session.process.stop();
        }

        let (session, handshake) = Session::start(&self.helper, args)?;
        {
            let mut state = self.state.lock().unwrap();
            if state.generation != generation || state.stopped {
                return Err(error("stale_connection", "Connection was replaced.", false));
            }
            state.active = Some(session.clone());
        }
        let ready = handshake
            .recv_timeout(START_TIMEOUT)
            .map_err(|e| match e {
                mpsc::RecvTimeoutError::Timeout => {
                    error("timeout", "Client startup timed out.", false)
                }
                mpsc::RecvTimeoutError::Disconnected => closed(false),
            })
            .and_then(|result| result);
        let token = generation.to_string();
        match ready {
            Ok(first) => {
                let state = self.state.lock().unwrap();
                if state.generation != generation || state.active.is_none() {
                    return Err(error("stale_connection", "Connection was replaced.", false));
                }
                let mut result = json!({"connectionId":token});
                if let Some(info) = first.get("hostInfo") {
                    result["hostInfo"] = info.clone();
                }
                Ok(result)
            }
            Err(detail) => {
                self.disconnect(&token);
                Err(detail)
            }
        }
    }

    pub fn request(&self, connection: &str, request: Value) -> Value {
        let session = {
            let state = self.state.lock().unwrap();
            if connection != state.generation.to_string() {
                return failure(error(
                    "stale_connection",
                    "Request belongs to another connection.",
                    false,
                ));
            }
            state.active.clone()
        };
        match session {
            Some(session) => session.request(request),
            None => failure(closed(false)),
        }
    }

    pub fn disconnect(&self, connection: &str) {
        let previous = {
            let mut state = self.state.lock().unwrap();
            if connection != state.generation.to_string() {
                return;
            }
            state.active.take()
        };
        if let Some(session) = previous {
            session.process.stop();
        }
    }

    pub fn shutdown(&self) {
        let previous = {
            let mut state = self.state.lock().unwrap();
            state.stopped = true;
            state.active.take()
        };
        if let Some(session) = previous {
            session.process.stop();
        }
    }
}

impl Drop for Bridge {
    fn drop(&mut self) {
        self.shutdown();
    }
}

struct Pending {
    reply: mpsc::Sender<Value>,
    attempted: bool,
}

#[derive(Default)]
struct Calls {
    closed: bool,
    next_id: u64,
    pending: HashMap<u64, Pending>,
}

struct Process {
    child: Mutex<Option<Child>>,
    calls: Mutex<Calls>,
}

impl Process {
    fn stop(&self) {
        let pending = {
            let mut calls = self.calls.lock().unwrap();
            calls.closed = true;
            std::mem::take(&mut calls.pending)
        };
        for (_, p) in pending {
            let _ = p.reply.send(failure(closed(p.attempted)));
        }
        // The reader/writer can be blocked in an OS pipe. Terminating the child
        // before waiting is independent of either pipe's lock.
        let mut child = self.child.lock().unwrap();
        if let Some(mut child) = child.take() {
            let _ = child.kill();
            let _ = child.wait();
        }
    }

    fn complete(&self, id: u64, response: Value) {
        let mut calls = self.calls.lock().unwrap();
        if let Some(p) = calls.pending.remove(&id) {
            let _ = p.reply.send(response);
        }
    }
}

struct Outgoing {
    id: u64,
    request: Value,
    deadline: Instant,
}

struct Session {
    process: Arc<Process>,
    writer: mpsc::SyncSender<Outgoing>,
}

type Handshake = mpsc::Receiver<Result<Value, Value>>;

impl Session {
    fn start(helper: &Path, args: Vec<OsString>) -> Result<(Arc<Self>, Handshake), Value> {
        if !helper.is_absolute() {
            return Err(invalid("Client helper path must be absolute."));
        }
        let mut command = Command::new(helper);
        #[cfg(windows)]
        {
            use std::os::windows::process::CommandExt;
            command.creation_flags(0x08000000); // CREATE_NO_WINDOW
        }
        let mut child = command
            .args(args)
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::inherit())
            .spawn()
            .map_err(|e| {
                error(
                    "client_start_failed",
                    &format!("Unable to start bundled client: {e}"),
                    false,
                )
            })?;
        let stdin = child.stdin.take().expect("piped stdin");
        let stdout = child.stdout.take().expect("piped stdout");
        let process = Arc::new(Process {
            child: Mutex::new(Some(child)),
            calls: Mutex::new(Calls::default()),
        });
        let (writer, queue) = mpsc::sync_channel(MAX_PENDING);
        let (ready, handshake) = mpsc::channel();
        let session = Arc::new(Session {
            process: process.clone(),
            writer,
        });
        let reader = process.clone();
        thread::Builder::new()
            .name("workbench-client-reader".into())
            .spawn(move || read_responses(reader, stdout, ready))
            .map_err(|e| error("client_start_failed", &e.to_string(), false))?;
        thread::Builder::new()
            .name("workbench-client-writer".into())
            .spawn(move || write_requests(process, stdin, queue))
            .map_err(|e| error("client_start_failed", &e.to_string(), false))?;
        Ok((session, handshake))
    }

    fn request(&self, request: Value) -> Value {
        let budget = match request_budget(&request) {
            Ok(ms) => Duration::from_millis(ms),
            Err(detail) => return failure(detail),
        };
        let deadline = Instant::now() + budget;
        let (tx, rx) = mpsc::channel();
        let id = {
            let mut calls = self.process.calls.lock().unwrap();
            if calls.closed {
                return failure(closed(false));
            }
            if calls.pending.len() >= MAX_PENDING {
                return failure(error("busy", "Eight calls are in flight.", false));
            }
            calls.next_id = calls.next_id.checked_add(1).expect("request ID exhausted");
            let id = calls.next_id;
            calls.pending.insert(
                id,
                Pending {
                    reply: tx,
                    attempted: false,
                },
            );
            if self
                .writer
                .try_send(Outgoing {
                    id,
                    request,
                    deadline,
                })
                .is_err()
            {
                calls.pending.remove(&id);
                return failure(error("busy", "Client input is unavailable.", false));
            }
            id
        };
        match rx.recv_timeout(budget + REPLY_GRACE) {
            Ok(value) => value,
            Err(_) => {
                let mut calls = self.process.calls.lock().unwrap();
                match calls.pending.remove(&id) {
                    Some(p) => failure(error("timeout", "Client response timed out.", p.attempted)),
                    None => rx.try_recv().unwrap_or_else(|_| failure(closed(true))),
                }
            }
        }
    }
}

impl Drop for Session {
    fn drop(&mut self) {
        self.process.stop();
    }
}

fn request_budget(request: &Value) -> Result<u64, Value> {
    let row = request
        .as_object()
        .ok_or_else(|| invalid("Expected a request object."))?;
    if !matches!(
        request["op"].as_str(),
        Some("devices" | "methods" | "describe" | "call")
    ) || row.keys().any(|s| {
        !matches!(
            s.as_str(),
            "op" | "method" | "target" | "adapter" | "params" | "timeoutMs"
        )
    }) {
        return Err(invalid("Invalid Workbench operation or request field."));
    }
    let timeout = match row.get("timeoutMs") {
        None => 5000,
        Some(value) => value
            .as_u64()
            .filter(|ms| (1..=60000).contains(ms))
            .ok_or_else(|| invalid("timeoutMs must be an integer from 1 to 60000."))?,
    };
    Ok(timeout)
}

fn write_requests(process: Arc<Process>, mut stdin: ChildStdin, queue: mpsc::Receiver<Outgoing>) {
    for mut message in queue {
        let remaining = message.deadline.saturating_duration_since(Instant::now());
        if remaining.is_zero() {
            process.complete(
                message.id,
                failure(error("timeout", "Request expired before dispatch.", false)),
            );
            continue;
        }
        message.request["id"] = json!(message.id);
        message.request["timeoutMs"] = json!(remaining.as_nanos().div_ceil(1_000_000) as u64);
        let mut bytes = serde_json::to_vec(&message.request).expect("JSON value encodes as JSON");
        if bytes.len() > MAX_REQUEST_BYTES {
            process.complete(
                message.id,
                failure(invalid("Request exceeds the 1 MiB input limit.")),
            );
            continue;
        }
        bytes.push(b'\n');
        {
            let mut calls = process.calls.lock().unwrap();
            if calls.closed {
                return;
            }
            if Instant::now() >= message.deadline {
                if let Some(p) = calls.pending.remove(&message.id) {
                    let _ = p.reply.send(failure(error(
                        "timeout",
                        "Request expired before dispatch.",
                        false,
                    )));
                }
                continue;
            }
            let Some(p) = calls.pending.get_mut(&message.id) else {
                continue;
            };
            p.attempted = true;
        }
        if stdin.write_all(&bytes).is_err() {
            process.stop();
            return;
        }
    }
}

fn row(reader: &mut impl BufRead) -> io::Result<Value> {
    let mut line = Vec::new();
    let n = reader
        .take(MAX_REPLY_BYTES + 1)
        .read_until(b'\n', &mut line)?;
    if n == 0 || n as u64 > MAX_REPLY_BYTES || line.last() != Some(&b'\n') {
        return Err(io::Error::other("incomplete or oversized client response"));
    }
    serde_json::from_slice(&line).map_err(io::Error::other)
}

fn read_responses(
    process: Arc<Process>,
    stdout: ChildStdout,
    ready: mpsc::Sender<Result<Value, Value>>,
) {
    let mut reader = BufReader::new(stdout);
    let first = row(&mut reader)
        .map_err(|e| error("invalid_response", &e.to_string(), false))
        .and_then(|first| match first["ready"].as_bool() {
            Some(true) => Ok(first),
            Some(false) if first["error"].is_object() => Err(first["error"].clone()),
            _ => Err(error(
                "invalid_response",
                "Invalid client handshake.",
                false,
            )),
        });
    let connected = first.is_ok();
    if ready.send(first).is_ok() && connected {
        while let Ok(value) = row(&mut reader) {
            let Some(id) = value["id"].as_u64() else {
                break;
            };
            let response = match value["ok"].as_bool() {
                Some(true) if value["result"].is_object() => {
                    json!({"ok":true, "result":value["result"]})
                }
                Some(false) if value["error"].is_object() => {
                    json!({"ok":false, "error":value["error"]})
                }
                _ => break,
            };
            process.complete(id, response);
        }
    }
    process.stop();
}

#[cfg(test)]
mod tests;
