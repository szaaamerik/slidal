#pragma once

#include "app-window.h"

#include "controllers/cover_loader.h"
#include "core/tidal/client.h"
#include "core/tidal/favorites.h"
#include "core/tidal/models.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace slidal
{

class ArtistController
{
  public:
    static constexpr std::size_t top_tracks_preview_limit = 10;

    ArtistController(tidal::TidalClient &client, tidal::FavoritesService &favorites,
                     CoverLoader &covers, slint::ComponentHandle<AppWindow> window);

    void open(std::string_view artist_id);
    void clear();
    void open_top_tracks(std::string_view artist_id);
    void set_track_favorite(int track_id, bool favorite);
    void set_following(const std::string &artist_id, bool following);
    void set_blocked(const std::string &artist_id, bool blocked);
    void refresh_favorites(tidal::fav_kind kind);

  private:
    void apply_detail(tidal::ArtistDetail detail, std::uint64_t generation);
    void load_top_tracks(const std::string &artist_id, std::uint64_t generation);
    void fetch_top_tracks_page(const std::string &artist_id, std::uint64_t generation,
                               std::string cursor,
                               std::shared_ptr<slint::VectorModel<Song>> model,
                               std::shared_ptr<std::vector<Song>> accumulated);
    struct DiscographyShelf {
        std::string id;
        std::string title;
        std::vector<tidal::MediaCard> cards;
        std::string next_cursor;
    };

    struct DiscographyLoad {
        std::vector<DiscographyShelf> shelves;
        std::size_t pending{0};
        std::uint64_t generation{0};
        bool settled{false};
    };

    void load_discography(const std::string &artist_id, std::uint64_t generation);
    void walk_discography_sections(const std::string &page_id,
                                   std::shared_ptr<DiscographyLoad> load, std::string cursor,
                                   int section);
    void settle_discography(const std::shared_ptr<DiscographyLoad> &load);
    void fetch_more_shelf_items(const std::shared_ptr<DiscographyLoad> &load, std::size_t index,
                                std::string cursor);
    void finish_shelf_page(const std::shared_ptr<DiscographyLoad> &load);
    void publish_shelves(const DiscographyLoad &load);

    std::shared_ptr<slint::VectorModel<MediaCardRef>>
    build_cards(std::span<const tidal::MediaCard> cards, std::uint64_t generation);

    std::shared_ptr<slint::VectorModel<Song>> build_songs(std::vector<tidal::Track> tracks);

    tidal::TidalClient &client_;
    tidal::FavoritesService &favorites_;
    CoverLoader &covers_;
    slint::ComponentHandle<AppWindow> window_;
    std::uint64_t generation_{0};
    std::uint64_t top_tracks_generation_{0};
};

} // namespace slidal
