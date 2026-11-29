// A controlled native process exercises real pipes, concurrent responses,
// process exit and occupied resources without a running Axent host.
use std::io::{self, BufRead};
use std::net::TcpListener;

fn respond(id: u64, method: &str) {
    println!("{{\"id\":{id},\"ok\":true,\"result\":{{\"method\":\"{method}\"}}}}");
}
fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.first().map(String::as_str) == Some("--local") {
        let expected = std::env::current_exe()
            .unwrap()
            .with_file_name(format!("axentd{}", std::env::consts::EXE_SUFFIX));
        assert_eq!(args.len(), 3);
        assert_eq!(args[1], "--daemon");
        assert_eq!(std::path::Path::new(&args[2]), expected);
    } else {
        assert_eq!(args.len(), 2);
        assert_eq!(args[0], "--connect");
    }
    if args.iter().any(|s| s.ends_with("/reject")) {
        println!("{{\"ready\":false,\"error\":{{\"code\":\"incompatible_host\",\"delivery\":\"not_sent\",\"retryable\":false,\"message\":\"wrong host\"}}}}");
        return;
    }
    let listener = TcpListener::bind(("127.0.0.1", 0)).unwrap();
    println!(
        "{{\"ready\":true,\"hostInfo\":{{\"port\":{},\"local\":{}}}}}",
        listener.local_addr().unwrap().port(),
        args[0] == "--local"
    );
    let mut first = None;
    let mut silent = None;
    for line in io::stdin().lock().lines() {
        let line = line.unwrap();
        let id: u64 = line
            .split("\"id\":")
            .nth(1)
            .unwrap()
            .split(|c: char| !c.is_ascii_digit())
            .next()
            .unwrap()
            .parse()
            .unwrap();
        if line.contains("\"loseAck\"") {
            return;
        }
        if line.contains("\"silent\"") {
            silent = Some(id);
            continue;
        }
        if line.contains("\"releaseLate\"") {
            if let Some(old) = silent.take() {
                respond(old, "expired");
            }
            respond(id, "current");
            continue;
        }
        if line.contains("\"devices\"") {
            println!(
                "{{\"id\":{id},\"ok\":true,\"result\":{{\"pending\":{}}}}}",
                silent.is_some()
            );
            continue;
        }
        if line.contains("\"second\"") || line.contains("\"first\"") {
            let method = if line.contains("\"first\"") {
                "first"
            } else {
                "second"
            };
            if let Some((previous, name)) = first.take() {
                respond(id, method);
                respond(previous, name);
            } else {
                first = Some((id, method));
            }
        } else {
            respond(id, "reply");
        }
    }
}
