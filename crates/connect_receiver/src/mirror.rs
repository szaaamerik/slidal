use crate::queue_auth::QueueServer;
use crate::{RepeatMode, queue::QueueResolver};
use serde_json::{Value, json};
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

static NEXT_EPOCH: AtomicU64 = AtomicU64::new(1);

#[derive(Clone, Copy)]
#[repr(C)]
pub struct MirrorEntry {
    pub media_id: u64,
    pub queue_index: u32,
    pub media_type: u8,
}

#[derive(Clone)]
pub struct MirrorSnapshot {
    pub revision: u32,
    pub title: String,
    pub artist: String,
    pub album: String,
    pub entries: Arc<[MirrorEntry]>,
    pub can_previous: bool,
    pub shuffled: bool,
    pub repeat: RepeatMode,
}

pub(crate) struct MirrorQueue {
    pub id: String,
    pub items: Vec<(u64, u8, String)>,
}

impl MirrorQueue {
    fn matching_items(&self, snapshot: &MirrorSnapshot) -> Option<&[(u64, u8, String)]> {
        let start = self.items.len().checked_sub(snapshot.entries.len())?;
        let items = &self.items[start..];
        items
            .iter()
            .zip(snapshot.entries.iter())
            .all(|(item, entry)| (item.0, item.1) == (entry.media_id, entry.media_type))
            .then_some(items)
    }
}

pub(crate) struct Mirror {
    pub snapshot: MirrorSnapshot,
    pub queue: Option<MirrorQueue>,
    pub announce_queue: bool,
    announce_shuffle: bool,
    announce_repeat: bool,
    announce_media: bool,
    resend_at: Option<Instant>,
    last_duration: Option<u64>,
    upload_failed: bool,
    epoch: u64,
}

impl Mirror {
    pub fn new(snapshot: MirrorSnapshot) -> Self {
        Self {
            snapshot,
            queue: None,
            announce_queue: false,
            announce_shuffle: false,
            announce_repeat: false,
            announce_media: true,
            resend_at: None,
            last_duration: None,
            upload_failed: false,
            epoch: NEXT_EPOCH.fetch_add(1, Ordering::Relaxed),
        }
    }

    pub fn update(&mut self, mut snapshot: MirrorSnapshot) {
        if self
            .snapshot
            .entries
            .iter()
            .map(|e| (e.media_id, e.media_type))
            .ne(snapshot.entries.iter().map(|e| (e.media_id, e.media_type)))
        {
            self.epoch = NEXT_EPOCH.fetch_add(1, Ordering::Relaxed);
            self.upload_failed = false;
        } else if self
            .snapshot
            .entries
            .iter()
            .map(|e| e.queue_index)
            .eq(snapshot.entries.iter().map(|e| e.queue_index))
        {
            snapshot.entries = Arc::clone(&self.snapshot.entries);
        }

        self.announce_shuffle |= self.snapshot.shuffled != snapshot.shuffled;
        self.announce_repeat |= self.snapshot.repeat != snapshot.repeat;
        if self
            .queue
            .as_ref()
            .is_some_and(|queue| queue.matching_items(&snapshot).is_none())
        {
            self.queue = None;
            self.announce_queue = false;
            self.resend_at = None;
        }
        self.snapshot = snapshot;
        self.announce_media = true;
    }

    pub fn resync(&mut self) {
        self.upload_failed = false;
        self.announce_queue = self.queue.is_some();
        self.announce_media = true;
    }

    pub fn messages(&mut self, duration_ms: u64) -> Vec<Value> {
        let mut messages = Vec::new();
        if let Some(queue) = &self.queue {
            let queue_info = json!({
                "queueId": queue.id, "repeatMode": self.snapshot.repeat.wire_value(), "shuffled": self.snapshot.shuffled,
                "maxBeforeSize": 10, "maxAfterSize": 10
            });
            let shuffled = std::mem::take(&mut self.announce_shuffle);
            let repeat = std::mem::take(&mut self.announce_repeat);
            if std::mem::take(&mut self.announce_queue) {
                messages.push(json!({"command": "notifyQueueChanged", "queueInfo": queue_info}));
                self.resend_at = Some(Instant::now() + Duration::from_secs(1));
            } else {
                for (changed, reason) in [
                    (shuffled, "SHUFFLE_CHANGED"),
                    (repeat, "REPEAT_MODE_CHANGED"),
                ] {
                    if changed {
                        messages.push(json!({"command": "notifyQueueItemsChanged", "queueInfo": queue_info, "reason": reason}));
                    }
                }
            }
        }
        let resend = self.resend_at.is_some_and(|at| Instant::now() >= at);
        if resend {
            self.resend_at = None;
        }
        let duration_changed = duration_ms != 0 && self.last_duration != Some(duration_ms);
        if (std::mem::take(&mut self.announce_media) || resend || duration_changed)
            && let Some(current) = self.snapshot.entries.first()
        {
            self.last_duration = Some(duration_ms);
            let item_id = self
                .queue
                .as_ref()
                .and_then(|queue| queue.matching_items(&self.snapshot))
                .and_then(|items| items.first())
                .map(|item| item.2.clone())
                .unwrap_or_else(|| format!("desktop:{}", self.snapshot.revision));
            messages.push(json!({"command": "notifyMediaChanged", "mediaInfo": {
                "itemId": item_id, "mediaId": current.media_id.to_string(), "mediaType": current.media_type, "customData": "{}",
                "metadata": {"title": self.snapshot.title, "artists": [self.snapshot.artist],
                             "albumTitle": self.snapshot.album, "duration": duration_ms},
                "policy": {"canNext": self.snapshot.entries.len() > 1 || self.snapshot.repeat == RepeatMode::All,
                           "canPrevious": self.snapshot.can_previous}
            }}));
        }
        messages
    }

    pub fn selection(&self, item_id: &str) -> Option<u64> {
        let items = self.queue.as_ref()?.matching_items(&self.snapshot)?;
        let index = items.iter().position(|item| item.2 == item_id)?;
        Some(
            (u64::from(self.snapshot.revision) << 32)
                | u64::from(self.snapshot.entries[index].queue_index),
        )
    }
}

struct Upload {
    epoch: u64,
    cancelled: Arc<AtomicBool>,
    worker: JoinHandle<Result<MirrorQueue, &'static str>>,
}

#[derive(Default)]
pub(crate) struct MirrorWorker {
    pending: Option<Upload>,
}
impl MirrorWorker {
    pub fn cancel(&self) {
        if let Some(job) = &self.pending {
            job.cancelled.store(true, Ordering::Release);
        }
    }
    pub fn poll(
        &mut self,
        mirror: &mut Mirror,
        resolver: &Arc<QueueResolver>,
        server: &QueueServer,
    ) -> Option<&'static str> {
        if let Some(job) = &self.pending {
            if job.epoch != mirror.epoch {
                self.cancel();
            }
            if !job.worker.is_finished() {
                return None;
            }
            let job = self.pending.take().unwrap();
            let result = job
                .worker
                .join()
                .unwrap_or(Err("desktop queue worker failed"));
            if job.epoch == mirror.epoch && !job.cancelled.load(Ordering::Acquire) {
                match result {
                    Ok(queue) => {
                        mirror.queue = Some(queue);
                        mirror.resync();
                    }
                    Err(reason) => {
                        mirror.upload_failed = true;
                        return Some(reason);
                    }
                }
            }
        }
        if mirror.queue.is_some() || mirror.upload_failed {
            return None;
        }
        let resolver = Arc::clone(resolver);
        let server = server.clone();
        let entries = Arc::clone(&mirror.snapshot.entries);
        let cancelled = Arc::new(AtomicBool::new(false));
        let stop = Arc::clone(&cancelled);
        match thread::Builder::new()
            .name("connect-mirror-queue".into())
            .spawn(move || resolver.create_mirror_queue(&server, &entries, &stop))
        {
            Ok(worker) => {
                self.pending = Some(Upload {
                    epoch: mirror.epoch,
                    cancelled,
                    worker,
                });
                None
            }
            Err(_) => {
                mirror.upload_failed = true;
                Some("could not start desktop queue upload")
            }
        }
    }
}
impl Drop for MirrorWorker {
    fn drop(&mut self) {
        self.cancel();
        if let Some(job) = self.pending.take() {
            let _ = job.worker.join();
        }
    }
}
