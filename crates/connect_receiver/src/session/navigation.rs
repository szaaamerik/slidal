use super::*;
impl Session {
    pub(super) fn step(
        &mut self,
        direction: Direction,
        resolver: &QueueResolver,
        player: &dyn Player,
    ) -> bool {
        self.step_with_autoplay(direction, resolver, player, true)
    }

    pub(super) fn step_with_autoplay(
        &mut self,
        direction: Direction,
        resolver: &QueueResolver,
        player: &dyn Player,
        autoplay: bool,
    ) -> bool {
        let message = json!({
            "queueInfo": self.queue_info(),
            "currentMediaInfo": {
                "itemId": self.media["itemId"],
                "mediaId": self.media["mediaId"]
            }
        });
        match resolver.resolve_step(
            &message,
            &self.queue_server,
            direction,
            &self.queue_neighbors,
        ) {
            Ok(mut track) => {
                track.autoplay = autoplay;
                self.load_selection(track, player)
            }
            Err(reason) => {
                queue_trace(format_args!("step failed: {reason}"));
                eprintln!("Connect queue step: {reason}");
                if reason != queue::NO_PLAYABLE_NEIGHBOUR {
                    self.queue_error = Some(reason);
                }
                false
            }
        }
    }

    pub(super) fn record_queue_revision(&mut self, revision: u64) {
        let first = self
            .playback_revisions
            .as_ref()
            .map_or(revision, |range| *range.start());
        self.playback_revisions = Some(first..=revision);
    }

    pub(super) fn update_queue_neighborhood(&mut self, neighborhood: &mut QueueNeighborhood) {
        self.queue_neighbors = std::mem::take(&mut neighborhood.neighbors);
        if !neighborhood.playing_item_removed {
            self.queued_successor = neighborhood.next_track.take();
        }
        if self.can_step_next != neighborhood.can_next
            || self.media["policy"]["canPrevious"] != neighborhood.can_previous
        {
            self.can_step_next = neighborhood.can_next;
            self.media["policy"]["canPrevious"] = json!(neighborhood.can_previous);
            self.update_repeat_policy();
            self.notifications.sent_duration = None;
        }
    }

    pub(super) fn skip_removed_item(
        &mut self,
        neighborhood: QueueNeighborhood,
        state: PlaybackState,
        player: &dyn Player,
        resolver: &QueueResolver,
    ) -> bool {
        if !neighborhood.playing_item_removed || state == PlaybackState::Idle {
            return false;
        }
        if state == PlaybackState::Ended {
            self.handled_end = true;
        }
        let autoplay = state != PlaybackState::Paused;
        if let Some(mut track) = neighborhood.next_track {
            track.autoplay = autoplay;
            return self.load_selection(track, player);
        }
        if neighborhood.can_next
            || (self.repeat_mode() == RepeatMode::All && neighborhood.can_previous)
        {
            return self.step_with_autoplay(Direction::Next, resolver, player, autoplay);
        }
        player.control(self.key, PlaybackAction::Stop, 0);
        false
    }

    pub(super) fn advance_at_end(&mut self, resolver: &QueueResolver, player: &dyn Player) -> bool {
        if self.repeat_mode() == RepeatMode::One {
            player.control(self.key, PlaybackAction::Play, 0)
        } else {
            self.step(Direction::Next, resolver, player)
        }
    }

    pub(super) fn navigate(
        &mut self,
        command: QueueCommand,
        resolver: &QueueResolver,
        player: &dyn Player,
    ) -> bool {
        if !self.queue_info().is_object() {
            return false;
        }
        match command {
            QueueCommand::Next => self.step(Direction::Next, resolver, player),
            QueueCommand::Previous => self.step(Direction::Previous, resolver, player),
            QueueCommand::Select { revision, item_id }
                if revision != 0 && revision == self.queue_revision && !item_id.is_empty() =>
            {
                self.select_queue_item(&json!({"itemId": item_id}), resolver, player)
            }
            QueueCommand::Select { .. } => false,
            QueueCommand::Advanced { revision, item_id } => {
                if revision == 0
                    || item_id.is_empty()
                    || self
                        .playback_revisions
                        .as_ref()
                        .is_none_or(|range| !range.contains(&revision))
                {
                    queue_trace(format_args!("stale gapless advance revision={revision}"));
                    return false;
                }
                let track = match self.queued_successor.take() {
                    Some(track) if track.item_id == item_id => track,
                    _ => {
                        let Some(track) =
                            self.resolve_queue_item(&json!({"itemId": item_id}), resolver)
                        else {
                            return false;
                        };
                        track
                    }
                };
                queue_trace(format_args!("gapless advance revision={revision}"));
                self.commit_selection(track, |_| true)
            }
            QueueCommand::Shuffle(shuffled) => {
                let accepted = self.set_shuffle(shuffled, resolver);
                if !accepted {
                    player.shuffle_update(self.key, None);
                }
                accepted
            }
            QueueCommand::Repeat(mode) => {
                let accepted = self.set_repeat(mode, resolver);
                if !accepted {
                    player.repeat_update(self.key, None);
                }
                accepted
            }
        }
    }

    pub(super) fn set_shuffle(&mut self, shuffled: bool, resolver: &QueueResolver) -> bool {
        if self.queue_info()["shuffled"].as_bool() == Some(shuffled) {
            return true;
        }
        if let Err(reason) = resolver.set_shuffle(self.queue_info(), &self.queue_server, shuffled) {
            self.queue_error = Some(reason);
            return false;
        }
        let PlaybackOwner::Phone(queue) = &mut self.owner else {
            return false;
        };
        queue["shuffled"] = json!(shuffled);
        self.notifications.notify_shuffle = true;
        self.refresh_upcoming = true;
        self.queue_revision = 0;
        true
    }

    pub(super) fn sync_shuffle(&mut self, player: &dyn Player) {
        if self.queue_info().is_object() {
            let shuffled = self.queue_info()["shuffled"].as_bool().unwrap_or(false);
            if self.notifications.last_shuffled != Some(shuffled) {
                self.notifications.last_shuffled = Some(shuffled);
                player.shuffle_update(self.key, Some(shuffled));
            }
        }
    }

    fn repeat_mode(&self) -> RepeatMode {
        RepeatMode::from_wire(&self.queue_info()["repeatMode"])
    }

    pub(super) fn set_repeat(&mut self, mode: RepeatMode, resolver: &QueueResolver) -> bool {
        if self.repeat_mode() == mode {
            return true;
        }
        if let Err(reason) = resolver.set_repeat(self.queue_info(), &self.queue_server, mode) {
            self.queue_error = Some(reason);
            return false;
        }
        let PlaybackOwner::Phone(queue) = &mut self.owner else {
            return false;
        };
        queue["repeatMode"] = json!(mode.wire_value());
        self.notifications.notify_repeat = true;
        self.update_repeat_policy();
        self.notifications.sent_duration = None;
        true
    }

    pub(super) fn update_repeat_policy(&mut self) {
        self.media["policy"]["canNext"] =
            json!(self.can_step_next || self.repeat_mode() == RepeatMode::All);
    }

    pub(super) fn sync_repeat(&mut self, player: &dyn Player) {
        if self.queue_info().is_object() {
            let mode = self.repeat_mode();
            if self.notifications.last_repeat != Some(mode) {
                self.notifications.last_repeat = Some(mode);
                player.repeat_update(self.key, Some(mode));
            }
        }
    }

    pub(super) fn select_queue_item(
        &mut self,
        media: &Value,
        resolver: &QueueResolver,
        player: &dyn Player,
    ) -> bool {
        let Some(track) = self.resolve_queue_item(media, resolver) else {
            return false;
        };
        self.load_selection(track, player)
    }

    fn resolve_queue_item(&mut self, media: &Value, resolver: &QueueResolver) -> Option<Selection> {
        let request = json!({"queueInfo": self.queue_info(), "currentMediaInfo": media});
        match resolver.resolve(&request, &self.queue_server, None) {
            Ok(mut track) => {
                track.queue_step = true;
                Some(track)
            }
            Err(reason) => {
                self.queue_error = Some(reason);
                None
            }
        }
    }

    pub(super) fn load_selection(&mut self, track: Selection, player: &dyn Player) -> bool {
        let key = self.key;
        self.commit_selection(track, |track| {
            let loaded = player.load(key, track);
            queue_trace(format_args!("load accepted={loaded}"));
            loaded
        })
    }

    fn commit_selection(
        &mut self,
        track: Selection,
        accept: impl FnOnce(Selection) -> bool,
    ) -> bool {
        let can_step_next = track.can_next;
        let neighbors = track.neighbors.clone();
        let media = json!({
            "itemId": &track.item_id,
            "mediaId": track.track_id.to_string(),
            "mediaType": u8::from(track.is_video),
            "customData": "{}",
            "metadata": track.metadata,
            "policy": {"canNext": track.can_next, "canPrevious": track.can_previous}
        });
        if !accept(track) {
            return false;
        }
        self.queued_successor = None;
        self.playback_revisions = None;
        self.recovery.new_track();
        self.handled_end = false;
        self.queue_revision = 0;
        self.refresh_upcoming = self.queue_info().is_object();
        self.media = media;
        self.queue_neighbors = neighbors;
        self.can_step_next = can_step_next;
        self.update_repeat_policy();
        self.notifications.sent_duration = None;
        self.notifications.last_status = None;
        true
    }
}
