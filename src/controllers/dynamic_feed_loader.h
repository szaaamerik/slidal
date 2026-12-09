#pragma once

#include "app-window.h"

#include "controllers/cover_loader.h"
#include "core/tidal/client.h"
#include "core/tidal/models.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace slidal
{

class DynamicFeedLoader
{
  public:
    using ModulesReady = std::function<void(std::shared_ptr<slint::Model<HomeModuleRef>>)>;
    using Failed = std::function<void(tidal::Error)>;

    DynamicFeedLoader(tidal::TidalClient &client, CoverLoader &covers, std::string page_type);

    void load(ModulesReady on_ready, Failed on_error);
    void clear();

  private:
    struct Load {
        std::uint64_t generation{0};
        std::vector<tidal::DynamicModule> modules;
        std::shared_ptr<slint::VectorModel<HomeModuleRef>> model =
            std::make_shared<slint::VectorModel<HomeModuleRef>>();
        std::string page_id;
        std::string next_cursor;
        std::size_t pending{0};
        ModulesReady on_ready;
        Failed on_error;
    };

    void fetch_page(const std::shared_ptr<Load> &load);
    void fetch_next_page(const std::shared_ptr<Load> &load);
    void fetch_missing_items(const std::shared_ptr<Load> &load);
    void extend_grid_preview(const std::shared_ptr<Load> &load, std::size_t module_index);
    void settle(const std::shared_ptr<Load> &load);
    void append_modules(const Load &load);

    tidal::TidalClient &client_;
    CoverLoader &covers_;
    std::string page_type_;
    std::string refresh_seed_;
    std::uint64_t generation_{0};
    std::shared_ptr<slint::Model<HomeModuleRef>> cached_;
};

} // namespace slidal
