#pragma once

#include "core/dispatch.h"
#include "routes.h"
#include "token_store.h"

#include <simdjson.h>

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace cpr
{
class Session;
}

namespace slidal::tidal
{

struct Error {
    long status{0};
    std::string code;
    std::string message;
};

enum class SessionRestore { restored, missing, keychain_failed, expired, unreachable };

enum class http_method { get,
                         post,
                         patch,
                         del };

using Params = std::vector<std::pair<std::string, std::string>>;

class TidalClient
{
  public:
    TidalClient(TokenStore &tokens, Dispatcher dispatch, std::string_view locale);
    ~TidalClient();

    TidalClient(const TidalClient &) = delete;
    TidalClient &operator=(const TidalClient &) = delete;

    // Called on the UI thread. Requests receive a copy of the locale in their parameters.
    void set_locale(std::string_view locale);
    [[nodiscard]] Params desktop_params() const;

    void authenticate(std::function<void(SessionRestore)> on_done);
    void load_current_user(std::function<void(std::string)> on_id, std::function<void(Error)> on_error);
    [[nodiscard]] std::string_view country_code() const;

    template <class T, class Parse>
    void get_json(Route route, Params params, Parse parse, std::function<void(T)> on_ok,
                  std::function<void(Error)> on_err);

    template <class T, class Parse>
    void mutate_json(http_method method, Route route, Params params, std::string body, Parse parse,
                     std::function<void(T)> on_ok, std::function<void(Error)> on_err)
    {
        request_json(method, std::move(route), std::move(params), std::move(body), generate_uuid(),
                     true, std::move(parse), std::move(on_ok), std::move(on_err));
    }

    void get_raw(Route route, Params params, std::function<void(std::string)> on_ok,
                 std::function<void(Error)> on_err);

    void upload_raw(std::string url, std::string method, std::string content_type,
                    std::vector<std::pair<std::string, std::string>> headers,
                    std::shared_ptr<const std::string> body, std::function<void()> on_ok,
                    std::function<void(Error)> on_err);

  private:
    template <class T, class Parse>
    void request_json(http_method method, Route route, Params params, std::string body,
                      std::string idempotency_key, bool accept_any_2xx, Parse parse,
                      std::function<void(T)> on_ok, std::function<void(Error)> on_err);

    struct Fetched {
        long status{0};
        std::string body;
        std::string transport_error;
    };

    [[nodiscard]] Fetched fetch(cpr::Session &session, const Route &route, const Params &params,
                                std::uint64_t auth_session, http_method method = http_method::get,
                                const std::string &body = {},
                                const std::string &idempotency_key = {});
    [[nodiscard]] static Error make_error(const Fetched &fetched);
    void submit(std::function<void(cpr::Session &)> task);
    void run();
    void post(std::function<void()> fn);
    void post_response(const Route &route, std::uint64_t auth_session, std::function<void()> fn)
    {
        if (!route.authenticated) {
            post(std::move(fn));
            return;
        }
        post([this, auth_session, fn = std::move(fn)] {
            if (tokens_.session() == auth_session)
                fn();
        });
    }

    TokenStore &tokens_;
    Dispatcher dispatch_;
    std::string locale_;
    std::string country_code_;
    std::uint64_t country_session_{};
    std::vector<std::thread> workers_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::function<void(cpr::Session &)>> tasks_;
    bool stopped_{false};
};

template <class T, class Parse>
void TidalClient::get_json(Route route, Params params, Parse parse, std::function<void(T)> on_ok,
                           std::function<void(Error)> on_err)
{
    request_json(http_method::get, std::move(route), std::move(params), {}, {}, false,
                 std::move(parse), std::move(on_ok), std::move(on_err));
}

template <class T, class Parse>
void TidalClient::request_json(http_method method, Route route, Params params, std::string body,
                               std::string idempotency_key, bool accept_any_2xx, Parse parse,
                               std::function<void(T)> on_ok, std::function<void(Error)> on_err)
{
    submit(
        [this, method, route = std::move(route), params = std::move(params), body = std::move(body),
         idempotency_key = std::move(idempotency_key), accept_any_2xx,
         auth_session = tokens_.session(), parse = std::move(parse),
         on_ok = std::move(on_ok), on_err = std::move(on_err)](cpr::Session &session) mutable {
            const Fetched fetched = fetch(session, route, params, auth_session, method, body,
                                          idempotency_key);
            const bool success = accept_any_2xx ? fetched.status / 100 == 2 : fetched.status == 200;
            if (!success) {
                Error error = make_error(fetched);
                post_response(route, auth_session, [on_err, error] { on_err(error); });
                return;
            }

            simdjson::dom::parser parser;
            simdjson::dom::element root;
            if (parser.parse(fetched.body).get(root) != simdjson::SUCCESS) {
                post_response(route, auth_session,
                              [on_err] { on_err(Error{0, "parse", "Invalid response"}); });
                return;
            }

            auto value = parse(root);
            if (!value) {
                post_response(route, auth_session,
                              [on_err] { on_err(Error{0, "parse", "Unexpected response shape"}); });
                return;
            }

            post_response(route, auth_session,
                          [on_ok, value = std::move(*value)]() mutable { on_ok(std::move(value)); });
        });
}

} // namespace slidal::tidal
