use super::*;
type Socket = tungstenite::WebSocket<StreamOwned<ServerConnection, TcpStream>>;
pub(crate) fn handshake(
    mut socket: TcpStream,
    config: Arc<ServerConfig>,
    resolver: Arc<QueueResolver>,
    player: Arc<dyn Player>,
    verified: &AtomicBool,
    casts: &Casts,
    authentication_deadline: Instant,
) -> Result<(), Box<dyn Error>> {
    socket.set_nonblocking(false)?;
    socket.set_read_timeout(Some(Duration::from_secs(5)))?;
    socket.set_write_timeout(Some(Duration::from_secs(5)))?;
    let mut tls = ServerConnection::new(config)?;
    tls.complete_io(&mut socket)
        .map_err(|error| format!("TLS handshake failed: {error}"))?;
    println!("TLS handshake succeeded ({:?})", tls.protocol_version());
    let mut websocket = tungstenite::accept_with_config(
        StreamOwned::new(tls, socket),
        Some(
            WebSocketConfig::default()
                .max_message_size(Some(MAX_MESSAGE_BYTES))
                .max_frame_size(Some(MAX_MESSAGE_BYTES)),
        ),
    )
    .map_err(|error| format!("WebSocket upgrade failed: {error}"))?;
    println!("WebSocket upgrade succeeded (HTTP 101)");
    websocket
        .get_mut()
        .sock
        .set_read_timeout(Some(Duration::from_millis(250)))?;
    let queue_sync = QueueSync::new(Arc::clone(&resolver), Arc::clone(&player))?;
    Connection {
        id: NEXT_CONNECTION.fetch_add(1, Ordering::Relaxed),
        session: Session::default(),
        queue_sync,
        mirror_worker: MirrorWorker::default(),
        resolver,
        player,
        verified,
        casts,
        authentication_deadline,
    }
    .receive(&mut websocket)
}

struct Connection<'a> {
    id: u64,
    session: Session,
    queue_sync: QueueSync,
    mirror_worker: MirrorWorker,
    resolver: Arc<QueueResolver>,
    player: Arc<dyn Player>,
    verified: &'a AtomicBool,
    casts: &'a Casts,
    authentication_deadline: Instant,
}

impl Drop for Connection<'_> {
    fn drop(&mut self) {
        self.queue_sync.cancel();
        self.mirror_worker.cancel();
        self.casts
            .disconnect(self.id, std::mem::take(&mut self.session));
    }
}

impl Connection<'_> {
    fn receive(&mut self, websocket: &mut Socket) -> Result<(), Box<dyn Error>> {
        let mut last_input = Instant::now();
        let mut last_ping = Instant::now();
        loop {
            let session = &mut self.session;
            let resolver = &self.resolver;
            let player = self.player.as_ref();
            let queue_sync = &self.queue_sync;
            let mirror_worker = &mut self.mirror_worker;
            let replacement = self.casts.replacement(session, self.id);
            if let Some(notify) = replacement {
                queue_sync.cancel();
                end_replaced_session(websocket, session, notify)?;
                return Ok(());
            }

            if session.has_media()
                && let Some(status) = player.status(session.key)
            {
                if status.desktop {
                    poll_desktop(
                        websocket,
                        session,
                        player,
                        status,
                        resolver,
                        mirror_worker,
                        queue_sync,
                    )?;
                } else if matches!(session.owner, PlaybackOwner::Phone(_))
                    && poll_phone(websocket, session, player, status, resolver, queue_sync)?
                {
                    continue;
                }
            }
            if last_input.elapsed() >= Duration::from_secs(90) {
                websocket.close(None)?;
                return Ok(());
            }
            if last_ping.elapsed() >= Duration::from_secs(20) {
                websocket.send(Message::Ping(Default::default()))?;
                last_ping = Instant::now();
            }
            let frame = match websocket.read() {
                Ok(frame) => frame,
                Err(tungstenite::Error::ConnectionClosed) => return Ok(()),
                Err(tungstenite::Error::Io(error))
                    if matches!(error.kind(), ErrorKind::WouldBlock | ErrorKind::TimedOut) =>
                {
                    continue;
                }
                Err(tungstenite::Error::Io(error)) => return Err(error.into()),
                Err(_) => return Err("WebSocket read failed".into()),
            };
            last_input = Instant::now();
            match frame {
                Message::Close(_) => {
                    websocket.flush()?;
                    return Ok(());
                }
                Message::Ping(_) => websocket.flush()?,
                Message::Text(text) => {
                    if !self.handle_message(websocket, &text)? {
                        return Ok(());
                    }
                }
                _ => {}
            }
        }
    }

    fn handle_message(
        &mut self,
        websocket: &mut Socket,
        text: &str,
    ) -> Result<bool, Box<dyn Error>> {
        let session = &mut self.session;
        let resolver = &self.resolver;
        let player = self.player.as_ref();
        let casts = self.casts;
        let connection = self.id;
        let queue_sync = &self.queue_sync;
        let Ok(message) = serde_json::from_str::<Value>(text) else {
            return Ok(true);
        };

        let Some(command) = Command::parse(&message) else {
            return Ok(true);
        };
        let standalone = matches!(command, Command::LoadMedia | Command::LoadMediaInfo);
        let prepared = if standalone || command == Command::LoadCloudQueue {
            session.prepare_load(command, &message, resolver)
        } else {
            None
        };
        let is_load = prepared.is_some();
        let reply = {
            let _handoff = matches!(prepared, Some(Ok(_))).then(|| casts.load.lock().unwrap());
            if !self.verified.load(Ordering::Acquire)
                && Instant::now() >= self.authentication_deadline
            {
                drop(_handoff);
                websocket.close(None)?;
                return Ok(false);
            }
            if let Some(notify) = casts.replacement(session, connection) {
                drop(_handoff);
                end_replaced_session(websocket, session, notify)?;
                return Ok(false);
            }

            if command == Command::ResumeSession {
                let reply = casts.resume(connection, session, &message);
                if reply
                    .as_ref()
                    .is_some_and(|value| value["command"] == "notifySessionResumed")
                {
                    queue_sync.cancel();
                }
                reply
            } else {
                let previous_revision = session.queue_revision;
                let new_cast = is_load && !session.has_media();
                let reply = session.reply(command, message, resolver, player, prepared);
                if (is_load || (previous_revision != 0 && session.queue_revision == 0))
                    && reply.as_ref().is_some_and(|reply| reply["resultCode"] == 0)
                {
                    queue_sync.cancel();

                    self.mirror_worker.cancel();
                    if new_cast && let Some(id) = &session.id {
                        casts.activate(connection, id);
                    }
                    if standalone {
                        player.queue_update(session.key, 0, QueuePhase::Empty, &[]);
                    }
                }

                if session.has_media() && session.id.is_none() {
                    queue_sync.cancel();
                    casts.clear(connection);
                    player.queue_update(session.key, 0, QueuePhase::Clear, &[]);
                }
                reply
            }
        };
        if let Some(reply) = reply {
            if session.has_media() {
                self.verified.store(true, Ordering::Release);
            }
            websocket.send(Message::Text(reply.to_string().into()))?;
            if reply["command"] == "notifySessionEnded" {
                websocket.close(None)?;
                return Ok(false);
            }
        }
        if let Some(reason) = session.queue_error.take() {
            websocket.send(Message::Text(queue_error(reason).to_string().into()))?;
        }
        Ok(true)
    }
}
fn end_replaced_session(
    websocket: &mut Socket,
    session: &Session,
    notify: bool,
) -> Result<(), Box<dyn Error>> {
    if notify {
        let reply =
            json!({"command": "notifySessionEnded", "sessionId": session.id, "suspended": false});
        websocket.send(Message::Text(reply.to_string().into()))?;
    }
    websocket.close(None)?;
    Ok(())
}

fn poll_desktop(
    websocket: &mut Socket,
    session: &mut Session,
    player: &dyn Player,
    status: PlaybackStatus,
    resolver: &Arc<QueueResolver>,
    mirror_worker: &mut MirrorWorker,
    queue_sync: &QueueSync,
) -> Result<(), Box<dyn Error>> {
    if !session.desktop() {
        session.take_desktop_ownership();
        queue_sync.cancel();
    }

    let PlaybackOwner::Desktop(slot) = &mut session.owner else {
        return Ok(());
    };
    let revision = slot.as_ref().map_or(0, |mirror| mirror.snapshot.revision);
    let update = player.mirror_snapshot(session.key, revision);
    let changed = update.is_some();

    if let Some(snapshot) = update {
        if snapshot.entries.is_empty() {
            *slot = None;
            mirror_worker.cancel();
            session.notifications.last_status = None;
        } else if let Some(mirror) = slot {
            mirror.update(snapshot);
        } else {
            *slot = Some(Mirror::new(snapshot));
            session.notifications.last_status = None;
        }
    }
    let Some(mirror) = slot else {
        if changed {
            websocket.send(Message::Text(
                json!({"command":"notifyPlayerStatusChanged","playerState":"IDLE","progress":0})
                    .to_string()
                    .into(),
            ))?;
        }
        return Ok(());
    };
    let error = mirror_worker.poll(mirror, resolver, &session.queue_server);
    let messages = mirror.messages(status.duration_ms);
    if let Some(reason) = error {
        websocket.send(Message::Text(queue_error(reason).to_string().into()))?;
    }
    for message in messages {
        websocket.send(Message::Text(message.to_string().into()))?;
    }
    send_status(websocket, session, status)
}
fn send_status(
    websocket: &mut Socket,
    session: &mut Session,
    status: PlaybackStatus,
) -> Result<(), Box<dyn Error>> {
    if let Some(update) = session.status_message(status) {
        websocket.send(Message::Text(update.to_string().into()))?;
    }
    if let Some(update) = session.device_status_message(status) {
        websocket.send(Message::Text(update.to_string().into()))?;
    }
    Ok(())
}
fn poll_phone(
    websocket: &mut Socket,
    session: &mut Session,
    player: &dyn Player,
    status: PlaybackStatus,
    resolver: &QueueResolver,
    queue_sync: &QueueSync,
) -> Result<bool, Box<dyn Error>> {
    if sync_queue(websocket, session, player, status, resolver, queue_sync)? {
        return Ok(true);
    }
    if let Some(command) = player.queue_command(session.key) {
        let previous_revision = session.queue_revision;
        if session.navigate(command, resolver, player) {
            if previous_revision != 0 && session.queue_revision == 0 {
                queue_sync.cancel();
            }
            return Ok(true);
        }
        if let Some(reason) = session.queue_error.take() {
            websocket.send(Message::Text(queue_error(reason).to_string().into()))?;
        }
    }

    if recover(websocket, session, player, status, resolver, queue_sync)? {
        return Ok(true);
    }
    if status.state == PlaybackState::Ended
        && !session.handled_end
        && session.queue_info().is_object()
    {
        session.handled_end = true;
        let advanced = session.advance_at_end(resolver, player);
        if advanced {
            if session.queue_revision == 0 {
                queue_sync.cancel();
            }
            return Ok(true);
        }
        if let Some(reason) = session.queue_error.take() {
            websocket.send(Message::Text(queue_error(reason).to_string().into()))?;
        }
    }
    if status.state != PlaybackState::Ended {
        session.handled_end = false;
    }
    if std::mem::take(&mut session.notifications.pending_queue_notice) {
        let message = json!({"command": "notifyQueueChanged", "queueInfo": session.queue_info()});
        websocket.send(Message::Text(message.to_string().into()))?;
    }
    if let Some(media) = session.media_message(status.duration_ms) {
        websocket.send(Message::Text(media.to_string().into()))?;
    }

    send_status(websocket, session, status)?;
    Ok(false)
}
fn recover(
    websocket: &mut Socket,
    session: &mut Session,
    player: &dyn Player,
    status: PlaybackStatus,
    resolver: &QueueResolver,
    queue_sync: &QueueSync,
) -> Result<bool, Box<dyn Error>> {
    let queued = session.queue_info().is_object();
    let (failure, action) = session.recovery.observe(status, queued, Instant::now());
    let failed_media = failure.and_then(|_| session.media_message(status.duration_ms));
    let recovered = match action {
        Some(RecoveryAction::Retry(id)) => player.control(session.key, PlaybackAction::Retry, id),
        Some(RecoveryAction::SkipUnavailable { autoplay }) => {
            let advanced = session.step_with_autoplay(Direction::Next, resolver, player, autoplay);
            if advanced {
                queue_sync.cancel();
            }
            advanced
        }
        None => false,
    };
    if let Some(failure) = failure {
        if let Some(media) = failed_media {
            websocket.send(Message::Text(media.to_string().into()))?;
        }
        let notice = json!({"command": "notifyPlaybackError", "statusCode": failure.status_code()});
        websocket.send(Message::Text(notice.to_string().into()))?;
    }
    if let Some(reason) = session.queue_error.take() {
        websocket.send(Message::Text(queue_error(reason).to_string().into()))?;
    }

    Ok(recovered)
}
fn sync_queue(
    websocket: &mut Socket,
    session: &mut Session,
    player: &dyn Player,
    status: PlaybackStatus,
    resolver: &QueueResolver,
    queue_sync: &QueueSync,
) -> Result<bool, Box<dyn Error>> {
    session.sync_shuffle(player);
    session.sync_repeat(player);
    for (changed, reason) in [
        (
            std::mem::take(&mut session.notifications.notify_shuffle),
            "SHUFFLE_CHANGED",
        ),
        (
            std::mem::take(&mut session.notifications.notify_repeat),
            "REPEAT_MODE_CHANGED",
        ),
    ] {
        if !changed {
            continue;
        }
        let message = json!({
            "command": "notifyQueueItemsChanged",
            "queueInfo": session.queue_info(),
            "reason": reason,
        });
        websocket.send(Message::Text(message.to_string().into()))?;
    }
    if std::mem::take(&mut session.refresh_upcoming)
        && let Some(anchor) = session.media["itemId"].as_str()
    {
        session.queue_revision = queue_sync.refresh(
            session.key,
            session.queue_info().clone(),
            session.queue_server.clone(),
            anchor.to_owned(),
            session.queue_neighbors.clone(),
        );
        session.record_queue_revision(session.queue_revision);
    }
    for (revision, event) in queue_sync.events() {
        if revision != session.queue_revision {
            continue;
        }
        let result = match event {
            QueueSyncEvent::Neighborhood(mut neighborhood) => {
                queue_trace(format_args!(
                    "revision={revision} removed={} successor={} can_next={}",
                    neighborhood.playing_item_removed,
                    neighborhood.next_track.is_some(),
                    neighborhood.can_next
                ));
                session.update_queue_neighborhood(&mut neighborhood);
                let advanced =
                    session.skip_removed_item(neighborhood, status.state, player, resolver);
                if advanced {
                    queue_sync.cancel();
                    return Ok(true);
                }
                if let Some(reason) = session.queue_error.take() {
                    websocket.send(Message::Text(queue_error(reason).to_string().into()))?;
                }
                continue;
            }
            QueueSyncEvent::Finished(result) => result,
        };
        let message = match result {
            Err(reason) => {
                queue_trace(format_args!("refresh failed: {reason}"));
                Some(queue_error(reason))
            }
            Ok(()) if session.notifications.notify_queue_refresh => Some(json!({
                "command": "notifyQueueItemsChanged",
                "queueInfo": session.queue_info(),
                "reason": "REFRESH_REQUESTED",
            })),
            Ok(()) => None,
        };
        session.notifications.notify_queue_refresh = false;
        if let Some(message) = message {
            if let Some(media) = session.media_message(status.duration_ms) {
                websocket.send(Message::Text(media.to_string().into()))?;
            }
            websocket.send(Message::Text(message.to_string().into()))?;
        }
    }
    Ok(false)
}
