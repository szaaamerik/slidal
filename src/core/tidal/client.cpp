#include "client.h"

#include "config.h"
#include "json.h"

#include <cpr/cpr.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <thread>

namespace slidal::tidal
{

namespace
{

constexpr unsigned k_client_workers = 4;

struct CurrentUser {
    std::string id;
    std::string country_code;
};

std::optional<CurrentUser> parse_current_user(simdjson::dom::element root)
{
    const auto data = json::field(root, "data");
    if (!data)
        return std::nullopt;
    auto id = json::str(*data, "id");
    if (id.empty())
        return std::nullopt;
    const auto attributes = json::field(*data, "attributes");
    auto country = attributes ? json::str(*attributes, "country") : std::string{};
    if (country.size() != 2 || country.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") != std::string::npos)
        country.clear();
    return CurrentUser{std::move(id), std::move(country)};
}

std::int64_t retry_after_seconds(const cpr::Header &headers)
{
    const auto entry = headers.find("Retry-After");
    if (entry == headers.end())
        return 2;
    std::int64_t value = 0;
    const auto parsed = std::from_chars(entry->second.data(),
                                        entry->second.data() + entry->second.size(), value);
    if (parsed.ec != std::errc{})
        return 2;
    return std::clamp<std::int64_t>(value, 1, 5);
}

} // namespace

TidalClient::TidalClient(TokenStore &tokens, Dispatcher dispatch, std::string_view locale)
    : tokens_(tokens), dispatch_(std::move(dispatch)), locale_(locale)
{
    workers_.reserve(k_client_workers);
    for (unsigned index = 0; index < k_client_workers; ++index)
        workers_.emplace_back([this] { run(); });
}

TidalClient::~TidalClient()
{
    {
        std::lock_guard lock(mutex_);
        stopped_ = true;
    }
    cv_.notify_all();
    for (auto &worker : workers_)
        if (worker.joinable())
            worker.join();
}

void TidalClient::set_locale(std::string_view locale)
{
    locale_ = locale;
}

Params TidalClient::desktop_params() const
{
    return {
        {"deviceType", "DESKTOP"},
        {"systemType", "DESKTOP"},
        {"clientVersion", std::string{config::client_version}},
        {"locale", locale_},
    };
}

void TidalClient::submit(std::function<void(cpr::Session &)> task)
{
    {
        std::lock_guard lock(mutex_);
        if (stopped_)
            return;
        tasks_.push_back(std::move(task));
    }
    cv_.notify_one();
}

void TidalClient::run()
{
    cpr::Session session;
    session.SetAcceptEncoding(cpr::AcceptEncoding{{cpr::AcceptEncodingMethods::gzip}});

    for (;;) {
        std::function<void(cpr::Session &)> task;
        {
            std::unique_lock lock(mutex_);
            cv_.wait(lock, [this] { return stopped_ || !tasks_.empty(); });
            if (stopped_ || tasks_.empty())
                return;
            task = std::move(tasks_.front());
            tasks_.pop_front();
        }
        task(session);
    }
}

void TidalClient::post(std::function<void()> fn)
{
    dispatch_(std::move(fn));
}

void TidalClient::authenticate(std::function<void(SessionRestore)> on_done)
{
    submit(
        [this, on_done = std::move(on_done)](cpr::Session &) {
            auto result = SessionRestore::missing;
            const KeychainResult loaded = tokens_.load();
            if (loaded == KeychainResult::error) {
                result = SessionRestore::keychain_failed;
            } else if (loaded == KeychainResult::loaded) {
                switch (tokens_.refresh(tokens_.session())) {
                case RefreshResult::ok:
                    result = SessionRestore::restored;
                    break;
                case RefreshResult::revoked:
                    result = SessionRestore::expired;
                    break;
                case RefreshResult::failed:
                    result = SessionRestore::unreachable;
                    break;
                }
            }
            post([on_done, result] { on_done(result); });
        });
}

void TidalClient::load_current_user(std::function<void(std::string)> on_id, std::function<void(Error)> on_error)
{
    const auto session = tokens_.session();
    get_json<CurrentUser>(
        routes::me_user(), {}, parse_current_user,
        [this, session, on_id = std::move(on_id)](CurrentUser user) {
            if (session != tokens_.session())
                return;
            country_code_ = std::move(user.country_code);
            country_session_ = session;
            on_id(std::move(user.id));
        },
        std::move(on_error));
}

std::string_view TidalClient::country_code() const
{
    return country_session_ == tokens_.session() ? std::string_view{country_code_} : std::string_view{};
}

TidalClient::Fetched TidalClient::fetch(cpr::Session &session, const Route &route,
                                        const Params &params, std::uint64_t auth_session,
                                        const http_method method, const std::string &body,
                                        const std::string &idempotency_key)
{
    const std::string url = std::string{route.base} + std::string{route.path};

    const auto make_headers = [&](const std::string &token) {
        cpr::Header headers;
        headers["Accept"] = std::string{route.accept};
        headers["User-Agent"] = std::string{config::user_agent};
        if (route.authenticated)
            headers["Authorization"] = "Bearer " + token;
        for (const auto &[key, value] : route.extra_headers)
            headers[key] = value;
        if (!body.empty()) {
            headers["Content-Type"] = std::string{routes::jsonapi_accept};
            headers["Idempotency-Key"] = idempotency_key;
        }
        return headers;
    };

    cpr::Parameters cpr_params;
    for (const auto &[key, value] : params)
        cpr_params.Add(cpr::Parameter{key, value});

    const auto request = [&] {
        const std::string token = route.authenticated ? tokens_.access_token(auth_session)
                                                      : std::string{};
        if (route.authenticated && token.empty()) {
            cpr::Response unauthorized;
            unauthorized.status_code = 401;
            return unauthorized;
        }
        session.RemoveContent();
        session.SetUrl(cpr::Url{url});
        session.SetHeader(make_headers(token));
        session.SetParameters(cpr_params);
        session.SetTimeout(cpr::Timeout{30000});
        if (!body.empty())
            session.SetBody(cpr::Body{body});
        else if (method != http_method::get)
            session.SetBody(cpr::Body{""});
        switch (method) {
        case http_method::get:
            return session.Get();
        case http_method::post:
            return session.Post();
        case http_method::patch:
            return session.Patch();
        case http_method::del:
            return session.Delete();
        }
        return session.Get();
    };

    if (route.authenticated && tokens_.refresh(auth_session) != RefreshResult::ok)
        return {401, {}, "Not authenticated"};

    cpr::Response response = request();
    if (response.status_code == 401 && route.authenticated && tokens_.refresh(auth_session) == RefreshResult::ok)
        response = request();
    if (response.status_code == 429) {
        std::this_thread::sleep_for(std::chrono::seconds(retry_after_seconds(response.header)));
        response = request();
    }

    Fetched fetched;
    fetched.status = response.status_code;
    fetched.body = std::move(response.text);
    if (response.error.code != cpr::ErrorCode::OK)
        fetched.transport_error = response.error.message;
    return fetched;
}

void TidalClient::get_raw(Route route, Params params, std::function<void(std::string)> on_ok,
                          std::function<void(Error)> on_err)
{
    submit(
        [this, route, params = std::move(params), auth_session = tokens_.session(),
         on_ok = std::move(on_ok),
         on_err = std::move(on_err)](cpr::Session &session) mutable {
            Fetched fetched = fetch(session, route, params, auth_session);
            if (fetched.status != 200) {
                Error error = make_error(fetched);
                post_response(route, auth_session, [on_err, error] { on_err(error); });
                return;
            }

            post_response(route, auth_session,
                          [on_ok, body = std::move(fetched.body)]() mutable { on_ok(std::move(body)); });
        });
}

void TidalClient::upload_raw(std::string url, std::string method, std::string content_type,
                             std::vector<std::pair<std::string, std::string>> headers,
                             std::shared_ptr<const std::string> body, std::function<void()> on_ok,
                             std::function<void(Error)> on_err)
{
    submit([this, url = std::move(url), method = std::move(method),
            content_type = std::move(content_type), headers = std::move(headers),
            body = std::move(body), on_ok = std::move(on_ok),
            on_err = std::move(on_err)](cpr::Session &session) mutable {
        const auto fail = [this, on_err](Error error) {
            post([on_err, error = std::move(error)] { on_err(error); });
        };

        if (url.rfind("https://", 0) != 0) {
            fail({0, "upload", "Upload link is not HTTPS"});
            return;
        }
        if (method != "PUT" && method != "POST") {
            fail({0, "upload", "Unsupported upload method"});
            return;
        }

        cpr::Header request_headers;
        for (const auto &[key, value] : headers)
            request_headers[key] = value;
        if (!content_type.empty())
            request_headers["Content-Type"] = content_type;

        session.RemoveContent();
        session.SetUrl(cpr::Url{url});
        session.SetHeader(request_headers);
        session.SetParameters(cpr::Parameters{});
        session.SetTimeout(cpr::Timeout{120000});
        session.SetBody(cpr::Body{*body});

        const cpr::Response response = method == "POST" ? session.Post() : session.Put();
        if (response.status_code / 100 != 2) {
            Fetched fetched;
            fetched.status = response.status_code;
            fetched.body = response.text;
            if (response.error.code != cpr::ErrorCode::OK)
                fetched.transport_error = response.error.message;
            fail(make_error(fetched));
            return;
        }

        post([on_ok] { on_ok(); });
    });
}

std::string TidalClient::cache_key(const Route &route, const Params &params, std::uint64_t auth_session)
{
    std::string key = std::to_string(auth_session) + '\n' + std::string{route.base} + route.path;
    for (const auto &[name, value] : params)
        key.append("\n").append(name).append("=").append(value);
    return key;
}

Error TidalClient::make_error(const Fetched &fetched)
{
    Error error;
    error.status = fetched.status;

    if (!fetched.transport_error.empty()) {
        error.message = fetched.transport_error;
        return error;
    }

    error.message = "Request failed (HTTP " + std::to_string(fetched.status) + ")";

    simdjson::dom::parser parser;
    simdjson::dom::element root;
    if (parser.parse(fetched.body).get(root) != simdjson::SUCCESS)
        return error;

    if (const auto errors = json::array(root, "errors")) {
        if (const auto first = json::first(*errors)) {
            error.code = json::str(*first, "code");
            if (const std::string detail = json::str(*first, "detail"); !detail.empty())
                error.message = detail;
            return error;
        }
    }

    for (const std::string_view key : {"code", "detail", "message", "error"}) {
        const std::string value = json::str(root, key);
        if (value.empty())
            continue;
        if (key == "code") {
            if (error.code.empty())
                error.code = value;
            continue;
        }
        error.message = value;
        break;
    }

    return error;
}

} // namespace slidal::tidal
