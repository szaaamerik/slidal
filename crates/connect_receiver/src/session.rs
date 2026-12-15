use super::*;
mod connection;
mod navigation;
mod recovery;
mod registry;
pub(crate) use connection::handshake;
use recovery::{PlaybackRecovery, RecoveryAction};
pub(crate) use registry::Casts;

#[derive(Default)]
enum PlaybackOwner {
    #[default]
    Idle,
    Phone(Value),
    Desktop(Option<Mirror>),
}
#[derive(Default)]
struct Notifications {
    pending_queue_notice: bool,
    notify_queue_refresh: bool,
    notify_shuffle: bool,
    last_shuffled: Option<bool>,
    notify_repeat: bool,
    last_repeat: Option<RepeatMode>,
    sent_duration: Option<u64>,
    last_status: Option<(PlaybackStatus, Instant)>,
    last_volume: Option<(u8, bool)>,
    last_phone_volume_at: Option<Instant>,
}
#[derive(Default)]
struct Session {
    id: Option<String>,
    key: u64,
    queue_server: QueueServer,
    pending_server: Option<QueueServer>,
    owner: PlaybackOwner,
    notifications: Notifications,
    queue_neighbors: QueueNeighbors,
    queued_successor: Option<Selection>,
    playback_revisions: Option<std::ops::RangeInclusive<u64>>,
    recovery: PlaybackRecovery,
    handled_end: bool,
    refresh_upcoming: bool,
    can_step_next: bool,
    queue_revision: u64,
    queue_error: Option<&'static str>,
    media: Value,
}

struct PreparedLoad {
    track: Selection,
    server: Option<QueueServer>,
    queue: Value,
}

impl Session {
    fn queue_info(&self) -> &Value {
        match &self.owner {
            PlaybackOwner::Phone(queue) => queue,
            _ => &Value::Null,
        }
    }
    fn has_media(&self) -> bool {
        !matches!(self.owner, PlaybackOwner::Idle)
    }
    fn desktop(&self) -> bool {
        matches!(self.owner, PlaybackOwner::Desktop(_))
    }
    fn reply(
        &mut self,
        command: Command,
        message: Value,
        resolver: &QueueResolver,
        player: &dyn Player,
        prepared: Option<Result<PreparedLoad, &'static str>>,
    ) -> Option<Value> {
        match command {
            Command::StartSession => {
                if self.has_media() {
                    return Some(
                        json!({"command": "notifySessionStarted", "sessionId": self.id, "joined": true}),
                    );
                }
                let id = Uuid::new_v4().to_string();
                let reply =
                    json!({"command": "notifySessionStarted", "sessionId": id, "joined": false});
                *self = Self {
                    id: Some(id),
                    key: NEXT_SESSION.fetch_add(1, Ordering::Relaxed),
                    ..Self::default()
                };
                return Some(reply);
            }
            Command::EndSession
                if self.id.is_some() && message["sessionId"].as_str() == self.id.as_deref() =>
            {
                if message["stopCasting"] == true && self.has_media() {
                    if self.desktop() {
                        player.mirror_control(self.key, PlaybackAction::Stop, 0);
                    } else {
                        player.control(self.key, PlaybackAction::Stop, 0);
                    }
                }
                return Some(json!({
                    "command": "notifySessionEnded", "sessionId": self.id.take(), "suspended": false
                }));
            }
            Command::ResumeSession | Command::EndSession => {
                return Some(json!({
                    "command": "notifySessionError",
                    "requestedCommand": message["command"],
                    "error": "Invalid SessionId"
                }));
            }
            _ => {}
        }
        let request_id = message["requestId"].as_number();
        if matches!(
            command,
            Command::Next | Command::Previous | Command::RefreshQueue | Command::SelectQueueItem
        ) {
            queue_trace(format_args!(
                "command={command:?} request_id={} mirror={} before={} after={}",
                request_id.is_some(),
                self.desktop(),
                self.queue_neighbors.before.is_some(),
                self.queue_neighbors.after.is_some()
            ));
        }
        if request_id.is_none()
            && !(command == Command::RefreshQueue && message["requestId"].is_null())
        {
            return None;
        }
        let accepted = if self.id.is_none() {
            false
        } else if command == Command::UpdateServerInfo {
            self.update_server(&message["queueServerInfo"], resolver)
        } else if let Some(prepared) = prepared {
            match prepared {
                Ok(load) => self.apply_load(load, player),
                Err(reason) => {
                    if command == Command::LoadCloudQueue {
                        self.queue_error = Some(reason);
                    }
                    false
                }
            }
        } else if matches!(self.owner, PlaybackOwner::Desktop(None)) {
            false
        } else if command.is_queue_command() {
            match &mut self.owner {
                PlaybackOwner::Desktop(Some(mirror)) => {
                    Self::desktop_command(mirror, self.key, command, &message, player)
                }
                PlaybackOwner::Phone(queue) if queue.is_object() => {
                    self.phone_command(command, &message, resolver, player)
                }
                _ => false,
            }
        } else if self.has_media() {
            self.control(command, &message, player)
        } else {
            false
        };
        request_id.map(|request_id| {
            json!({
                "command": "notifyRequestResult",
                "requestId": request_id,
                "resultCode": if accepted { 0 } else { 1002 }
            })
        })
    }

    fn update_server(&mut self, info: &Value, resolver: &QueueResolver) -> bool {
        if !info.is_object() {
            false
        } else {
            let server = self.queue_server.updated_from_wire(info);
            if !self.has_media() {
                self.pending_server = Some(server);
                true
            } else if (if self.queue_info().is_object() {
                resolver.validate_server(self.queue_info(), &server)
            } else {
                resolver.verify_account(&server)
            })
            .is_ok()
            {
                self.queue_server = server;
                true
            } else {
                false
            }
        }
    }
    fn desktop_command(
        mirror: &mut Mirror,
        key: u64,
        command: Command,
        message: &Value,
        player: &dyn Player,
    ) -> bool {
        match command {
            Command::RefreshQueue => {
                mirror.resync();
                true
            }
            Command::Next => player.mirror_control(key, PlaybackAction::Next, 0),
            Command::Previous => player.mirror_control(key, PlaybackAction::Previous, 0),
            Command::SelectQueueItem => message["mediaInfo"]["itemId"]
                .as_str()
                .and_then(|id| mirror.selection(id))
                .is_some_and(|value| player.mirror_control(key, PlaybackAction::Select, value)),
            Command::SetShuffle => message["shuffle"].as_bool().is_some_and(|enabled| {
                player.mirror_control(key, PlaybackAction::SetShuffle, enabled.into())
            }),
            Command::SetRepeatMode => player.mirror_control(
                key,
                PlaybackAction::SetRepeat,
                RepeatMode::from_wire(&message["repeatMode"]) as u64,
            ),
            _ => false,
        }
    }
    fn phone_command(
        &mut self,
        command: Command,
        message: &Value,
        resolver: &QueueResolver,
        player: &dyn Player,
    ) -> bool {
        match command {
            Command::RefreshQueue => {
                self.refresh_upcoming = true;
                self.notifications.notify_queue_refresh = true;
                true
            }
            Command::SetShuffle => message["shuffle"]
                .as_bool()
                .is_some_and(|shuffled| self.set_shuffle(shuffled, resolver)),
            Command::SetRepeatMode => {
                self.set_repeat(RepeatMode::from_wire(&message["repeatMode"]), resolver)
            }
            Command::SelectQueueItem if message["mediaInfo"].is_object() => {
                self.select_queue_item(&message["mediaInfo"], resolver, player)
            }
            Command::Next | Command::Previous => {
                let direction = if command == Command::Next {
                    Direction::Next
                } else {
                    Direction::Previous
                };
                self.step(direction, resolver, player)
            }
            _ => false,
        }
    }
    fn control(&mut self, command: Command, message: &Value, player: &dyn Player) -> bool {
        let action = match command {
            Command::Play => Some((PlaybackAction::Play, 0)),
            Command::Pause => Some((PlaybackAction::Pause, 0)),
            Command::Stop => Some((PlaybackAction::Stop, 0)),
            Command::Seek => {
                position(&message["position"]).map(|value| (PlaybackAction::Seek, value))
            }
            Command::SetVolume => message["level"]
                .as_f64()
                .filter(|level| level.is_finite())
                .map(|level| {
                    (
                        PlaybackAction::SetVolume,
                        (level.clamp(0.0, 1.0) * 100.0).round() as u64,
                    )
                }),
            Command::SetMute => message["mute"]
                .as_bool()
                .map(|mute| (PlaybackAction::SetMute, mute.into())),
            _ => None,
        };
        action.is_some_and(|(action, value)| {
            let accepted = if self.desktop() {
                player.mirror_control(self.key, action, value)
            } else {
                player.control(self.key, action, value)
            };
            if matches!(action, PlaybackAction::SetVolume | PlaybackAction::SetMute) {
                if accepted && matches!(action, PlaybackAction::SetVolume) {
                    self.notifications.last_phone_volume_at = Some(Instant::now());
                } else {
                    self.notifications.last_phone_volume_at = None;
                    if !accepted {
                        self.notifications.last_volume = None;
                    }
                }
            }
            accepted
        })
    }
    fn prepare_load(
        &self,
        command: Command,
        message: &Value,
        resolver: &QueueResolver,
    ) -> Option<Result<PreparedLoad, &'static str>> {
        self.id.as_ref()?;
        message["requestId"].as_number()?;
        let info = &message["queueServerInfo"];
        let supplied = info
            .is_object()
            .then(|| self.queue_server.updated_from_wire(info))
            .or_else(|| self.pending_server.clone());
        match command {
            Command::LoadCloudQueue => {
                let server = supplied.as_ref().unwrap_or(&self.queue_server);
                Some(
                    resolver
                        .resolve(message, server, None)
                        .map(|track| PreparedLoad {
                            track,
                            server: Some(server.clone()),
                            queue: message["queueInfo"].clone(),
                        }),
                )
            }
            Command::LoadMedia | Command::LoadMediaInfo => {
                Some(self.prepare_standalone(message, resolver, supplied))
            }
            _ => None,
        }
    }

    fn prepare_standalone(
        &self,
        message: &Value,
        resolver: &QueueResolver,
        supplied: Option<QueueServer>,
    ) -> Result<PreparedLoad, &'static str> {
        let track = queue::standalone_track(message).ok_or("invalid standalone audio track")?;
        if supplied.is_none() && !self.has_media() {
            return Err("standalone load requires a verified account");
        }
        if let Some(server) = &supplied {
            resolver.verify_account(server)?;
        }
        Ok(PreparedLoad {
            track,
            server: supplied,
            queue: Value::Null,
        })
    }

    fn take_desktop_ownership(&mut self) {
        self.owner = PlaybackOwner::Desktop(None);
        self.media = Value::Null;
        self.queue_neighbors = QueueNeighbors::default();
        self.playback_revisions = None;
        self.queue_revision = 0;
        self.notifications.pending_queue_notice = false;
        self.queued_successor = None;
        self.refresh_upcoming = false;
        self.notifications.notify_queue_refresh = false;
        self.notifications.last_status = None;
    }

    fn apply_load(&mut self, load: PreparedLoad, player: &dyn Player) -> bool {
        if !self.load_selection(load.track, player) {
            return false;
        }
        if let Some(server) = load.server {
            self.queue_server = server;
        }
        self.pending_server = None;
        self.owner = PlaybackOwner::Phone(load.queue);
        self.recovery.unavailable_skips = 0;
        self.notifications.notify_shuffle = false;
        self.notifications.last_shuffled = None;
        self.notifications.notify_repeat = false;
        self.notifications.last_repeat = None;
        self.update_repeat_policy();
        self.notifications.pending_queue_notice = self.queue_info().is_object();
        self.notifications.notify_queue_refresh = false;
        self.refresh_upcoming = self.queue_info().is_object();
        self.queue_revision = 0;
        true
    }

    fn media_message(&mut self, duration_ms: u64) -> Option<Value> {
        let duration = if duration_ms > 0 {
            duration_ms
        } else {
            self.media["metadata"]["duration"]
                .as_u64()
                .unwrap_or_default()
        };
        if self.notifications.sent_duration == Some(duration) {
            return None;
        }
        self.notifications.sent_duration = Some(duration);
        if duration > 0 {
            self.media["metadata"]["duration"] = json!(duration);
        }
        Some(json!({"command": "notifyMediaChanged", "mediaInfo": self.media}))
    }

    fn status_message(&mut self, status: PlaybackStatus) -> Option<Value> {
        if let Some((previous, sent)) = self.notifications.last_status
            && previous.state == status.state
            && (previous.position_ms == status.position_ms
                || (previous.position_ms.abs_diff(status.position_ms) < 1500
                    && sent.elapsed() < Duration::from_secs(1)))
        {
            return None;
        }
        self.notifications.last_status = Some((status, Instant::now()));
        let state = match status.state {
            PlaybackState::Idle | PlaybackState::Failed => "IDLE",
            PlaybackState::Buffering => "BUFFERING",
            PlaybackState::Paused | PlaybackState::Ended => "PAUSED",
            PlaybackState::Playing => "PLAYING",
        };
        Some(
            json!({"command": "notifyPlayerStatusChanged", "playerState": state, "progress": status.position_ms}),
        )
    }

    fn device_status_message(&mut self, status: PlaybackStatus) -> Option<Value> {
        if self
            .notifications
            .last_phone_volume_at
            .is_some_and(|changed| changed.elapsed() < Duration::from_millis(250))
        {
            return None;
        }
        let volume = (status.volume, status.muted);
        if self.notifications.last_volume == Some(volume) {
            return None;
        }
        self.notifications.last_volume = Some(volume);
        Some(json!({
            "command": "notifyDeviceStatusChanged",
            "volume": {"level": f64::from(status.volume) / 100.0, "mute": status.muted}
        }))
    }
}

fn queue_error(reason: &str) -> Value {
    json!({
        "command": "notifyQueueServerError",
        "errorCode": 0,
        "details": {"description": reason},
    })
}

pub(crate) fn position(value: &Value) -> Option<u64> {
    value
        .as_f64()
        .filter(|value| *value >= 0.0 && *value < u64::MAX as f64)
        .map(|value| value as u64)
}

#[derive(serde::Deserialize, Debug, Clone, Copy, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
enum Command {
    StartSession,
    EndSession,
    ResumeSession,
    UpdateServerInfo,
    LoadCloudQueue,
    LoadMedia,
    LoadMediaInfo,
    RefreshQueue,
    SelectQueueItem,
    Next,
    Previous,
    SetShuffle,
    SetRepeatMode,
    Play,
    Pause,
    Stop,
    Seek,
    SetVolume,
    SetMute,
    #[serde(other)]
    Unknown,
}
impl Command {
    fn parse(message: &Value) -> Option<Self> {
        serde::Deserialize::deserialize(&message["command"]).ok()
    }
    fn is_queue_command(self) -> bool {
        matches!(
            self,
            Self::RefreshQueue
                | Self::SelectQueueItem
                | Self::Next
                | Self::Previous
                | Self::SetShuffle
                | Self::SetRepeatMode
        )
    }
}
