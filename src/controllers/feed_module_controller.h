#pragma once

#include "app-window.h"

#include "controllers/cover_loader.h"
#include "core/tidal/client.h"
#include "core/tidal/favorites.h"
#include "core/tidal/models.h"

namespace slidal
{

class FeedModuleController
{
  public:
    FeedModuleController(tidal::TidalClient &client, tidal::FavoritesService &favorites,
                         CoverLoader &covers, slint::ComponentHandle<AppWindow> window);

    void open(std::string id, std::string_view title, ModuleLayout layout, std::string seed);
    void clear();
    void set_track_favorite(int id, bool favorite, bool video = false);

  private:
    void fetch_page();
    void append_items(const std::vector<tidal::DynamicItem> &items, std::uint64_t generation);

    tidal::TidalClient &client_;
    tidal::FavoritesService &favorites_;
    CoverLoader &covers_;
    slint::ComponentHandle<AppWindow> window_;
    std::shared_ptr<slint::VectorModel<MediaCardRef>> cards_;
    std::shared_ptr<slint::VectorModel<HomeRowRef>> rows_;
    std::shared_ptr<slint::VectorModel<Song>> songs_;
    std::string id_;
    std::string seed_;
    std::string cursor_;
    std::uint64_t generation_{0};
};

}
