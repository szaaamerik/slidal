use super::*;

#[derive(Clone, Copy)]
#[repr(u8)]
pub enum PlaybackAction {
    Play = 1,
    Pause,
    Seek,
    Stop,
    SetVolume,
    SetMute,
    Retry,
    Next,
    Previous,
    Select,
    SetShuffle,
    SetRepeat,
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum PlaybackState {
    Idle,
    Buffering,
    Paused,
    Playing,
    Ended,
    Failed,
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum PlaybackFailureKind {
    Unavailable,
    Temporary,
    Authentication,
    Permanent,
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub struct PlaybackFailure {
    pub kind: PlaybackFailureKind,
    pub id: u64,
    pub autoplay: bool,
}

impl PlaybackFailureKind {
    pub(crate) fn status_code(self) -> &'static str {
        match self {
            Self::Unavailable => "TRACK_UNAVAILABLE",
            Self::Temporary => "NETWORK_ERROR",
            Self::Authentication => "AUTHENTICATION_REQUIRED",
            Self::Permanent => "PLAYBACK_ERROR",
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub struct PlaybackStatus {
    pub position_ms: u64,
    pub duration_ms: u64,
    pub state: PlaybackState,
    pub volume: u8,
    pub muted: bool,
    pub failure: Option<PlaybackFailure>,
    pub desktop: bool,
}

pub enum QueueCommand {
    Next,
    Previous,
    Select { revision: u64, item_id: String },
    Advanced { revision: u64, item_id: String },
    Shuffle(bool),
    Repeat(RepeatMode),
}

#[derive(Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum RepeatMode {
    Off,
    One,
    All,
}

impl RepeatMode {
    pub(crate) fn from_wire(value: &Value) -> Self {
        match value.as_str() {
            Some("ONE") => Self::One,
            Some("ALL") => Self::All,
            _ => Self::Off,
        }
    }

    pub(crate) fn wire_value(self) -> &'static str {
        match self {
            Self::Off => "NONE",
            Self::One => "ONE",
            Self::All => "ALL",
        }
    }

    pub(crate) fn server_value(self) -> &'static str {
        match self {
            Self::Off => "off",
            Self::One => "one",
            Self::All => "all",
        }
    }
}

pub trait Player: Send + Sync + 'static {
    fn load(&self, session: u64, track: Selection) -> bool;

    fn control(&self, _: u64, _: PlaybackAction, _: u64) -> bool {
        false
    }

    fn status(&self, _: u64) -> Option<PlaybackStatus> {
        None
    }

    fn mirror_snapshot(&self, _: u64, _: u32) -> Option<MirrorSnapshot> {
        None
    }

    fn mirror_control(&self, _: u64, _: PlaybackAction, _: u64) -> bool {
        false
    }

    fn queue_update(&self, _: u64, _: u64, _: QueuePhase, _: &[Value]) {}

    fn queue_command(&self, _: u64) -> Option<QueueCommand> {
        None
    }

    fn shuffle_update(&self, _: u64, _: Option<bool>) {}

    fn repeat_update(&self, _: u64, _: Option<RepeatMode>) {}
}

impl<T: Fn(Selection) -> bool + Send + Sync + 'static> Player for T {
    fn load(&self, _: u64, track: Selection) -> bool {
        self(track)
    }
}
