//! Spawn `gliff-server --stdio --output auto` over SSH, matching omacom/gliff.

use std::process::Stdio;
use std::sync::{Arc, Mutex};

use tokio::io::AsyncReadExt;
use tokio::process::{Child, ChildStdin, ChildStdout, Command};
use tokio::task::JoinHandle;

const MAX_STDERR_BYTES: usize = 4096;

#[derive(Debug, Clone)]
pub struct SshTarget {
    pub destination: String,
    pub server_bin: String,
}

pub struct SshStream {
    pub stdin: ChildStdin,
    pub stdout: ChildStdout,
    pub process: SshProcess,
}

pub struct SshProcess {
    pub child: Child,
    stderr_buf: Arc<Mutex<Vec<u8>>>,
    stderr_task: Option<JoinHandle<()>>,
}

impl SshProcess {
    /// Drain the stderr reader briefly and return the most relevant error line(s).
    pub async fn take_stderr(&mut self) -> String {
        if let Some(task) = self.stderr_task.take() {
            let _ = tokio::time::timeout(std::time::Duration::from_millis(300), task).await;
        }
        let bytes = self
            .stderr_buf
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .clone();
        format_stderr(&bytes)
    }
}

pub async fn spawn_ssh(target: &SshTarget) -> std::io::Result<SshStream> {
    let accept_new = host_key_checking_is_default(target).await;
    let mut cmd = build_ssh_command(target, accept_new);
    cmd.stdin(Stdio::piped());
    cmd.stdout(Stdio::piped());
    cmd.stderr(Stdio::piped());
    cmd.kill_on_drop(true);
    let mut child = cmd.spawn()?;
    let stdin = child.stdin.take().expect("piped stdin");
    let stdout = child.stdout.take().expect("piped stdout");
    let stderr_buf = Arc::new(Mutex::new(Vec::new()));
    let stderr_task = child.stderr.take().map(|mut stderr| {
        let buf = Arc::clone(&stderr_buf);
        tokio::spawn(async move {
            let mut chunk = [0u8; 1024];
            while let Ok(n) = stderr.read(&mut chunk).await {
                if n == 0 {
                    break;
                }
                let mut guard = buf.lock().unwrap_or_else(|e| e.into_inner());
                guard.extend_from_slice(&chunk[..n]);
                if guard.len() > MAX_STDERR_BYTES {
                    let excess = guard.len() - MAX_STDERR_BYTES;
                    guard.drain(..excess);
                }
            }
        })
    });
    Ok(SshStream {
        stdin,
        stdout,
        process: SshProcess {
            child,
            stderr_buf,
            stderr_task,
        },
    })
}

fn build_ssh_command(target: &SshTarget, accept_new: bool) -> Command {
    let mut cmd = Command::new("ssh");
    cmd.arg("-T")
        .arg("-o")
        .arg("Compression=no")
        .arg("-o")
        .arg("IPQoS=lowdelay");
    if accept_new {
        cmd.arg("-o").arg("StrictHostKeyChecking=accept-new");
    }
    cmd.arg("--")
        .arg(&target.destination)
        .arg(&target.server_bin)
        .arg("--stdio")
        .arg("--output")
        .arg("auto");
    cmd
}

async fn host_key_checking_is_default(target: &SshTarget) -> bool {
    let mut cmd = Command::new("ssh");
    cmd.arg("-G")
        .arg("--")
        .arg(&target.destination)
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::null())
        .kill_on_drop(true);
    let Ok(out) = cmd.output().await else {
        return false;
    };
    String::from_utf8_lossy(&out.stdout)
        .lines()
        .any(|l| l == "stricthostkeychecking ask")
}

fn format_stderr(bytes: &[u8]) -> String {
    let text = String::from_utf8_lossy(bytes);
    text.lines()
        .rev()
        .map(str::trim)
        .find(|line| !line.is_empty())
        .unwrap_or("")
        .to_string()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn destination_cannot_supply_ssh_options() {
        let target = SshTarget {
            destination: "-oProxyCommand=id".into(),
            server_bin: "gliff-server".into(),
        };
        let cmd = build_ssh_command(&target, true);
        let args: Vec<_> = cmd
            .as_std()
            .get_args()
            .map(|a| a.to_str().unwrap())
            .collect();
        let pos = args.iter().position(|a| *a == target.destination).unwrap();
        assert_eq!(args[pos - 1], "--");
        assert_eq!(
            &args[pos + 1..],
            &["gliff-server", "--stdio", "--output", "auto"]
        );
    }

    #[test]
    fn format_stderr_picks_last_non_empty_line() {
        assert_eq!(
            format_stderr(b"Warning: Permanently added...\nbash: gliff-server: command not found\n\n"),
            "bash: gliff-server: command not found"
        );
    }
}
