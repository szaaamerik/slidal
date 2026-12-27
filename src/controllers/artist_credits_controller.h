#pragma once

#include "app-window.h"

#include "controllers/cover_loader.h"
#include "core/tidal/client.h"
#include "core/tidal/credits.h"
#include "core/tidal/favorites.h"

#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace slidal
{

class ArtistCreditsController
{
  public:
    ArtistCreditsController(tidal::TidalClient &client, tidal::FavoritesService &favorites,
                            CoverLoader &covers, slint::ComponentHandle<AppWindow> window);

    void open(std::string_view artist_id, std::string_view artist_name);
    void pause();
    void clear();
    void retry();
    void select_role(int index);
    void set_track_favorite(int track_id, bool favorite, bool is_video = false);
    void refresh_favorites(tidal::fav_kind kind);

  private:
    using CategoryMap = std::unordered_map<int, std::vector<int>>;

    void load_first_page();
    void load_next_page();
    void append(std::vector<tidal::ContributionTrack> tracks);
    void load_next_analysis();
    void publish_tracks();

    tidal::TidalClient &client_;
    tidal::FavoritesService &favorites_;
    CoverLoader &covers_;
    slint::ComponentHandle<AppWindow> window_;
    std::shared_ptr<slint::VectorModel<Song>> songs_;
    std::shared_ptr<CategoryMap> categories_;
    std::vector<int> role_ids_;
    std::deque<std::size_t> analysis_rows_;
    bool analysing_{false};
    std::string data_path_;
    int next_offset_{0};
    int total_{0};
    bool active_{false};
    bool fetching_{false};
    std::uint64_t generation_{0};
};

} // namespace slidal
