use super::*;
use std::sync::atomic::{AtomicBool, Ordering};
#[derive(serde::Serialize)]
struct UploadItem {
    media_id: u64,
    #[serde(rename = "type")]
    kind: &'static str,
    properties: ItemProperties,
}
#[derive(serde::Serialize)]
struct ItemProperties {
    active: bool,
    original_order: usize,
}
#[derive(serde::Serialize)]
struct Upload {
    items: Vec<UploadItem>,
    repeat_mode: &'static str,
    shuffled: bool,
}
impl QueueResolver {
    pub fn new(account_id: Option<u64>) -> Self {
        let config = Agent::config_builder()
            .proxy(None)
            .max_redirects(0)
            .timeout_global(Some(Duration::from_secs(5)))
            .tls_config(
                TlsConfig::builder()
                    .provider(TlsProvider::NativeTls)
                    .build(),
            )
            .build();
        Self {
            account_id,
            http: config.into(),
        }
    }

    pub fn validate_server(&self, queue: &Value, server: &QueueServer) -> Result<(), &'static str> {
        window_url(&json!({"queueInfo": queue}), &server.endpoint)?;
        self.verify_account(server)
    }

    pub fn verify_account(&self, server: &QueueServer) -> Result<(), &'static str> {
        let account = self
            .get(ACCOUNT_URL, server)
            .map_err(|_| "account lookup failed")?;
        self.check_account(&account)
    }

    fn check_account(&self, account: &Value) -> Result<(), &'static str> {
        if self.account_id.is_none() || numeric_id(&account["data"]["id"]) != self.account_id {
            return Err("phone account did not match the configured account");
        }
        Ok(())
    }

    pub fn set_shuffle(
        &self,
        queue: &Value,
        server: &QueueServer,
        shuffled: bool,
    ) -> Result<(), &'static str> {
        self.update_queue_setting(queue, server, "shuffle", json!({"shuffle": shuffled}))
    }

    pub fn set_repeat(
        &self,
        queue: &Value,
        server: &QueueServer,
        mode: RepeatMode,
    ) -> Result<(), &'static str> {
        self.update_queue_setting(
            queue,
            server,
            "repeatmode",
            json!({"repeat_mode": mode.server_value()}),
        )
    }

    pub fn create_mirror_queue(
        &self,
        server: &QueueServer,
        entries: &[MirrorEntry],
        cancelled: &AtomicBool,
    ) -> Result<MirrorQueue, &'static str> {
        let url = trusted_url(
            server.endpoint["serverUrl"]
                .as_str()
                .ok_or("missing queue server")?,
        )?;

        let items = entries
            .iter()
            .enumerate()
            .map(|(original_order, entry)| UploadItem {
                media_id: entry.media_id,
                kind: if entry.media_type == 1 {
                    "video"
                } else {
                    "track"
                },
                properties: ItemProperties {
                    active: true,
                    original_order,
                },
            })
            .collect();
        let body = serde_json::to_string(&Upload {
            items,
            repeat_mode: "off",
            shuffled: false,
        })
        .map_err(|_| "could not serialize desktop queue")?;
        let mut created = self.authorized(server, |auth| {
            if cancelled.load(Ordering::Acquire) {
                return Err("desktop queue cancelled");
            }
            read_json(checked_response(
                self.http
                    .post(url.as_str())
                    .header("Authorization", auth)
                    .header("Content-Type", "application/json")
                    .send(body.as_str()),
            )?)
        })?;
        let id =
            string_id(&created["id"]).ok_or("desktop queue response did not contain its ID")?;

        let mut items = created
            .get_mut("items")
            .and_then(Value::as_array_mut)
            .map(std::mem::take)
            .unwrap_or_default();
        if items.len() < entries.len() {
            items.clear();
            let mut item_ids = HashSet::new();
            while items.len() < entries.len() {
                if cancelled.load(Ordering::Acquire) {
                    return Err("desktop queue cancelled");
                }
                let mut url = queue_url(&json!({"queueId": &id}), &server.endpoint, "items")?;
                url.query_pairs_mut()
                    .append_pair("offset", &items.len().to_string())
                    .append_pair("limit", "100");

                let mut page = self.get(url.as_str(), server)?;
                let rows = page
                    .get_mut("items")
                    .and_then(Value::as_array_mut)
                    .filter(|rows| !rows.is_empty())
                    .ok_or("desktop queue items were incomplete")?;
                for row in rows.drain(..) {
                    if !item_ids
                        .insert(string_id(&row["id"]).ok_or("desktop queue item had no ID")?)
                    {
                        return Err("desktop queue item page repeated");
                    }
                    items.push(row);
                }
            }
        }
        mirror_queue_items(id, entries, &items)
    }

    fn update_queue_setting(
        &self,
        queue: &Value,
        server: &QueueServer,
        endpoint: &str,
        body: Value,
    ) -> Result<(), &'static str> {
        let url = queue_url(queue, &server.endpoint, endpoint)?;
        let body = body.to_string();
        self.authorized(server, |auth| {
            checked_response(
                self.http
                    .put(url.as_str())
                    .header("Authorization", auth)
                    .header("Content-Type", "application/json")
                    .send(body.as_str()),
            )
            .map(|_| ())
        })
    }

    pub(super) fn get(&self, url: &str, server: &QueueServer) -> Result<Value, &'static str> {
        self.authorized(server, |auth| self.get_with_header(url, auth))
    }

    fn authorized<T>(
        &self,
        server: &QueueServer,
        send: impl FnMut(&str) -> Result<T, &'static str>,
    ) -> Result<T, &'static str> {
        server.request(
            send,
            |grant| self.refresh(grant),
            |auth| {
                let account = self
                    .get_with_header(ACCOUNT_URL, auth)
                    .map_err(|_| "could not verify refreshed phone credentials")?;
                self.check_account(&account)
            },
        )
    }

    fn refresh(&self, grant: &RefreshGrant) -> Result<RefreshedTokens, &'static str> {
        if self.account_id.is_none() {
            return Err(UNAUTHORIZED);
        }
        let mut request = self
            .http
            .post(grant.url.as_str())
            .header("Content-Type", "application/x-www-form-urlencoded")
            .header("Accept", "application/json");
        if let Some(auth) = &grant.authorization {
            request = request.header("Authorization", auth);
        }
        let response = checked_response(request.send(grant.body().as_str()))
            .and_then(read_json)
            .map_err(|_| "phone token refresh failed")?;
        let token = nonempty(&response["access_token"])
            .ok_or("phone token refresh returned no access token")?;
        Ok(RefreshedTokens {
            authorization: format!("Bearer {token}"),
            refresh_token: nonempty(&response["refresh_token"]).map(str::to_owned),
        })
    }

    fn get_with_header(&self, url: &str, auth: &str) -> Result<Value, &'static str> {
        let request = self.http.get(url).header("Authorization", auth);
        let request = if url == ACCOUNT_URL {
            request.header("Accept", "application/vnd.api+json")
        } else {
            request
        };
        let response = request.call();
        if url.contains("/window?") {
            match &response {
                Err(ureq::Error::StatusCode(code)) => {
                    crate::queue_trace(format_args!("window HTTP {code}"));
                    if matches!(code, 400 | 422) {
                        return Err(WINDOW_REJECTED);
                    }
                }
                Ok(reply) if reply.status().as_u16() == 204 => return Err(WINDOW_REJECTED),
                _ => {}
            }
        }
        read_json(checked_response(response)?)
    }
}

fn mirror_queue_items(
    id: String,
    expected: &[MirrorEntry],
    items: &[Value],
) -> Result<MirrorQueue, &'static str> {
    if items.len() != expected.len() {
        return Err("desktop queue items were incomplete");
    }
    let mut seen = HashSet::new();
    let items = expected
        .iter()
        .zip(items)
        .map(|(entry, item)| {
            let id = string_id(&item["id"]).ok_or("desktop queue item had no ID")?;
            let kind = if entry.media_type == 1 {
                "video"
            } else {
                "track"
            };
            if numeric_id(&item["media_id"]) != Some(entry.media_id)
                || item["type"].as_str().is_some_and(|value| value != kind)
                || !seen.insert(id.clone())
            {
                return Err("desktop queue items did not match the published order");
            }
            Ok((entry.media_id, entry.media_type, id))
        })
        .collect::<Result<_, _>>()?;
    Ok(MirrorQueue { id, items })
}

fn checked_response(
    response: Result<ureq::http::Response<ureq::Body>, ureq::Error>,
) -> Result<ureq::http::Response<ureq::Body>, &'static str> {
    let response = response.map_err(|error| match error {
        ureq::Error::StatusCode(401) => UNAUTHORIZED,
        ureq::Error::StatusCode(404 | 410) => ITEM_GONE,
        _ => "HTTPS request failed",
    })?;
    if !response.status().is_success() {
        return Err("TIDAL returned a non-success status");
    }
    Ok(response)
}

fn read_json(mut response: ureq::http::Response<ureq::Body>) -> Result<Value, &'static str> {
    let mut bytes = Vec::new();
    response
        .body_mut()
        .as_reader()
        .take(MAX_REPLY_BYTES + 1)
        .read_to_end(&mut bytes)
        .map_err(|_| "could not read TIDAL response")?;
    if bytes.len() as u64 > MAX_REPLY_BYTES {
        return Err("TIDAL response exceeds the size limit");
    }
    serde_json::from_slice(&bytes).map_err(|_| "invalid TIDAL response JSON")
}
