use super::*;
#[derive(Clone, Copy, Default, PartialEq, Eq)]
pub(super) struct PlaybackRecovery {
    last_failure: Option<u64>,
    retry_at: Option<Instant>,
    retried_current: bool,
    pub(super) unavailable_skips: u8,
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub(super) enum RecoveryAction {
    Retry(u64),
    SkipUnavailable { autoplay: bool },
}

impl PlaybackRecovery {
    pub(super) fn new_track(&mut self) {
        self.retry_at = None;
        self.retried_current = false;
    }

    pub(super) fn observe(
        &mut self,
        status: PlaybackStatus,
        queued: bool,
        now: Instant,
    ) -> (Option<PlaybackFailureKind>, Option<RecoveryAction>) {
        let Some(failure) = status
            .failure
            .filter(|_| status.state == PlaybackState::Failed)
        else {
            self.retry_at = None;
            if matches!(status.state, PlaybackState::Playing | PlaybackState::Paused) {
                self.unavailable_skips = 0;
            }
            return (None, None);
        };
        if self.last_failure != Some(failure.id) {
            self.last_failure = Some(failure.id);
            self.retry_at = None;
            let action = match failure.kind {
                PlaybackFailureKind::Temporary if !self.retried_current => {
                    self.retry_at = Some(now + PLAYBACK_RETRY_DELAY);
                    None
                }
                PlaybackFailureKind::Unavailable
                    if queued && self.unavailable_skips < MAX_UNAVAILABLE_SKIPS =>
                {
                    self.unavailable_skips += 1;
                    Some(RecoveryAction::SkipUnavailable {
                        autoplay: failure.autoplay,
                    })
                }
                _ => None,
            };
            return (Some(failure.kind), action);
        }
        if self.retry_at.is_some_and(|deadline| now >= deadline) {
            self.retry_at = None;
            self.retried_current = true;
            return (None, Some(RecoveryAction::Retry(failure.id)));
        }
        (None, None)
    }
}
