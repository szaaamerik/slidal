#include "response_cache.h"

#include <iterator>
#include <utility>

namespace slidal::tidal
{

ResponseCache::Body ResponseCache::find(std::string_view key, Clock::time_point now)
{
    const auto found = by_key_.find(key);
    if (found == by_key_.end())
        return {};
    if (now >= found->second->expires_at) {
        erase(found->second);
        return {};
    }
    return found->second->body;
}

void ResponseCache::store(std::string key, Body body, std::chrono::seconds fresh_for,
                          Clock::time_point now)
{
    if (const auto found = by_key_.find(key); found != by_key_.end())
        erase(found->second);
    if (body->size() > max_bytes_)
        return;

    bytes_ += body->size();
    oldest_first_.push_back({std::move(key), std::move(body), now + fresh_for});
    const auto added = std::prev(oldest_first_.end());
    by_key_.emplace(added->key, added);

    while (!oldest_first_.empty() && (bytes_ > max_bytes_ || now >= oldest_first_.front().expires_at))
        erase(oldest_first_.begin());
}

void ResponseCache::erase(Entries::iterator entry)
{
    bytes_ -= entry->body->size();
    by_key_.erase(entry->key);
    oldest_first_.erase(entry);
}

} // namespace slidal::tidal
