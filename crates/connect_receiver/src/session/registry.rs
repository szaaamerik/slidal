use super::*;
use std::sync::Condvar;

struct Cast {
    id: String,
    connection: u64,
    parked: Option<(Box<Session>, Instant)>,
    transferring: bool,
}

#[derive(Default)]
pub(crate) struct Casts {
    active: Mutex<Option<Cast>>,
    ready: Condvar,
    pub(super) load: Mutex<()>,
}

impl Casts {
    pub(super) fn replacement(&self, session: &Session, connection: u64) -> Option<bool> {
        if !session.has_media() {
            return None;
        }
        match self.active.lock().unwrap().as_ref() {
            Some(cast) if cast.connection == connection => cast.transferring.then_some(false),
            _ => Some(true),
        }
    }
    pub(super) fn activate(&self, connection: u64, id: &str) {
        *self.active.lock().unwrap() = Some(Cast {
            id: id.to_owned(),
            connection,
            parked: None,
            transferring: false,
        });
        self.ready.notify_all();
    }
    pub(super) fn clear(&self, connection: u64) {
        let mut active = self.active.lock().unwrap();
        if active
            .as_ref()
            .is_some_and(|cast| cast.connection == connection)
        {
            *active = None;
            self.ready.notify_all();
        }
    }
    pub(super) fn disconnect(&self, connection: u64, session: Session) {
        let mut active = self.active.lock().unwrap();
        if let Some(cast) = active.as_mut().filter(|cast| cast.connection == connection) {
            cast.parked = Some((Box::new(session), Instant::now() + RESUME_TIMEOUT));
            self.ready.notify_all();
        }
    }
    pub(crate) fn expire(&self, player: &dyn Player) {
        let expired = {
            let mut active = self.active.lock().unwrap();
            active.take_if(|cast| {
                cast.parked
                    .as_ref()
                    .is_some_and(|(_, deadline)| Instant::now() >= *deadline)
            })
        };
        if let Some(Cast {
            parked: Some((session, _)),
            ..
        }) = expired
        {
            player.queue_update(session.key, 0, QueuePhase::Clear, &[]);
        }
    }
    fn claim(&self, connection: u64, id: &str, session: &mut Session) -> bool {
        let mut active = self.active.lock().unwrap();
        let Some(cast) = active
            .as_mut()
            .filter(|cast| cast.id == id && !cast.transferring)
        else {
            return false;
        };
        if cast.connection == connection {
            return true;
        }
        cast.transferring = true;
        let (mut active, _) = self
            .ready
            .wait_timeout_while(active, Duration::from_secs(5), |active| {
                active
                    .as_ref()
                    .is_some_and(|cast| cast.id == id && cast.parked.is_none())
            })
            .unwrap();
        let Some(cast) = active.as_mut().filter(|cast| cast.id == id) else {
            return false;
        };
        cast.transferring = false;
        if !cast
            .parked
            .as_ref()
            .is_some_and(|(_, deadline)| Instant::now() < *deadline)
        {
            return false;
        }
        let Some((saved, _)) = cast.parked.take() else {
            return false;
        };
        cast.connection = connection;
        *session = *saved;
        true
    }
    pub(super) fn resume(
        &self,
        connection: u64,
        session: &mut Session,
        message: &Value,
    ) -> Option<Value> {
        if !message["sessionId"]
            .as_str()
            .is_some_and(|id| self.claim(connection, id, session))
        {
            return Some(json!({
                "command": "notifySessionError",
                "requestedCommand": "resumeSession",
                "error": "Invalid SessionId"
            }));
        };

        session.notifications = Notifications::default();
        session.queue_revision = 0;
        session.queue_error = None;
        session.refresh_upcoming = session.queue_info().is_object();
        session.notifications.pending_queue_notice = session.refresh_upcoming;
        if let PlaybackOwner::Desktop(Some(mirror)) = &mut session.owner {
            mirror.resync();
        }
        Some(json!({"command": "notifySessionResumed", "sessionId": session.id}))
    }
}
