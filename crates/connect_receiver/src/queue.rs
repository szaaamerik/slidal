mod client;
mod traversal;
use crate::RepeatMode;
use crate::mirror::{MirrorEntry, MirrorQueue};
use crate::queue_auth::{
    QueueServer, RefreshGrant, RefreshedTokens, UNAUTHORIZED, nonempty, trusted_url,
};
use serde_json::{Value, json};
use std::collections::HashSet;
use std::io::Read;
use std::time::{Duration, Instant};
use traversal::*;
use ureq::Agent;
use ureq::tls::{TlsConfig, TlsProvider};
use url::Url;

const ACCOUNT_URL: &str = "https://openapi.tidal.com/v2/users/me";
const MAX_REPLY_BYTES: u64 = 1024 * 1024;
const DEFAULT_WINDOW: u64 = 10;
const MAX_PLAYABLE_LOOKAHEAD_PER_SIDE: u64 = 20;
const MAX_STEP_WINDOWS: usize = 8;
const STEP_TIMEOUT: Duration = Duration::from_secs(12);
pub(crate) const NO_PLAYABLE_NEIGHBOUR: &str = "no playable neighbour in the queue window";
const MISSING_ITEM: &str = "selected item was absent from the queue window";
const WINDOW_REJECTED: &str = "queue window rejected";
const ITEM_GONE: &str = "queue item lookup returned not found or gone";

#[derive(Clone, Copy)]
pub enum Direction {
    Previous,
    Next,
}

pub struct QueueResolver {
    account_id: Option<u64>,
    http: Agent,
}

#[derive(Clone, Debug, PartialEq)]
pub struct Selection {
    pub track_id: u64,
    pub is_video: bool,
    pub item_id: String,
    pub position_ms: u64,
    pub autoplay: bool,
    pub can_next: bool,
    pub can_previous: bool,
    pub metadata: Value,
    pub queue_step: bool,
    pub(crate) neighbors: QueueNeighbors,
}

#[derive(Clone, Debug, Default, PartialEq)]
pub(crate) struct QueueNeighbors {
    pub(super) before: Option<String>,
    pub(super) after: Option<String>,
}

pub(crate) struct QueueNeighborhood {
    pub neighbors: QueueNeighbors,
    pub can_next: bool,
    pub can_previous: bool,
    pub playing_item_removed: bool,
    pub next_track: Option<Selection>,
}

#[derive(Clone, Copy)]
struct QueuePosition {
    before_end: usize,
    after_start: usize,
}

impl QueuePosition {
    fn at(index: usize) -> Self {
        Self {
            before_end: index,
            after_start: index + 1,
        }
    }

    fn gap(index: usize) -> Self {
        Self {
            before_end: index,
            after_start: index,
        }
    }

    fn neighbors(self, items: &[Value]) -> QueueNeighbors {
        QueueNeighbors {
            before: items[..self.before_end].iter().rev().find_map(item_id),
            after: items[self.after_start..].iter().find_map(item_id),
        }
    }
}

impl QueueResolver {
    pub fn resolve(
        &self,
        message: &Value,
        server: &QueueServer,
        direction: Option<Direction>,
    ) -> Result<Selection, &'static str> {
        self.resolve_with_neighbors(message, server, direction, None)
    }

    pub fn resolve_step(
        &self,
        message: &Value,
        server: &QueueServer,
        direction: Direction,
        neighbors: &QueueNeighbors,
    ) -> Result<Selection, &'static str> {
        self.resolve_with_neighbors(message, server, Some(direction), Some(neighbors))
    }

    fn resolve_with_neighbors(
        &self,
        message: &Value,
        server: &QueueServer,
        direction: Option<Direction>,
        neighbors: Option<&QueueNeighbors>,
    ) -> Result<Selection, &'static str> {
        let Some(account_id) = self.account_id else {
            let account = self
                .get(ACCOUNT_URL, server)
                .map_err(|_| "account lookup failed")?;
            let id = numeric_id(&account["data"]["id"])
                .ok_or("TIDAL did not return a numeric account ID")?;
            println!(
                "Phone TIDAL account ID: {id}. Restart the probe with this ID as the last argument."
            );
            return Err("account identification only");
        };
        resolve_queue(
            message,
            &server.endpoint,
            account_id,
            direction,
            neighbors,
            |url| self.get(url, server),
        )
    }

    pub fn upcoming(
        &self,
        queue: &Value,
        server: &QueueServer,
        anchor: String,
        neighbors: &QueueNeighbors,
        publish: impl FnMut(&[Value], Option<QueueNeighborhood>) -> bool,
    ) -> Result<(), &'static str> {
        self.verify_account(server)?;
        upcoming_pages(
            queue,
            &server.endpoint,
            anchor,
            neighbors,
            |url| self.get(url, server),
            publish,
        )
    }
}
pub fn standalone_track(message: &Value) -> Option<Selection> {
    let item = &message["mediaInfo"];
    if !supported_media(item) {
        return None;
    }
    let track_id = media_id(item)?;
    Some(Selection {
        track_id,
        is_video: is_video(item),
        item_id: item_id(item).unwrap_or_else(|| track_id.to_string()),
        position_ms: crate::position(&message["position"]).unwrap_or(0),
        autoplay: message["autoplay"] != false,
        can_next: false,
        can_previous: false,
        metadata: metadata(item, None),
        queue_step: false,
        neighbors: QueueNeighbors::default(),
    })
}

pub fn wire_track(id: u64, item_id: &str, metadata: &Value, video: bool) -> Value {
    json!({"id": id, "itemId": item_id, "metadata": metadata, "mediaType": u8::from(video)})
}

fn queue_url(queue: &Value, server: &Value, endpoint: &str) -> Result<Url, &'static str> {
    let mut url = trusted_url(server["serverUrl"].as_str().ok_or("missing queue server")?)?;
    let id = string_id(&queue["queueId"]).ok_or("missing queue ID")?;
    if matches!(id.as_str(), "." | "..") {
        return Err("invalid queue ID");
    }
    url.path_segments_mut()
        .map_err(|_| "invalid queue server path")?
        .pop_if_empty()
        .push(&id)
        .push(endpoint);
    Ok(url)
}

fn window_url(message: &Value, server: &Value) -> Result<Url, &'static str> {
    let queue = &message["queueInfo"];
    let mut url = queue_url(queue, server, "window")?;
    let item = item_id(&message["currentMediaInfo"]);
    let before = if item.is_some() {
        window_size(&queue["maxBeforeSize"])
    } else {
        0
    };
    let after = window_size(&queue["maxAfterSize"]);
    let mut query = url.query_pairs_mut();
    query
        .append_pair("beforesize", &before.to_string())
        .append_pair("aftersize", &after.to_string())
        .append_pair("onlyactives", "true");
    if let Some(item) = item {
        query.append_pair("itemid", &item);
    }
    drop(query);
    Ok(url)
}

fn is_video(item: &Value) -> bool {
    item["video"] == true || item["mediaType"] == 1 || item["type"] == "video"
}

fn supported_media(item: &Value) -> bool {
    item["mediaType"].is_null() || matches!(item["mediaType"].as_u64(), Some(0 | 1))
}

fn playable(item: &Value) -> bool {
    supported_media(item) && media_id(item).is_some() && item_id(item).is_some()
}

fn metadata(item: &Value, current: Option<&Value>) -> Value {
    let display = item
        .get("display_info")
        .or_else(|| item.get("displayInfo"))
        .unwrap_or(&Value::Null);
    let mut metadata = json!({"title": display["title"].as_str().unwrap_or("Unknown")});
    for (name, value) in [
        (
            "albumTitle",
            display
                .get("album_title")
                .or_else(|| display.get("albumTitle")),
        ),
        ("artists", display.get("artists")),
        ("images", display.get("images")),
        (
            "duration",
            display
                .get("duration_ms")
                .or_else(|| display.get("duration"))
                .or_else(|| item.get("duration_ms")),
        ),
    ] {
        if let Some(value) = value.filter(|value| !value.is_null()) {
            metadata[name] = value.clone();
        }
    }
    for source in [
        item.get("metadata"),
        current.and_then(|value| value.get("metadata")),
    ]
    .into_iter()
    .flatten()
    .filter_map(Value::as_object)
    {
        for (key, value) in source {
            if !value.is_null() && value.as_str() != Some("") {
                metadata[key] = value.clone();
            }
        }
    }
    for source in [Some(item), current].into_iter().flatten() {
        if let Some(isrc) = source.get("isrc").filter(|value| value.is_string()) {
            metadata["isrc"] = isrc.clone();
        }
        if source["uploaded"] == true || source["isUploaded"] == true {
            metadata["isUploaded"] = json!(true);
        }
    }
    metadata
}

fn numeric_id(value: &Value) -> Option<u64> {
    value
        .as_u64()
        .or_else(|| value.as_str()?.parse().ok())
        .filter(|id| *id > 0)
}

fn string_id(value: &Value) -> Option<String> {
    value
        .as_str()
        .filter(|value| !value.is_empty())
        .map(str::to_owned)
        .or_else(|| value.as_u64().map(|id| id.to_string()))
}

fn item_id(item: &Value) -> Option<String> {
    ["itemId", "item_id", "id"]
        .iter()
        .find_map(|key| string_id(&item[*key]))
}

fn media_id(item: &Value) -> Option<u64> {
    numeric_id(&item["mediaId"]).or_else(|| numeric_id(&item["media_id"]))
}

fn window_size(size: &Value) -> u64 {
    numeric_id(size)
        .unwrap_or(DEFAULT_WINDOW)
        .min(MAX_PLAYABLE_LOOKAHEAD_PER_SIDE)
}
