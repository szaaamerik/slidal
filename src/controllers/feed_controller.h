#pragma once

#include "app-window.h"

#include "controllers/cover_loader.h"
#include "controllers/dynamic_feed_loader.h"
#include "controllers/ui_error.h"
#include "core/tidal/client.h"

#include <algorithm>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace slidal
{

template <typename View>
class FeedController
{
  public:
    FeedController(tidal::TidalClient &client, CoverLoader &covers,
                   slint::ComponentHandle<AppWindow> window, std::string page_type, NavPage page)
        : feed_(client, covers, std::move(page_type)), window_(std::move(window)), page_(page)
    {
    }

    void open()
    {
        window_->global<Navigation>().set_page(page_);

        auto &view = window_->global<View>();
        view.set_error(slint::SharedString{});
        view.set_loading(!has_modules());

        feed_.load([this](std::shared_ptr<slint::Model<HomeModuleRef>> modules) { publish(std::move(modules)); },
                   [this](const tidal::Error &error) {
                       const auto &messages = window_->template global<UiMessages>();
                       auto fallback = std::is_same_v<View, ExploreView>
                           ? messages.invoke_could_not_load_explore()
                           : messages.invoke_could_not_load_home();
                       fail(ui_error(window_, error.message, std::move(fallback)));
                   });
    }

    // Rows prepended above the feed modules, replacing duplicate personal mixes.
    void set_prefix(std::shared_ptr<slint::Model<HomeModuleRef>> prefix)
    {
        prefix_ = std::move(prefix);
        if (last_feed_)
            publish(last_feed_);
    }

    void clear()
    {
        feed_.clear();
        last_feed_.reset();
        auto &view = window_->global<View>();
        view.set_modules(no_modules());
        view.set_loading(false);
        view.set_error(slint::SharedString{});
    }

  private:
    [[nodiscard]] bool has_modules() const
    {
        const auto modules = window_->global<View>().get_modules();
        return modules && modules->row_count() > 0;
    }

    void publish(std::shared_ptr<slint::Model<HomeModuleRef>> modules)
    {
        last_feed_ = modules;

        std::shared_ptr<slint::Model<HomeModuleRef>> combined = modules;
        if (prefix_ && prefix_->row_count() > 0) {
            std::vector<HomeModuleRef> rows;
            std::vector<slint::SharedString> mix_ids;
            rows.reserve(prefix_->row_count() + modules->row_count());
            std::size_t first_shelf = 0;
            if (const auto first = modules->row_data(0); first && first->layout == ModuleLayout::Shortcuts) {
                rows.push_back(*first);
                first_shelf = 1;
            }
            for (std::size_t i = 0; i < prefix_->row_count(); ++i) {
                auto row = prefix_->row_data(i).value();
                if (row.custom_mixes && row.cards) {
                    for (std::size_t c = 0; c < row.cards->row_count(); ++c)
                        mix_ids.push_back(row.cards->row_data(c).value().id);
                }
                rows.push_back(std::move(row));
            }

            // Playlist IDs are shared across locales. Keep shelves with any other content.
            const auto duplicates_mixes = [&mix_ids](const auto &items) {
                if (!items || items->row_count() == 0)
                    return false;
                for (std::size_t i = 0; i < items->row_count(); ++i) {
                    const auto item = items->row_data(i).value();
                    if (std::find(mix_ids.begin(), mix_ids.end(), item.id) == mix_ids.end())
                        return false;
                }
                return true;
            };
            for (std::size_t i = first_shelf; i < modules->row_count(); ++i) {
                auto row = modules->row_data(i).value();
                const bool duplicate = row.layout == ModuleLayout::List
                    ? duplicates_mixes(row.rows)
                    : duplicates_mixes(row.cards);
                if (!duplicate)
                    rows.push_back(std::move(row));
            }
            combined = std::make_shared<slint::VectorModel<HomeModuleRef>>(std::move(rows));
        }

        auto &view = window_->global<View>();
        view.set_modules(std::move(combined));
        view.set_loading(false);
        view.set_error(slint::SharedString{});
    }

    void fail(slint::SharedString error)
    {
        auto &view = window_->global<View>();
        view.set_loading(false);
        if (has_modules())
            return;
        view.set_error(std::move(error));
    }

    static std::shared_ptr<slint::VectorModel<HomeModuleRef>> no_modules()
    {
        return std::make_shared<slint::VectorModel<HomeModuleRef>>(std::vector<HomeModuleRef>{});
    }

    DynamicFeedLoader feed_;
    slint::ComponentHandle<AppWindow> window_;
    NavPage page_;
    std::shared_ptr<slint::Model<HomeModuleRef>> prefix_;
    std::shared_ptr<slint::Model<HomeModuleRef>> last_feed_;
};

} // namespace slidal
