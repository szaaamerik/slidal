use super::*;
pub(super) fn window_items(window: &Value) -> Result<&[Value], &'static str> {
    window["items"]
        .as_array()
        .or_else(|| window["mediaInfos"].as_array())
        .map(Vec::as_slice)
        .ok_or("queue window did not contain items")
}

pub(super) fn find_item(items: &[Value], id: &str) -> Option<usize> {
    items
        .iter()
        .position(|item| item_id(item).as_deref() == Some(id))
}

pub(super) fn removed_position(
    window: &Value,
    neighbors: &QueueNeighbors,
) -> Result<Option<QueuePosition>, &'static str> {
    let items = window_items(window)?;
    if items.is_empty() && window["includes_head"] == true && window["includes_tail"] == true {
        return Ok(Some(QueuePosition::gap(0)));
    }
    Ok(neighbors
        .after
        .as_deref()
        .and_then(|id| find_item(items, id))
        .or_else(|| {
            neighbors
                .before
                .as_deref()
                .and_then(|id| find_item(items, id))
                .map(|index| index + 1)
        })
        .map(QueuePosition::gap))
}

pub(super) fn locate_playing_item(
    window: Result<Value, &'static str>,
    request: &Value,
    server: &Value,
    neighbors: &QueueNeighbors,
    mut get: impl FnMut(&str) -> Result<Value, &'static str>,
) -> Result<(Value, QueuePosition), &'static str> {
    let current = &request["currentMediaInfo"];
    let current_id = item_id(current).ok_or(MISSING_ITEM)?;
    let find_position = |window: &Value| {
        let items = window_items(window)?;
        if let Some(index) = find_item(items, &current_id) {
            if media_id(current).is_some_and(|media| media_id(&items[index]) != Some(media)) {
                return Err("queue item and selected track did not match");
            }
            return Ok(Some(QueuePosition::at(index)));
        }
        removed_position(window, neighbors)
    };
    let lookup = |result: Result<Value, &'static str>| {
        let window = match result {
            Ok(window) => window,
            Err(ITEM_GONE | WINDOW_REJECTED) => return Ok(None),
            Err(_) => return Err("queue window lookup failed"),
        };
        if window.is_object() && window["items"].is_null() && window["mediaInfos"].is_null() {
            crate::queue_trace(format_args!("window missing item list"));
            return Ok(None);
        }
        let position = find_position(&window)?;
        crate::queue_trace(format_args!(
            "window items={} located={}",
            window_items(&window)?.len(),
            position.is_some()
        ));
        Ok(position.map(|position| (window, position)))
    };
    if let Some(found) = lookup(window)? {
        return Ok(found);
    }
    for anchor in [&neighbors.after, &neighbors.before].into_iter().flatten() {
        crate::queue_trace(format_args!("retry around saved neighbour"));
        let around =
            json!({"queueInfo": request["queueInfo"], "currentMediaInfo": {"itemId": anchor}});
        let url = window_url(&around, server)?;
        if let Some(found) = lookup(get(url.as_str()))? {
            return Ok(found);
        }
    }
    Err(MISSING_ITEM)
}

pub(super) fn upcoming_pages(
    queue: &Value,
    server: &Value,
    mut anchor: String,
    neighbors: &QueueNeighbors,
    mut get: impl FnMut(&str) -> Result<Value, &'static str>,
    mut publish: impl FnMut(&[Value], Option<QueueNeighborhood>) -> bool,
) -> Result<(), &'static str> {
    let mut visited = HashSet::new();
    let mut published = HashSet::new();
    let mut first_page = true;
    loop {
        if !visited.insert(anchor.clone()) {
            return Err("queue window repeated");
        }
        let request = json!({"queueInfo": queue, "currentMediaInfo": {"itemId": anchor}});
        let mut url = window_url(&request, server)?;
        if !first_page {
            url.query_pairs_mut()
                .clear()
                .append_pair("beforesize", "0")
                .append_pair(
                    "aftersize",
                    &window_size(&queue["maxAfterSize"]).to_string(),
                )
                .append_pair("onlyactives", "true")
                .append_pair("itemid", &anchor);
        }
        let window = get(url.as_str());
        let (window, position) = if first_page {
            locate_playing_item(window, &request, server, neighbors, &mut get)?
        } else {
            let window = window.map_err(|_| "queue window lookup failed")?;
            let index = find_item(window_items(&window)?, &anchor).ok_or(MISSING_ITEM)?;
            (window, QueuePosition::at(index))
        };
        let items = window_items(&window)?;
        let observed_neighbors = first_page.then(|| {
            let mut observed = position.neighbors(items);
            let playing_item_removed = position.before_end == position.after_start;
            if window["includes_head"] == false && observed.before.is_none() {
                observed.before = neighbors.before.clone();
            }
            if window["includes_tail"] == false && observed.after.is_none() {
                observed.after = neighbors.after.clone();
            }
            QueueNeighborhood {
                neighbors: observed,
                can_next: items[position.after_start..].iter().any(playable)
                    || window["includes_tail"] == false,
                can_previous: items[..position.before_end].iter().any(playable)
                    || window["includes_head"] == false,
                playing_item_removed,
                next_track: select_neighbor(&request, &window, items, position, Direction::Next)
                    .ok(),
            }
        });
        let (mut rows, next) = queue_page(&window, items, position)?;
        rows.retain(|row| {
            row["itemId"]
                .as_str()
                .is_some_and(|id| published.insert(id.to_owned()))
        });
        if !publish(&rows, observed_neighbors) {
            return Ok(());
        }
        match next {
            Some(next) => anchor = next,
            None => return Ok(()),
        }
        first_page = false;
    }
}

pub(super) fn queue_page(
    window: &Value,
    items: &[Value],
    position: QueuePosition,
) -> Result<(Vec<Value>, Option<String>), &'static str> {
    let rows = items[position.after_start..]
        .iter()
        .filter(|item| playable(item))
        .map(|item| {
            wire_track(
                media_id(item).unwrap(),
                &item_id(item).unwrap(),
                &metadata(item, None),
                is_video(item),
            )
        })
        .collect();
    let next = if window["includes_tail"] == false {
        Some(
            items
                .last()
                .and_then(item_id)
                .ok_or("queue window did not advance")?,
        )
    } else {
        None
    };
    Ok((rows, next))
}

pub(super) fn resolve_queue(
    message: &Value,
    server: &Value,
    account_id: u64,
    direction: Option<Direction>,
    neighbors: Option<&QueueNeighbors>,
    mut get: impl FnMut(&str) -> Result<Value, &'static str>,
) -> Result<Selection, &'static str> {
    let mut url = window_url(message, server)?;
    let account = get(ACCOUNT_URL).map_err(|_| "account lookup failed")?;
    if numeric_id(&account["data"]["id"]) != Some(account_id) {
        return Err("phone account did not match the configured account");
    }
    let mut request = message.clone();
    let mut visited = HashSet::new();
    if let Some(anchor) = item_id(&request["currentMediaInfo"]) {
        visited.insert(anchor);
    }
    let deadline = Instant::now() + STEP_TIMEOUT;
    let mut wrapped = false;
    let mut seeking_head = false;
    for page in 0..MAX_STEP_WINDOWS {
        let window = get(url.as_str());
        let (window, position) = if let (0, Some(_), Some(neighbors)) = (page, direction, neighbors)
        {
            let (window, position) =
                locate_playing_item(window, &request, server, neighbors, &mut get)?;
            (window, Some(position))
        } else {
            (window.map_err(|_| "queue window lookup failed")?, None)
        };
        let items = window_items(&window)?;
        let selection = if seeking_head {
            if window["includes_head"] != true {
                let anchor = items
                    .first()
                    .and_then(item_id)
                    .ok_or("queue head window did not advance")?;
                if !visited.insert(anchor.clone()) {
                    return Err("queue head window repeated");
                }
                if Instant::now() >= deadline {
                    return Err("queue step timed out");
                }
                request["currentMediaInfo"] = json!({"itemId": anchor});
                url = window_url(&request, server)?;
                continue;
            }
            seeking_head = false;
            visited.clear();
            items
                .iter()
                .position(playable)
                .map_or(Err(NO_PLAYABLE_NEIGHBOUR), |target| {
                    select_window_track(&request, &window, items, target, direction)
                })
        } else if let (Some(position), Some(direction)) = (position, direction) {
            select_neighbor(&request, &window, items, position, direction)
        } else {
            select_track(&request, &window, direction)
        };
        match selection {
            Err(NO_PLAYABLE_NEIGHBOUR) if direction.is_some() => {}
            result => return result,
        }
        if Instant::now() >= deadline {
            return Err("queue step timed out");
        }
        if !wrapped
            && matches!(direction, Some(Direction::Next))
            && window["includes_tail"] == true
            && message["queueInfo"]["repeatMode"] == "ALL"
        {
            wrapped = true;
            seeking_head = true;
            visited.clear();
            request["currentMediaInfo"] = Value::Null;
            url = window_url(&request, server)?;
            continue;
        }
        let edge = match direction.unwrap() {
            Direction::Previous if window["includes_head"] == false => items.first(),
            Direction::Next if window["includes_tail"] == false => items.last(),
            _ => return Err(NO_PLAYABLE_NEIGHBOUR),
        };
        let anchor = edge
            .and_then(item_id)
            .ok_or("queue window did not advance")?;
        if !visited.insert(anchor.clone()) {
            return Err("queue window repeated");
        }
        request["currentMediaInfo"] = json!({"itemId": anchor});
        url = window_url(&request, server)?;
    }
    Err("queue step exceeded its window limit")
}

pub(super) fn select_track(
    message: &Value,
    window: &Value,
    direction: Option<Direction>,
) -> Result<Selection, &'static str> {
    let current = &message["currentMediaInfo"];
    let items = window_items(window)?;
    let requested_media = media_id(current);
    let anchor = match item_id(current) {
        Some(requested) => find_item(items, &requested),
        None if direction.is_some() => None,
        None => match requested_media {
            Some(requested) => items
                .iter()
                .position(|item| media_id(item) == Some(requested)),
            None => (!items.is_empty()).then_some(0),
        },
    }
    .ok_or(MISSING_ITEM)?;
    if requested_media.is_some_and(|requested| media_id(&items[anchor]) != Some(requested)) {
        return Err("queue item and selected track did not match");
    }

    match direction {
        Some(direction) => {
            select_neighbor(message, window, items, QueuePosition::at(anchor), direction)
        }
        None => select_window_track(message, window, items, anchor, None),
    }
}

pub(super) fn select_neighbor(
    message: &Value,
    window: &Value,
    items: &[Value],
    position: QueuePosition,
    direction: Direction,
) -> Result<Selection, &'static str> {
    let target = match direction {
        Direction::Previous => (0..position.before_end)
            .rev()
            .find(|index| playable(&items[*index])),
        Direction::Next => {
            (position.after_start..items.len()).find(|index| playable(&items[*index]))
        }
    }
    .ok_or(NO_PLAYABLE_NEIGHBOUR)?;
    select_window_track(message, window, items, target, Some(direction))
}

pub(super) fn select_window_track(
    message: &Value,
    window: &Value,
    items: &[Value],
    target: usize,
    direction: Option<Direction>,
) -> Result<Selection, &'static str> {
    let current = &message["currentMediaInfo"];
    let item = &items[target];
    if !playable(item) || (direction.is_none() && !supported_media(current)) {
        return Err("selected item is not supported media");
    }
    let track_id = media_id(item).ok_or("selected item did not contain a track ID")?;
    let position_ms = if direction.is_some() {
        0
    } else {
        crate::position(&message["position"]).unwrap_or(0)
    };
    Ok(Selection {
        track_id,
        is_video: is_video(item) || (direction.is_none() && is_video(current)),
        item_id: item_id(item).ok_or("selected track did not contain a queue item ID")?,
        position_ms,
        autoplay: direction.is_some() || message["autoplay"] != false,
        can_next: items[target + 1..].iter().any(playable) || window["includes_tail"] == false,
        can_previous: items[..target].iter().any(playable) || window["includes_head"] == false,
        metadata: metadata(item, direction.is_none().then_some(current)),
        queue_step: direction.is_some(),
        neighbors: QueuePosition::at(target).neighbors(items),
    })
}
