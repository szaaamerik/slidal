use crate::{
    MirrorEntry, MirrorSnapshot, PlaybackAction, PlaybackFailure, PlaybackFailureKind,
    PlaybackState, PlaybackStatus, Player, QueueCommand, QueuePhase, Receiver, RepeatMode,
    Selection, ServiceConfig,
};
use std::{
    ffi::{CStr, c_char, c_void},
    panic,
    path::Path,
    ptr,
};
use uuid::Uuid;

type LoadTrack = extern "C" fn(*mut c_void, u64, u64, u64, u8, u8, *const u8, usize) -> u8;
type Control = extern "C" fn(*mut c_void, u64, u8, u64, u8) -> u8;
type Status = extern "C" fn(
    *mut c_void,
    u64,
    *mut u64,
    *mut u64,
    *mut u8,
    *mut u8,
    *mut u8,
    *mut u8,
    *mut u64,
    *mut u8,
    *mut u8,
) -> u8;
type MirrorResult = extern "C" fn(
    *mut c_void,
    u32,
    *const c_char,
    *const c_char,
    *const c_char,
    *const MirrorEntry,
    usize,
    u8,
    u8,
    u8,
);
type Mirror = extern "C" fn(*mut c_void, u64, u32, *mut c_void, MirrorResult);
type Queue = extern "C" fn(*mut c_void, u64, u64, u8, *const u8, usize);
type PollQueueCommand = extern "C" fn(*mut c_void, u64, *mut u64, *mut u8, usize, *mut usize) -> u8;
type QueueSetting = extern "C" fn(*mut c_void, u64, u8, u8);

struct Callback {
    load: LoadTrack,
    control: Control,
    status: Status,
    queue: Queue,
    command: PollQueueCommand,
    setting: QueueSetting,
    mirror: Mirror,
    context: usize,
}

impl Player for Callback {
    fn queue_command(&self, session: u64) -> Option<QueueCommand> {
        let mut item_id = [0; 1024];
        let mut length = 0;
        let mut revision = 0;
        match (self.command)(
            self.context as *mut c_void,
            session,
            &mut revision,
            item_id.as_mut_ptr(),
            item_id.len(),
            &mut length,
        ) {
            1 => Some(QueueCommand::Next),
            2 => Some(QueueCommand::Previous),
            3 => Some(QueueCommand::Select {
                revision,
                item_id: std::str::from_utf8(item_id.get(..length)?).ok()?.to_owned(),
            }),
            4 => Some(QueueCommand::Shuffle(false)),
            5 => Some(QueueCommand::Shuffle(true)),
            6 => Some(QueueCommand::Repeat(RepeatMode::Off)),
            7 => Some(QueueCommand::Repeat(RepeatMode::One)),
            8 => Some(QueueCommand::Repeat(RepeatMode::All)),
            9 => Some(QueueCommand::Advanced {
                revision,
                item_id: std::str::from_utf8(item_id.get(..length)?).ok()?.to_owned(),
            }),
            _ => None,
        }
    }

    fn shuffle_update(&self, session: u64, shuffled: Option<bool>) {
        (self.setting)(
            self.context as *mut c_void,
            session,
            0,
            shuffled.map_or(2, u8::from),
        );
    }

    fn repeat_update(&self, session: u64, mode: Option<RepeatMode>) {
        (self.setting)(
            self.context as *mut c_void,
            session,
            1,
            mode.map_or(3, |mode| mode as u8),
        );
    }

    fn queue_update(
        &self,
        session: u64,
        revision: u64,
        phase: QueuePhase,
        rows: &[serde_json::Value],
    ) {
        if let Ok(bytes) = serde_json::to_vec(rows) {
            (self.queue)(
                self.context as *mut c_void,
                session,
                revision,
                phase as u8,
                bytes.as_ptr(),
                bytes.len(),
            );
        }
    }

    fn load(&self, session: u64, track: Selection) -> bool {
        let metadata = crate::queue::wire_track(
            track.track_id,
            &track.item_id,
            &track.metadata,
            track.is_video,
        );
        let Ok(bytes) = serde_json::to_vec(&metadata) else {
            return false;
        };
        (self.load)(
            self.context as *mut c_void,
            session,
            track.track_id,
            track.position_ms,
            track.autoplay.into(),
            track.queue_step.into(),
            bytes.as_ptr(),
            bytes.len(),
        ) != 0
    }

    fn control(&self, session: u64, action: PlaybackAction, position: u64) -> bool {
        (self.control)(
            self.context as *mut c_void,
            session,
            action as u8,
            position,
            0,
        ) != 0
    }

    fn mirror_control(&self, session: u64, action: PlaybackAction, value: u64) -> bool {
        (self.control)(self.context as *mut c_void, session, action as u8, value, 1) != 0
    }

    fn mirror_snapshot(&self, session: u64, revision: u32) -> Option<MirrorSnapshot> {
        extern "C" fn receive(
            destination: *mut c_void,
            revision: u32,
            title: *const c_char,
            artist: *const c_char,
            album: *const c_char,
            entries: *const MirrorEntry,
            count: usize,
            can_previous: u8,
            shuffled: u8,
            repeat: u8,
        ) {
            let string = |value| {
                unsafe { CStr::from_ptr(value) }
                    .to_string_lossy()
                    .into_owned()
            };
            let snapshot = MirrorSnapshot {
                revision,
                title: string(title),
                artist: string(artist),
                album: string(album),
                entries: if count == 0 {
                    std::sync::Arc::from([])
                } else {
                    std::sync::Arc::from(unsafe { std::slice::from_raw_parts(entries, count) })
                },
                can_previous: can_previous != 0,
                shuffled: shuffled != 0,
                repeat: match repeat {
                    1 => RepeatMode::One,
                    2 => RepeatMode::All,
                    _ => RepeatMode::Off,
                },
            };
            unsafe { *destination.cast::<Option<MirrorSnapshot>>() = Some(snapshot) };
        }
        let mut snapshot = None;
        (self.mirror)(
            self.context as *mut c_void,
            session,
            revision,
            (&mut snapshot as *mut Option<MirrorSnapshot>).cast(),
            receive,
        );
        snapshot
    }

    fn status(&self, session: u64) -> Option<PlaybackStatus> {
        let mut position_ms = 0;
        let mut duration_ms = 0;
        let mut state = 0;
        let mut volume = 0;
        let mut muted = 0;
        let mut failure = 0;
        let mut failure_id = 0;
        let mut autoplay = 0;
        let mut desktop = 0;
        if (self.status)(
            self.context as *mut c_void,
            session,
            &mut position_ms,
            &mut duration_ms,
            &mut state,
            &mut volume,
            &mut muted,
            &mut failure,
            &mut failure_id,
            &mut autoplay,
            &mut desktop,
        ) == 0
        {
            return None;
        }
        let state = match state {
            0 => PlaybackState::Idle,
            1 => PlaybackState::Buffering,
            2 => PlaybackState::Paused,
            3 => PlaybackState::Playing,
            4 => PlaybackState::Ended,
            5 => PlaybackState::Failed,
            _ => return None,
        };
        let failure = match failure {
            1 => Some(PlaybackFailureKind::Unavailable),
            2 => Some(PlaybackFailureKind::Temporary),
            3 => Some(PlaybackFailureKind::Authentication),
            4 => Some(PlaybackFailureKind::Permanent),
            _ => None,
        }
        .map(|kind| PlaybackFailure {
            kind,
            id: failure_id,
            autoplay: autoplay != 0,
        });
        Some(PlaybackStatus {
            position_ms,
            duration_ms,
            state,
            volume,
            muted: muted != 0,
            failure,
            desktop: desktop != 0,
        })
    }
}

type Startup = extern "C" fn(*mut c_void, u16, u8, *const c_char);

fn report(callback: Startup, context: *mut c_void, port: u16, field: u8, message: &str) {
    let message = std::ffi::CString::new(message).unwrap_or_default();
    callback(context, port, field, message.as_ptr());
}

#[unsafe(no_mangle)]
extern "C" fn slidal_connect_addresses(
    text: *const u8,
    length: usize,
    context: *mut c_void,
    append: extern "C" fn(*mut c_void, *const u8, usize),
) -> bool {
    use crate::admission::AddressAllowlist;
    let Ok(text) = std::str::from_utf8(unsafe { std::slice::from_raw_parts(text, length) }) else {
        return false;
    };
    for entry in AddressAllowlist::entries(text) {
        append(context, entry.as_ptr(), entry.len());
    }
    AddressAllowlist::invalid_entry(text).is_none()
}

#[unsafe(no_mangle)]
extern "C" fn slidal_connect_validate(
    cert: *const c_char,
    key: *const c_char,
    addresses: *const c_char,
    port: u16,
    startup: Startup,
    context: *mut c_void,
) -> bool {
    panic::catch_unwind(|| {
        let path = |value| unsafe { CStr::from_ptr(value) }.to_str().map(Path::new);
        let addresses = unsafe { CStr::from_ptr(addresses) }.to_string_lossy();
        if let Some(entry) = crate::admission::AddressAllowlist::invalid_entry(&addresses) {
            report(startup, context, 0, 3, entry);
            return false;
        }
        if unsafe { CStr::from_ptr(cert) }.to_bytes().is_empty()
            || unsafe { CStr::from_ptr(key) }.to_bytes().is_empty()
        {
            return true;
        }
        let result = path(cert).and_then(|cert| path(key).map(|key| (cert, key)));
        let result = result
            .map_err(|error| -> Box<dyn std::error::Error> { Box::new(error) })
            .and_then(|(cert, key)| crate::tls_config(cert, key));
        if let Err(error) = result {
            report(startup, context, 0, 1, &error.to_string());
            return false;
        }
        if port != 0 {
            if let Err(error) = crate::admission::listen(port) {
                report(startup, context, 0, 2, &error.to_string());
                return false;
            }
        }
        true
    })
    .unwrap_or(false)
}

#[repr(C)]
struct PlayerCallbacks {
    version: u32,
    size: usize,
    load: Option<LoadTrack>,
    control: Option<Control>,
    status: Option<Status>,
    queue: Option<Queue>,
    command: Option<PollQueueCommand>,
    setting: Option<QueueSetting>,
    mirror: Option<Mirror>,
    context: *mut c_void,
}
#[unsafe(no_mangle)]
extern "C" fn slidal_connect_start(
    cert: *const c_char,
    key: *const c_char,
    name: *const c_char,
    addresses: *const c_char,
    port: u16,
    startup: Startup,
    startup_context: *mut c_void,
    account_id: u64,
    callbacks: *const PlayerCallbacks,
) -> *mut Receiver {
    if callbacks.is_null() || name.is_null() || addresses.is_null() {
        return ptr::null_mut();
    }
    unsafe {
        if (*callbacks).version != 1 || (*callbacks).size != std::mem::size_of::<PlayerCallbacks>()
        {
            return ptr::null_mut();
        }
    }
    let callbacks = unsafe { &*callbacks };
    let context = callbacks.context;
    let (
        Some(load),
        Some(control),
        Some(status),
        Some(queue),
        Some(command),
        Some(setting),
        Some(mirror),
    ) = (
        callbacks.load,
        callbacks.control,
        callbacks.status,
        callbacks.queue,
        callbacks.command,
        callbacks.setting,
        callbacks.mirror,
    )
    else {
        return ptr::null_mut();
    };
    if cert.is_null() || key.is_null() || context.is_null() || account_id == 0 {
        return ptr::null_mut();
    }

    panic::catch_unwind(|| {
        let cert = unsafe { CStr::from_ptr(cert) }.to_str()?;
        let key = unsafe { CStr::from_ptr(key) }.to_str()?;
        let id = Uuid::new_v4().simple().to_string();
        let host = format!("slidal-{}.local.", &id[..8]);
        let callback = Callback {
            load,
            control,
            status,
            queue,
            command,
            setting,
            mirror,
            context: context as usize,
        };
        let service = ServiceConfig {
            name: unsafe { CStr::from_ptr(name) }.to_str()?,
            host: &host,
            id: &id,
            port,
        };
        Receiver::start_configured(
            &service,
            Path::new(cert),
            Path::new(key),
            Some(account_id),
            callback,
            &unsafe { CStr::from_ptr(addresses) }.to_string_lossy(),
        )
        .map(|receiver| {
            report(startup, startup_context, receiver._listener.port, 0, "");
            Box::into_raw(Box::new(receiver))
        })
    })
    .map_or(ptr::null_mut(), |result| {
        result.unwrap_or_else(|error| {
            let field = if error
                .downcast_ref::<std::io::Error>()
                .is_some_and(|error| error.kind() == std::io::ErrorKind::AddrInUse)
            {
                2
            } else {
                0
            };
            report(startup, startup_context, 0, field, &error.to_string());
            ptr::null_mut()
        })
    })
}

#[unsafe(no_mangle)]
extern "C" fn slidal_connect_stop(receiver: *mut Receiver) {
    if !receiver.is_null() {
        let _ = panic::catch_unwind(panic::AssertUnwindSafe(|| {
            drop(unsafe { Box::from_raw(receiver) });
        }));
    }
}
