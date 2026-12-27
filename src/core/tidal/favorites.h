#pragma once

#include "client.h"

#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace slidal::tidal
{

enum class fav_kind { track,
                      video,
                      album,
                      artist,
                      playlist,
                      blocked_artist };

class FavoritesService
{
  public:
    using ChangeListener = std::function<void(fav_kind kind, const std::string &id, bool favorite)>;
    using HydratedListener = std::function<void(fav_kind kind)>;
    using HydrateFailureListener = std::function<void(const Error &)>;
    using DoneListener = std::function<void(std::optional<Error>)>;

    explicit FavoritesService(TidalClient &client);

    void set_on_change(ChangeListener listener);
    void set_on_hydrated(HydratedListener listener);
    void set_on_hydrate_failed(HydrateFailureListener listener);

    void hydrate();
    void clear();

    [[nodiscard]] bool is_ready(fav_kind kind) const;
    [[nodiscard]] bool is_favorite(fav_kind kind, std::string_view id) const;

    void toggle(fav_kind kind, std::string id, DoneListener on_done = {});

  private:
    struct IdHash {
        using is_transparent = void;

        std::size_t operator()(std::string_view id) const
        {
            return std::hash<std::string_view>{}(id);
        }
    };

    using Ids = std::unordered_set<std::string, IdHash, std::equal_to<>>;

    struct IdsPage {
        Ids ids;
        std::string next_cursor;
    };

    enum class LoadState { idle,
                           loading,
                           ready,
                           failed };

    struct KindState {
        Ids ids;
        LoadState load{LoadState::idle};
    };

    [[nodiscard]] KindState &state(fav_kind kind);
    [[nodiscard]] const KindState &state(fav_kind kind) const;
    void pump();
    [[nodiscard]] static std::optional<IdsPage> parse_ids_page(simdjson::dom::element root,
                                                               fav_kind kind);

    TidalClient &client_;
    std::array<KindState, 6> kinds_;
    std::deque<std::pair<fav_kind, std::string>> pending_pages_;
    bool hydrating_{false};
    std::uint64_t generation_{0};
    std::set<std::pair<fav_kind, std::string>> in_flight_;
    ChangeListener on_change_;
    HydratedListener on_hydrated_;
    HydrateFailureListener on_hydrate_failed_;
    std::array<bool, 6> retried_{};
};

} // namespace slidal::tidal
