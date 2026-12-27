#include "favorites.h"

#include "json.h"
#include "models.h"
#include "routes.h"

#include <utility>

namespace slidal::tidal
{

namespace
{

std::string_view type_for(fav_kind kind)
{
    switch (kind) {
    case fav_kind::track:
        return "tracks";
    case fav_kind::video:
        return "videos";
    case fav_kind::album:
        return "albums";
    case fav_kind::artist:
        return "artists";
    case fav_kind::playlist:
        return "playlists";
    case fav_kind::blocked_artist:
        return "artists";
    }
    return "tracks";
}

Route route_for(fav_kind kind)
{
    switch (kind) {
    case fav_kind::track:
        return routes::user_tracks();
    case fav_kind::video:
        return routes::user_videos();
    case fav_kind::album:
        return routes::user_albums();
    case fav_kind::artist:
        return routes::user_artists();
    case fav_kind::playlist:
        return routes::user_playlists();
    case fav_kind::blocked_artist:
        return routes::blocked_artists();
    }
    return routes::user_tracks();
}

std::size_t kind_index(fav_kind kind)
{
    return static_cast<std::size_t>(kind);
}

} // namespace

FavoritesService::FavoritesService(TidalClient &client) : client_(client) {}

void FavoritesService::set_on_change(ChangeListener listener)
{
    on_change_ = std::move(listener);
}

void FavoritesService::set_on_hydrated(HydratedListener listener)
{
    on_hydrated_ = std::move(listener);
}

void FavoritesService::set_on_hydrate_failed(HydrateFailureListener listener)
{
    on_hydrate_failed_ = std::move(listener);
}

void FavoritesService::hydrate()
{
    clear();
    for (const auto kind : {fav_kind::track, fav_kind::video, fav_kind::album, fav_kind::artist,
                            fav_kind::playlist, fav_kind::blocked_artist}) {
        state(kind).load = LoadState::loading;
        pending_pages_.emplace_back(kind, std::string{});
    }
    pump();
}

void FavoritesService::clear()
{
    ++generation_;
    kinds_ = {};
    pending_pages_.clear();
    hydrating_ = false;
    retried_.fill(false);
    in_flight_.clear();
}

bool FavoritesService::is_ready(fav_kind kind) const
{
    return state(kind).load == LoadState::ready;
}

bool FavoritesService::is_favorite(fav_kind kind, std::string_view id) const
{
    return state(kind).ids.contains(id);
}

void FavoritesService::toggle(fav_kind kind, std::string id, DoneListener on_done)
{
    if (id.empty())
        return;

    const auto load = state(kind).load;
    if (load != LoadState::ready) {
        if (on_done)
            on_done(Error{0, "favorites-not-ready", load == LoadState::failed ? "Favorites could not be loaded. Sign in again to retry." : "Favorites are still loading"});
        return;
    }

    const auto key = std::make_pair(kind, id);
    if (!in_flight_.insert(key).second)
        return;

    auto &ids = state(kind).ids;
    const bool existed = ids.erase(id) != 0;
    if (!existed)
        ids.insert(id);

    if (on_change_)
        on_change_(kind, id, !existed);

    const auto body = tidal::json::emit([&](tidal::json::Writer &w) {
        w.arr("data", [&](tidal::json::Writer &data) {
            data.obj_item([&](tidal::json::Writer &entry) {
                entry.kv("id", id);
                entry.kv("type", type_for(kind));
            });
        });
    });
    const auto generation = generation_;
    client_.mutate_json<bool>(
        existed ? http_method::del : http_method::post, route_for(kind), {}, body,
        [](simdjson::dom::element) { return std::optional<bool>{true}; },
        [this, key, generation, on_done](bool) {
            if (generation != generation_)
                return;
            in_flight_.erase(key);
            if (on_done)
                on_done(std::nullopt);
        },
        [this, key, generation, existed, on_done](Error error) {
            if (generation != generation_)
                return;
            const auto &[kind, id] = key;
            auto &ids = state(kind).ids;
            if (existed)
                ids.insert(id);
            else
                ids.erase(id);
            in_flight_.erase(key);
            if (on_change_)
                on_change_(kind, id, existed);
            if (on_done)
                on_done(std::move(error));
        });
}

FavoritesService::KindState &FavoritesService::state(fav_kind kind)
{
    return kinds_[kind_index(kind)];
}

const FavoritesService::KindState &FavoritesService::state(fav_kind kind) const
{
    return kinds_[kind_index(kind)];
}

void FavoritesService::pump()
{
    if (hydrating_ || pending_pages_.empty())
        return;

    auto [kind, cursor] = std::move(pending_pages_.front());
    pending_pages_.pop_front();
    hydrating_ = true;
    const auto generation = generation_;

    Params params;
    if (kind == fav_kind::playlist)
        params.emplace_back("collectionView", "FLAT");
    if (!cursor.empty())
        params.emplace_back("page[cursor]", cursor);

    client_.get_json<IdsPage>(
        route_for(kind), std::move(params),
        [kind](simdjson::dom::element root) { return parse_ids_page(root, kind); },
        [this, kind, generation](IdsPage page) {
            if (generation != generation_)
                return;
            auto &entry = state(kind);
            entry.ids.merge(page.ids);
            retried_[kind_index(kind)] = false;
            hydrating_ = false;
            if (page.next_cursor.empty()) {
                entry.load = LoadState::ready;
                if (on_hydrated_)
                    on_hydrated_(kind);
            } else {
                pending_pages_.emplace_back(kind, std::move(page.next_cursor));
            }
            pump();
        },
        [this, kind, generation, cursor = std::move(cursor)](const Error &error) {
            if (generation != generation_)
                return;
            hydrating_ = false;
            auto &retried = retried_[kind_index(kind)];
            if (!retried) {
                retried = true;
                pending_pages_.emplace_back(kind, cursor);
            } else {
                state(kind).load = LoadState::failed;
                if (on_hydrate_failed_)
                    on_hydrate_failed_(error);
            }
            pump();
        });
}

std::optional<FavoritesService::IdsPage> FavoritesService::parse_ids_page(
    simdjson::dom::element root, fav_kind kind)
{
    if (!root.is_object())
        return std::nullopt;

    const auto data = json::array(root, "data");
    if (!data && (json::field(root, "data") || !json::field(root, "links")))
        return std::nullopt;

    IdsPage page;
    if (data) {
        for (const auto &entry : *data) {
            if (json::str(entry, "type") != type_for(kind))
                continue;
            auto id = json::str(entry, "id");
            if (!id.empty())
                page.ids.insert(std::move(id));
        }
    }
    page.next_cursor = next_page_cursor(root);
    return page;
}

} // namespace slidal::tidal
