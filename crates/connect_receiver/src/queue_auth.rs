use aws_lc_rs::digest::{SHA256, digest};
use serde_json::{Value, json};
use std::sync::{Arc, Condvar, Mutex};
use std::time::{Duration, Instant};
use url::{Url, form_urlencoded};

pub const UNAUTHORIZED: &str = "phone credentials were rejected";
const REFRESH_COOLDOWN: Duration = Duration::from_secs(5);

#[derive(Clone, Default)]
pub struct QueueServer {
    pub endpoint: Value,
    original: [u8; 32],
    auth: Arc<SharedAuth>,
}

#[derive(Default)]
struct SharedAuth {
    state: Mutex<Authorization>,
    ready: Condvar,
}

#[derive(Default)]
struct Authorization {
    refreshing: bool,
    header: Option<String>,
    refresh: Option<RefreshGrant>,
    revision: u64,
    retry_after: Option<Instant>,
    pending: Option<RefreshedTokens>,
}

pub struct RefreshGrant {
    pub url: Url,
    pub authorization: Option<String>,
    refresh_token: String,
    scope: Option<String>,
}

pub struct RefreshedTokens {
    pub authorization: String,
    pub refresh_token: Option<String>,
}

impl RefreshGrant {
    pub fn body(&self) -> String {
        let mut form = form_urlencoded::Serializer::new(String::new());
        form.append_pair("grant_type", "refresh_token")
            .append_pair("refresh_token", &self.refresh_token);
        if let Some(scope) = &self.scope {
            form.append_pair("scope", scope);
        }
        form.finish()
    }
}

impl QueueServer {
    pub fn from_wire(info: &Value) -> Self {
        let auth = &info["authInfo"];
        let oauth = &auth["oauthServerInfo"];
        let top = &auth["oauthParameters"];
        let nested = &oauth["authInfo"]["oauthParameters"];
        let header = nonempty(&auth["headerAuth"])
            .map(str::to_owned)
            .or_else(|| {
                nonempty(&top["accessToken"])
                    .or_else(|| nonempty(&nested["accessToken"]))
                    .map(|token| format!("Bearer {token}"))
            });
        let refresh = nonempty(&oauth["serverUrl"])
            .and_then(|url| trusted_url(url).ok())
            .zip(nonempty(&top["refreshToken"]).or_else(|| nonempty(&nested["refreshToken"])))
            .map(|(url, token)| RefreshGrant {
                url,
                authorization: nonempty(&oauth["authInfo"]["headerAuth"]).map(str::to_owned),
                refresh_token: token.to_owned(),
                scope: nonempty(&oauth["formParameters"]["scope"]).map(str::to_owned),
            });
        Self {
            endpoint: json!({"serverUrl": info["serverUrl"]}),
            original: digest(&SHA256, auth.to_string().as_bytes())
                .as_ref()
                .try_into()
                .unwrap(),
            auth: Arc::new(SharedAuth {
                state: Mutex::new(Authorization {
                    header,
                    refresh,
                    ..Authorization::default()
                }),
                ..SharedAuth::default()
            }),
        }
    }

    pub fn updated_from_wire(&self, info: &Value) -> Self {
        let mut candidate = Self::from_wire(info);
        if self.original == candidate.original {
            candidate.auth = Arc::clone(&self.auth);
        }
        candidate
    }

    pub fn request<T>(
        &self,
        mut send: impl FnMut(&str) -> Result<T, &'static str>,
        refresh: impl FnOnce(&RefreshGrant) -> Result<RefreshedTokens, &'static str>,
        verify: impl FnOnce(&str) -> Result<(), &'static str>,
    ) -> Result<T, &'static str> {
        let (header, revision) = {
            let auth = self.auth.state.lock().unwrap();
            (
                auth.header.clone().ok_or("missing phone authorization")?,
                auth.revision,
            )
        };
        match send(&header) {
            Err(UNAUTHORIZED) => {}
            result => return result,
        }
        let (header, revision) = {
            let auth = self.auth.state.lock().unwrap();
            let mut auth = self
                .auth
                .ready
                .wait_while(auth, |a| a.revision == revision && a.refreshing)
                .unwrap();
            if auth.revision == revision {
                if auth.retry_after.is_some_and(|until| Instant::now() < until) {
                    return Err("phone token refresh is temporarily unavailable");
                }
                let mut grant = auth.refresh.take().ok_or(UNAUTHORIZED)?;
                let pending = auth.pending.take();
                auth.refreshing = true;
                drop(auth);
                let tokens = pending.map_or_else(|| refresh(&grant), Ok);
                let result = match &tokens {
                    Ok(new) => verify(&new.authorization),
                    Err(reason) => Err(*reason),
                };
                let mut state = self.auth.state.lock().unwrap();
                state.refreshing = false;
                if result.is_ok() {
                    if let Ok(new) = tokens {
                        if let Some(token) = new.refresh_token {
                            grant.refresh_token = token;
                        }
                        state.header = Some(new.authorization);
                        state.revision += 1;
                        state.retry_after = None;
                    }
                } else {
                    state.pending = tokens.ok();
                    state.retry_after = Some(Instant::now() + REFRESH_COOLDOWN);
                }
                state.refresh = Some(grant);
                self.auth.ready.notify_all();
                result?;
                auth = state;
            }
            (auth.header.clone().ok_or(UNAUTHORIZED)?, auth.revision)
        };
        let result = send(&header);
        if matches!(result, Err(UNAUTHORIZED)) {
            let mut auth = self.auth.state.lock().unwrap();
            if auth.revision == revision {
                auth.retry_after = Some(Instant::now() + REFRESH_COOLDOWN);
            }
        }
        result
    }
}

pub fn nonempty(value: &Value) -> Option<&str> {
    value.as_str().filter(|value| !value.is_empty())
}

pub fn trusted_url(value: &str) -> Result<Url, &'static str> {
    let url = Url::parse(value).map_err(|_| "invalid TIDAL server URL")?;
    let trusted_host = url.domain().is_some_and(|host| {
        ["tidal.com", "tidalhifi.com"].iter().any(|domain| {
            host == *domain
                || host
                    .strip_suffix(domain)
                    .is_some_and(|prefix| prefix.ends_with('.'))
        })
    });
    if url.scheme() != "https"
        || !trusted_host
        || !url.username().is_empty()
        || url.password().is_some()
        || url.port().is_some()
        || url.query().is_some()
        || url.fragment().is_some()
    {
        return Err("untrusted TIDAL server URL");
    }
    Ok(url)
}
