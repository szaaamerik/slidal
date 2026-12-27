#pragma once

#include <chrono>
#include <cstddef>
#include <list>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>

namespace slidal::tidal
{

class ResponseCache
{
  public:
    using Clock = std::chrono::steady_clock;
    using Body = std::shared_ptr<const std::string>;

    explicit ResponseCache(std::size_t max_bytes) : max_bytes_(max_bytes) {}

    [[nodiscard]] Body find(std::string_view key, Clock::time_point now = Clock::now());
    void store(std::string key, Body body, std::chrono::seconds fresh_for,
               Clock::time_point now = Clock::now());

  private:
    struct Entry {
        std::string key;
        Body body;
        Clock::time_point expires_at;
    };
    using Entries = std::list<Entry>;

    void erase(Entries::iterator entry);

    std::size_t max_bytes_;
    std::size_t bytes_{0};
    Entries oldest_first_;
    std::unordered_map<std::string_view, Entries::iterator> by_key_;
};

} // namespace slidal::tidal
