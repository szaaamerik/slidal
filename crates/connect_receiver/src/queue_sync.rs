use crate::queue::{QueueNeighborhood, QueueNeighbors};
use crate::queue_auth::QueueServer;
use crate::{Player, QueueResolver};
use serde_json::Value;
use std::io;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::mpsc::{self, Receiver};
use std::sync::{Arc, Condvar, Mutex};
use std::thread::{self, JoinHandle};

#[derive(Clone, Copy)]
#[repr(u8)]
pub enum QueuePhase {
    Begin,
    Page,
    Done,
    Failed,
    Clear,
    Empty,
}

static NEXT_REVISION: AtomicU64 = AtomicU64::new(1);

struct Job {
    session: u64,
    revision: u64,
    queue: Value,
    server: QueueServer,
    anchor: String,
    neighbors: QueueNeighbors,
}

#[derive(Default)]
struct Pending {
    job: Option<Job>,
    revision: u64,
    stop: bool,
}

pub struct QueueSync {
    pending: Arc<(Mutex<Pending>, Condvar)>,
    worker: Option<JoinHandle<()>>,
    events: Receiver<(u64, QueueSyncEvent)>,
}

pub enum QueueSyncEvent {
    Neighborhood(QueueNeighborhood),
    Finished(Result<(), &'static str>),
}

impl QueueSync {
    pub fn new(resolver: Arc<QueueResolver>, player: Arc<dyn Player>) -> io::Result<Self> {
        let pending = Arc::new((Mutex::new(Pending::default()), Condvar::new()));
        let worker_pending = Arc::clone(&pending);
        let (event_tx, events) = mpsc::channel();
        let worker = thread::Builder::new()
            .name("connect-queue".into())
            .spawn(move || {
                let (pending, wake) = &*worker_pending;
                loop {
                    let mut state = wake
                        .wait_while(pending.lock().unwrap(), |state| {
                            !state.stop && state.job.is_none()
                        })
                        .unwrap();
                    if state.stop {
                        return;
                    }
                    let job = state.job.take().unwrap();
                    drop(state);
                    let send = |phase, rows: &[Value]| {
                        let state = pending.lock().unwrap();
                        if state.stop || state.revision != job.revision {
                            return false;
                        }
                        player.queue_update(job.session, job.revision, phase, rows);
                        true
                    };
                    if !send(QueuePhase::Begin, &[]) {
                        continue;
                    }
                    let result = resolver.upcoming(
                        &job.queue,
                        &job.server,
                        job.anchor,
                        &job.neighbors,
                        |rows, neighbors| {
                            if !send(QueuePhase::Page, rows) {
                                return false;
                            }
                            if let Some(neighbors) = neighbors {
                                let _ = event_tx
                                    .send((job.revision, QueueSyncEvent::Neighborhood(neighbors)));
                            }
                            true
                        },
                    );
                    if send(
                        if result.is_ok() {
                            QueuePhase::Done
                        } else {
                            QueuePhase::Failed
                        },
                        &[],
                    ) {
                        let _ = event_tx.send((job.revision, QueueSyncEvent::Finished(result)));
                    }
                }
            })?;
        Ok(Self {
            pending,
            worker: Some(worker),
            events,
        })
    }

    pub fn refresh(
        &self,
        session: u64,
        queue: Value,
        server: QueueServer,
        anchor: String,
        neighbors: QueueNeighbors,
    ) -> u64 {
        let (pending, wake) = &*self.pending;
        let mut state = pending.lock().unwrap();
        state.revision = NEXT_REVISION.fetch_add(1, Ordering::Relaxed);
        state.job = Some(Job {
            session,
            revision: state.revision,
            queue,
            server,
            anchor,
            neighbors,
        });
        wake.notify_one();
        state.revision
    }

    pub fn events(&self) -> impl Iterator<Item = (u64, QueueSyncEvent)> + '_ {
        self.events.try_iter()
    }

    pub fn cancel(&self) {
        let mut state = self.pending.0.lock().unwrap();
        state.revision = 0;
        state.job = None;
    }
}

impl Drop for QueueSync {
    fn drop(&mut self) {
        let (pending, wake) = &*self.pending;
        pending.lock().unwrap().stop = true;
        wake.notify_one();
        if let Some(worker) = self.worker.take() {
            let _ = worker.join();
        }
    }
}
