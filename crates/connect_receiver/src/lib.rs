fn queue_trace(event: std::fmt::Arguments<'_>) {
    use std::io::Write;
    static LOG: std::sync::OnceLock<Option<Mutex<std::fs::File>>> = std::sync::OnceLock::new();
    let log = LOG.get_or_init(|| {
        let path = std::env::var_os("SLIDAL_QUEUE_TRACE")?;
        std::fs::OpenOptions::new()
            .create(true)
            .append(true)
            .open(path)
            .ok()
            .map(Mutex::new)
    });
    if let Some(file) = log
        && let Ok(mut log) = file.lock()
    {
        let _ = writeln!(log, "{:?} {event}", std::time::SystemTime::now());
    }
}

mod player;
pub use player::*;
mod session;
use session::{Casts, handshake, position};
mod admission;
mod ffi;
mod mirror;
mod queue;
mod queue_auth;
mod queue_sync;

use mdns_sd::{DaemonEvent, ServiceDaemon, ServiceInfo};
use mirror::{Mirror, MirrorWorker};
pub use mirror::{MirrorEntry, MirrorSnapshot};
pub use queue::Selection;
use queue::{Direction, QueueNeighborhood, QueueNeighbors, QueueResolver};
use queue_auth::QueueServer;
pub use queue_sync::QueuePhase;
use queue_sync::{QueueSync, QueueSyncEvent};
use rustls::pki_types::{CertificateDer, PrivateKeyDer, pem::PemObject};
use rustls::{ServerConfig, ServerConnection, StreamOwned};
use serde_json::{Value, json};
use std::{
    error::Error,
    io::ErrorKind,
    net::{Shutdown, TcpStream},
    path::Path,
    sync::{
        Arc, Mutex,
        atomic::{AtomicBool, AtomicU64, Ordering},
    },
    thread::{self, JoinHandle},
    time::{Duration, Instant},
};
use tungstenite::{Message, protocol::WebSocketConfig};
use uuid::Uuid;

pub const SERVICE_TYPE: &str = "_tidalconnect._tcp.local.";
const MAX_CONNECTIONS: usize = 8;
const MAX_PENDING_CONNECTIONS: usize = 4;
const AUTHENTICATION_TIMEOUT: Duration = Duration::from_secs(30);
const PLAYBACK_RETRY_DELAY: Duration = Duration::from_millis(750);
const MAX_UNAVAILABLE_SKIPS: u8 = 10;
const RESUME_TIMEOUT: Duration = Duration::from_secs(120);
const MAX_MESSAGE_BYTES: usize = 1024 * 1024;
const DISCOVERY_TIMEOUT: Duration = Duration::from_secs(5);
static NEXT_SESSION: AtomicU64 = AtomicU64::new(1);
static NEXT_CONNECTION: AtomicU64 = AtomicU64::new(1);
#[derive(Clone, Copy)]
pub struct ServiceConfig<'a> {
    pub name: &'a str,
    pub host: &'a str,
    pub id: &'a str,
    pub port: u16,
}

pub struct Advertisement {
    daemon: ServiceDaemon,
    fullname: String,
}

impl Advertisement {
    pub fn publish(config: &ServiceConfig<'_>) -> Result<Self, Box<dyn Error>> {
        let service = ServiceInfo::new(
            SERVICE_TYPE,
            config.name,
            config.host,
            "",
            config.port,
            &[
                ("mn", "Slidal"),
                ("fn", config.name),
                ("id", config.id),
                ("ca", "0"),
                ("ve", "1"),
            ][..],
        )?
        .enable_addr_auto();
        let advertisement = Self {
            daemon: ServiceDaemon::new()?,
            fullname: service.get_fullname().to_owned(),
        };
        let events = advertisement.daemon.monitor()?;
        advertisement.daemon.register(service)?;
        let deadline = Instant::now() + DISCOVERY_TIMEOUT;
        loop {
            let event = events.recv_deadline(deadline)?;
            if matches!(event, DaemonEvent::Announce(..)) {
                println!("{event:?}");
                return Ok(advertisement);
            }
        }
    }
}

impl Drop for Advertisement {
    fn drop(&mut self) {
        if let Ok(status) = self.daemon.unregister(&self.fullname) {
            let _ = status.recv_timeout(DISCOVERY_TIMEOUT);
        }
        if let Ok(status) = self.daemon.shutdown() {
            let _ = status.recv_timeout(DISCOVERY_TIMEOUT);
        }
    }
}

pub struct Receiver {
    _advertisement: Advertisement,
    _listener: Listener,
}

impl Receiver {
    pub fn start(
        service: &ServiceConfig<'_>,
        cert: &Path,
        key: &Path,
        account_id: Option<u64>,
        player: impl Player,
    ) -> Result<Self, Box<dyn Error>> {
        Self::start_configured(service, cert, key, account_id, player, "")
    }

    fn start_configured(
        service: &ServiceConfig<'_>,
        cert: &Path,
        key: &Path,
        account_id: Option<u64>,
        player: impl Player,
        addresses: &str,
    ) -> Result<Self, Box<dyn Error>> {
        let listener = Listener::start(service.port, cert, key, account_id, player, addresses)?;
        let advertisement = Advertisement::publish(&ServiceConfig {
            port: listener.port,
            ..*service
        })?;
        Ok(Self {
            _advertisement: advertisement,
            _listener: listener,
        })
    }
}

impl Drop for Receiver {
    fn drop(&mut self) {
        self._listener.request_stop();
    }
}

fn tls_config(cert: &Path, key: &Path) -> Result<ServerConfig, Box<dyn Error>> {
    let chain = CertificateDer::pem_file_iter(cert)?.collect::<Result<Vec<_>, _>>()?;
    let key = PrivateKeyDer::from_pem_file(key)?;
    Ok(
        ServerConfig::builder_with_provider(rustls::crypto::aws_lc_rs::default_provider().into())
            .with_safe_default_protocol_versions()?
            .with_no_client_auth()
            .with_single_cert(chain, key)?,
    )
}

struct Listener {
    stop: Arc<AtomicBool>,
    thread: Option<JoinHandle<()>>,
    port: u16,
}

struct ClientWorker {
    socket: TcpStream,
    thread: JoinHandle<()>,
    verified: Arc<AtomicBool>,
    accepted_at: Instant,
}

impl Listener {
    fn request_stop(&self) {
        self.stop.store(true, Ordering::Release);
        if let Some(thread) = &self.thread {
            thread.thread().unpark();
        }
    }

    fn start(
        port: u16,
        cert: &Path,
        key: &Path,
        account_id: Option<u64>,
        player: impl Player,
        addresses: &str,
    ) -> Result<Self, Box<dyn Error>> {
        let config = Arc::new(tls_config(cert, key)?);
        let listener = admission::listen(port)?;
        let port = listener.local_addr()?.port();
        listener.set_nonblocking(true)?;
        let stop = Arc::new(AtomicBool::new(false));
        let worker_stop = Arc::clone(&stop);
        let resolver = Arc::new(QueueResolver::new(account_id));
        let player = Arc::new(player);
        let casts = Arc::new(Casts::default());
        let allowlist = admission::AddressAllowlist::new(addresses);
        let thread = thread::Builder::new()
            .name("connect-listener".into())
            .spawn(move || {
                let mut workers: Vec<ClientWorker> = Vec::new();
                while !worker_stop.load(Ordering::Acquire) {
                    casts.expire(player.as_ref());
                    workers.retain(|worker| !worker.thread.is_finished());
                    let mut pending = 0;
                    for worker in &workers {
                        if !worker.verified.load(Ordering::Acquire) {
                            pending += 1;
                            if worker.accepted_at.elapsed() >= AUTHENTICATION_TIMEOUT {
                                let _ = worker.socket.shutdown(Shutdown::Both);
                            }
                        }
                    }
                    let (socket, peer) = match listener.accept() {
                        Ok(connection) => connection,
                        Err(error) if error.kind() == ErrorKind::WouldBlock => {
                            thread::park_timeout(Duration::from_millis(50));
                            continue;
                        }
                        Err(error) if error.kind() == ErrorKind::Interrupted => continue,
                        Err(error) => {
                            eprintln!("TCP accept failed: {error}");
                            break;
                        }
                    };
                    if !allowlist.allows(peer.ip())
                        || workers.len() >= MAX_CONNECTIONS
                        || pending >= MAX_PENDING_CONNECTIONS
                    {
                        continue;
                    }
                    let Ok(control) = socket.try_clone() else {
                        eprintln!("Could not retain connection for shutdown");
                        continue;
                    };
                    let config = Arc::clone(&config);
                    let resolver = Arc::clone(&resolver);
                    let player: Arc<dyn Player> = player.clone();
                    let casts = Arc::clone(&casts);
                    let verified = Arc::new(AtomicBool::new(false));
                    let worker_verified = Arc::clone(&verified);
                    let accepted_at = Instant::now();
                    match thread::Builder::new()
                        .name("connect-client".into())
                        .spawn(move || {
                            println!("TCP accepted from {peer}");
                            if let Err(error) = handshake(
                                socket,
                                config,
                                resolver,
                                player,
                                &worker_verified,
                                &casts,
                                accepted_at + AUTHENTICATION_TIMEOUT,
                            ) {
                                eprintln!("{peer}: {error}");
                            }
                        }) {
                        Ok(thread) => workers.push(ClientWorker {
                            socket: control,
                            thread,
                            verified,
                            accepted_at,
                        }),
                        Err(error) => eprintln!("Could not start connection worker: {error}"),
                    }
                }
                for worker in &workers {
                    let _ = worker.socket.shutdown(Shutdown::Both);
                }
                for worker in workers {
                    let _ = worker.thread.join();
                }
            })?;
        println!("TLS WebSocket listener ready on IPv4 and IPv6 port {port}");
        Ok(Self {
            stop,
            thread: Some(thread),
            port,
        })
    }
}

impl Drop for Listener {
    fn drop(&mut self) {
        self.request_stop();
        if let Some(thread) = self.thread.take() {
            let _ = thread.join();
        }
    }
}
