#pragma once

#include "app-window.h"

#include "controllers/cover_loader.h"
#include "core/tidal/client.h"
#include "core/tidal/favorites.h"
#include "core/tidal/models.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace slidal
{

class AlbumController
{
  public:
    AlbumController(tidal::TidalClient &client, tidal::FavoritesService &favorites,
                    CoverLoader &covers, slint::ComponentHandle<AppWindow> window);

    void open(std::string_view album_id);
    void clear();
    void set_track_favorite(int track_id, bool favorite, bool is_video = false);
    void set_album_favorite(const std::string &album_id, bool favorite);
    void refresh_favorites(tidal::fav_kind kind);

  private:
    void apply_detail(tidal::AlbumDetail detail, std::uint64_t generation, std::string country_code);
    void fetch_tracks_page(const std::string &album_id, std::uint64_t generation, std::string cursor,
                           std::shared_ptr<slint::VectorModel<Song>> model, std::string country_code);
    void insert_items(slint::VectorModel<Song> &model, const std::vector<tidal::Track> &tracks);
    void update_playback_actions(std::uint64_t generation);
    void fetch_purchases(bool albums, std::uint64_t generation, std::string cursor = {});
    void load_shelves(const std::string &album_id, std::uint64_t generation);
    void apply_shelves(const std::string &album_id, const std::string &page_id,
                       std::vector<tidal::DynamicModule> modules, std::string cursor,
                       std::uint64_t generation,
                       std::shared_ptr<slint::VectorModel<DiscographyShelfRef>> shelves);
    void finish_shelves(std::uint64_t generation);
    void append_shelf_items(const std::string &album_id, std::string module_id,
                            std::uint64_t generation,
                            std::shared_ptr<slint::VectorModel<MediaCardRef>> model,
                            tidal::DynamicItemsPage page);

    tidal::TidalClient &client_;
    tidal::FavoritesService &favorites_;
    CoverLoader &covers_;
    slint::ComponentHandle<AppWindow> window_;
    std::uint64_t generation_{0};
    int album_item_count_{};
    bool album_purchase_only_{};
    bool album_owned_{};
    bool purchases_requested_{};
    std::unordered_set<int> owned_tracks_;
};

} // namespace slidal
