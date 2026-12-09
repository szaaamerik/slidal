#include "dynamic_feed_loader.h"

#include "controllers/card_rows.h"
#include "controllers/song_rows.h"
#include "core/tidal/routes.h"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <random>
#include <string>
#include <utility>

namespace slidal
{

namespace
{

constexpr std::string_view k_home_page_type = "HOME_STATIC";
constexpr std::size_t k_home_media_shortcut_limit = 5;
constexpr std::size_t k_grid_preview_target = 12;
constexpr std::string_view k_free_page_type = "HOME_FREE";
constexpr int k_row_cover_size = 80;

// Keep the page include free of modules.items.albums: hydrating album resources
// costs ~600ms of server time per request. Track covers arrive via per-module
// fetches for the few modules that contain tracks.
constexpr std::string_view k_page_include =
    "modules.items,modules.items.coverArt,modules.items.artists,modules.items.profileArt,"
    "modules.seedItem.coverArt,modules.seedItem.albums.coverArt,modules.seedItem.profileArt";

constexpr std::string_view k_module_include =
    "items.coverArt,items.artists,items.albums,items.albums.coverArt,items.profileArt";

enum class CoverTarget { seed,
                         card,
                         entry,
                         track };

struct PendingCover {
    std::size_t module{0};
    std::size_t index{0};
    CoverTarget target{CoverTarget::card};
    std::string url;
};

std::string joined_artists(const std::vector<tidal::TrackArtist> &artists)
{
    std::string names;
    for (const auto &artist : artists) {
        if (artist.name.empty())
            continue;
        if (!names.empty())
            names += ", ";
        names += artist.name;
    }
    return names;
}

std::string track_title(const tidal::Track &track)
{
    return track.version.empty() ? track.title : track.title + " (" + track.version + ")";
}

std::string session_refresh_seed()
{
    static const unsigned seed = std::random_device{}();
    return std::to_string(seed);
}

void patch_cover(slint::VectorModel<HomeModuleRef> &model, const PendingCover &task,
                 slint::Image image)
{
    if (task.module >= model.row_count())
        return;

    HomeModuleRef module = model.row_data(task.module).value();

    if (task.target == CoverTarget::seed) {
        auto seeds = std::static_pointer_cast<slint::VectorModel<MediaCardRef>>(module.seed);
        if (!seeds || seeds->row_count() == 0)
            return;
        auto seed = seeds->row_data(0).value();
        seed.cover = std::move(image);
        seeds->set_row_data(0, seed);
        return;
    } else if (task.target == CoverTarget::card) {
        auto cards = std::static_pointer_cast<slint::VectorModel<MediaCardRef>>(module.cards);
        if (!cards || task.index >= cards->row_count())
            return;
        MediaCardRef card = cards->row_data(task.index).value();
        card.cover = std::move(image);
        cards->set_row_data(task.index, card);
    } else if (task.target == CoverTarget::entry) {
        auto entries = std::static_pointer_cast<slint::VectorModel<HomeRowRef>>(module.rows);
        if (!entries || task.index >= entries->row_count())
            return;
        HomeRowRef entry = entries->row_data(task.index).value();
        entry.cover = std::move(image);
        entries->set_row_data(task.index, entry);
    } else {
        auto tracks = std::static_pointer_cast<slint::VectorModel<Song>>(module.tracks);
        if (!tracks || task.index >= tracks->row_count())
            return;
        Song song = tracks->row_data(task.index).value();
        song.cover = std::move(image);
        tracks->set_row_data(task.index, song);
    }

    model.set_row_data(task.module, module);
}

} // namespace

DynamicFeedLoader::DynamicFeedLoader(tidal::TidalClient &client, CoverLoader &covers,
                                     std::string page_type)
    : client_(client), covers_(covers), page_type_(std::move(page_type)),
      refresh_seed_(session_refresh_seed())
{
}

void DynamicFeedLoader::load(ModulesReady on_ready, Failed on_error)
{
    if (cached_) {
        on_ready(cached_);
        return;
    }

    auto load = std::make_shared<Load>();
    load->generation = ++generation_;
    load->on_ready = std::move(on_ready);
    load->on_error = std::move(on_error);

    fetch_page(load);
}

void DynamicFeedLoader::clear()
{
    ++generation_;
    cached_.reset();
}

void DynamicFeedLoader::fetch_page(const std::shared_ptr<Load> &load)
{
    tidal::Params params = client_.desktop_params();
    params.emplace_back("filter[pageType]", page_type_);
    params.emplace_back("refreshSeed", refresh_seed_);
    params.emplace_back("include", std::string{k_page_include});
    if (page_type_ != k_free_page_type)
        params.emplace_back("filter[subject]", "users:me");

    client_.get_json<tidal::DynamicPage>(
        tidal::routes::dynamic_pages(), std::move(params), tidal::parse_dynamic_page,
        [this, load](tidal::DynamicPage page) {
            if (load->generation != generation_)
                return;
            load->page_id = std::move(page.id);
            load->next_cursor = std::move(page.next_cursor);
            load->modules = std::move(page.modules);
            if (page_type_ == k_home_page_type) {
                bool found_shortcuts = false;
                std::erase_if(load->modules, [&](const tidal::DynamicModule &module) {
                    if (module.layout != tidal::DynamicLayout::shortcut)
                        return false;
                    return std::exchange(found_shortcuts, true);
                });
                if (!found_shortcuts) {
                    tidal::DynamicModule shortcuts;
                    shortcuts.layout = tidal::DynamicLayout::shortcut;
                    load->modules.insert(load->modules.begin(), std::move(shortcuts));
                } else {
                    const auto shortcuts = std::ranges::find(load->modules, tidal::DynamicLayout::shortcut,
                                                             &tidal::DynamicModule::layout);
                    std::rotate(load->modules.begin(), shortcuts, std::next(shortcuts));
                }
            }
            fetch_missing_items(load);
        },
        [this, load](tidal::Error error) {
            if (load->generation != generation_)
                return;
            load->on_error(std::move(error));
        });
}

void DynamicFeedLoader::fetch_next_page(const std::shared_ptr<Load> &load)
{
    tidal::Params params = client_.desktop_params();
    params.emplace_back("refreshSeed", refresh_seed_);
    params.emplace_back("include", std::string{k_page_include});
    params.emplace_back("page[cursor]", std::move(load->next_cursor));

    client_.get_json<tidal::DynamicModulesPage>(
        tidal::routes::dynamic_page_modules(load->page_id), std::move(params),
        tidal::parse_dynamic_modules_page,
        [this, load](tidal::DynamicModulesPage page) {
            if (load->generation != generation_)
                return;
            load->next_cursor = std::move(page.next_cursor);
            load->modules = std::move(page.modules);
            std::erase_if(load->modules, [](const tidal::DynamicModule &module) {
                return module.layout == tidal::DynamicLayout::shortcut;
            });
            fetch_missing_items(load);
        },
        [this, load](tidal::Error error) {
            if (load->generation == generation_ && load->model->row_count() == 0)
                load->on_error(std::move(error));
        });
}

void DynamicFeedLoader::fetch_missing_items(const std::shared_ptr<Load> &load)
{
    std::vector<std::string> missing;
    std::vector<std::size_t> short_grids;
    for (std::size_t index = 0; index < load->modules.size(); ++index) {
        const auto &module = load->modules[index];
        const bool rendered = module.layout == tidal::DynamicLayout::grid || module.layout == tidal::DynamicLayout::list;
        const bool has_tracks =
            std::any_of(module.items.begin(), module.items.end(),
                        [](const tidal::DynamicItem &item) { return item.is_track; });
        if (rendered && (module.items.empty() || has_tracks)) {
            missing.push_back(module.id);
        } else if (module.layout == tidal::DynamicLayout::grid && !module.items_next_cursor.empty()
                   && module.items.size() < k_grid_preview_target) {
            short_grids.push_back(index);
        }
    }

    if (missing.empty() && short_grids.empty()) {
        settle(load);
        return;
    }

    load->pending = missing.size() + short_grids.size();
    for (const auto index : short_grids)
        extend_grid_preview(load, index);

    for (auto &module_id : missing) {
        tidal::Params params = client_.desktop_params();
        params.emplace_back("include", std::string{k_module_include});
        params.emplace_back("refreshSeed", refresh_seed_);

        client_.get_json<tidal::DynamicModule>(
            tidal::routes::dynamic_module(module_id), std::move(params),
            tidal::parse_dynamic_module,
            [this, load, module_id](tidal::DynamicModule module) {
                if (load->generation != generation_)
                    return;
                for (auto &existing : load->modules) {
                    if (existing.id != module_id)
                        continue;

                    for (auto &item : module.items) {
                        if (!item.is_track || item.track.explicit_rating.has_value())
                            continue;

                        const auto previous = std::ranges::find_if(existing.items, [&](const auto &candidate) {
                            return candidate.is_track && candidate.track.id == item.track.id;
                        });
                        if (previous != existing.items.end())
                            item.track.explicit_rating = previous->track.explicit_rating;
                    }
                    existing.items = std::move(module.items);
                    existing.items_next_cursor = std::move(module.items_next_cursor);
                    break;
                }
                settle(load);
            },
            [this, load](tidal::Error) {
                if (load->generation != generation_)
                    return;
                settle(load);
            });
    }
}

void DynamicFeedLoader::extend_grid_preview(const std::shared_ptr<Load> &load, std::size_t module_index)
{
    const auto &module = load->modules[module_index];
    tidal::Params params = client_.desktop_params();
    params.emplace_back("refreshSeed", refresh_seed_);
    params.emplace_back("include", "items.coverArt,items.profileArt,items.artists,items.albums.coverArt");
    params.emplace_back("page[cursor]", module.items_next_cursor);

    client_.get_json<tidal::DynamicItemsPage>(
        tidal::routes::dynamic_module_items(module.id), std::move(params), tidal::parse_dynamic_items_page,
        [this, load, module_index](tidal::DynamicItemsPage page) {
            if (load->generation != generation_)
                return;

            auto &items = load->modules[module_index].items;
            for (auto &item : page.items) {
                if (items.size() >= k_grid_preview_target)
                    break;
                if (item.is_track)
                    continue;

                const bool duplicate = std::ranges::any_of(items, [&](const tidal::DynamicItem &existing) {
                    return existing.card.kind == item.card.kind && existing.card.id == item.card.id;
                });
                if (!duplicate)
                    items.push_back(std::move(item));
            }
            settle(load);
        },
        [this, load](tidal::Error) {
            if (load->generation == generation_)
                settle(load);
        });
}

void DynamicFeedLoader::settle(const std::shared_ptr<Load> &load)
{
    if (load->pending > 0)
        --load->pending;
    if (load->pending > 0)
        return;

    append_modules(*load);
    if (load->next_cursor.empty())
        cached_ = load->model;
    load->on_ready(load->model);
    if (load->generation == generation_ && !load->next_cursor.empty())
        fetch_next_page(load);
}

void DynamicFeedLoader::append_modules(const Load &load)
{
    const auto &model = load.model;
    std::vector<PendingCover> pending;

    for (const auto &module : load.modules) {
        const bool grid = module.layout == tidal::DynamicLayout::grid;
        const bool list = module.layout == tidal::DynamicLayout::list;
        const bool shortcuts = page_type_ == k_home_page_type && module.layout == tidal::DynamicLayout::shortcut;
        if (!shortcuts && ((!grid && !list) || module.items.empty()))
            continue;

        const bool has_tracks =
            std::any_of(module.items.begin(), module.items.end(),
                        [](const tidal::DynamicItem &item) { return item.is_track; });

        // A module holding tracks cannot be an artwork rail: tracks have no tile to open,
        // so render the whole module in server order instead.
        const bool as_list = !shortcuts && (list || has_tracks);

        std::vector<MediaCardRef> cards;
        std::vector<HomeRowRef> entries;
        std::vector<Song> tracks;
        std::vector<PendingCover> local_pending;

        for (const auto &item : module.items) {
            if (shortcuts && cards.size() == k_home_media_shortcut_limit)
                break;
            if (shortcuts && item.is_track)
                continue;

            if (item.is_track) {
                HomeRowRef entry;
                entry.kind = MediaKind::Track;
                entry.id = slint::SharedString{std::to_string(item.track.id)};
                entry.title = slint::SharedString{track_title(item.track)};
                entry.subtitle = slint::SharedString{joined_artists(item.track.artists)};
                entry.duration = item.track.duration;
                entry.track_index = static_cast<int>(tracks.size());
                entry.song = to_song(item.track);

                const std::string url = tidal::cover_url(item.track.cover, k_row_cover_size);
                local_pending.push_back({0, entries.size(), CoverTarget::entry, url});
                local_pending.push_back({0, tracks.size(), CoverTarget::track, url});

                tracks.push_back(entry.song);
                entries.push_back(std::move(entry));
                continue;
            }

            if (as_list) {
                HomeRowRef entry;
                entry.kind = to_media_kind(item.card.kind);
                entry.id = slint::SharedString{item.card.id};
                entry.title = slint::SharedString{item.card.title};
                entry.subtitle = slint::SharedString{item.card.subtitle};
                entry.is_explicit = item.card.is_explicit;
                entry.card = to_card_ref(item.card);
                entry.duration = item.card.duration;
                entry.track_index = 0;

                local_pending.push_back({0, entries.size(), CoverTarget::entry,
                                         tidal::cover_url(item.card.cover, k_row_cover_size)});
                entries.push_back(std::move(entry));
                continue;
            }

            const int cover_size = shortcuts ? k_row_cover_size : k_card_cover_size;
            local_pending.push_back({0, cards.size(), CoverTarget::card,
                                     tidal::cover_url(item.card.cover, cover_size)});
            cards.push_back(to_card_ref(item.card));
        }

        if (!shortcuts && cards.empty() && entries.empty())
            continue;

        const std::size_t module_index = model->row_count();
        for (auto &cover : local_pending)
            pending.push_back({module_index, cover.index, cover.target, std::move(cover.url)});

        HomeModuleRef row;
        row.title = slint::SharedString{module.title};
        if (!shortcuts && (!as_list || !module.items_next_cursor.empty()) && (module.view_all_layout == tidal::DynamicLayout::grid ||
                           module.view_all_layout == tidal::DynamicLayout::list)) {
            row.view_all_id = slint::SharedString{module.id};
            row.view_all_layout = module.view_all_layout == tidal::DynamicLayout::list
                ? ModuleLayout::List : ModuleLayout::Grid;
            row.refresh_seed = slint::SharedString{refresh_seed_};
        }
        if (!module.seed.id.empty()) {
            row.seed = std::make_shared<slint::VectorModel<MediaCardRef>>(
                std::vector{to_card_ref(module.seed)});
            pending.push_back({module_index, 0, CoverTarget::seed,
                               tidal::cover_url(module.seed.cover, k_row_cover_size)});
        }
        row.layout = shortcuts ? ModuleLayout::Shortcuts
            : as_list ? ModuleLayout::List : ModuleLayout::Grid;
        row.cards = std::make_shared<slint::VectorModel<MediaCardRef>>(std::move(cards));
        auto rows = std::make_shared<slint::VectorModel<HomeRowRef>>(std::move(entries));
        row.rows = rows;
        row.tracks = std::make_shared<slint::VectorModel<Song>>(std::move(tracks));
        model->push_back(row);
        for (std::size_t index = 0; index < rows->row_count(); ++index) {
            load_row_playlist_duration(client_, rows, index, [this, generation = load.generation] {
                return generation == generation_;
            });
        }
    }

    for (const auto &cover : pending) {
        if (cover.url.empty())
            continue;

        if (const slint::Image cached = covers_.get(cover.url); cached.size().width > 0) {
            patch_cover(*model, cover, cached);
            continue;
        }

        covers_.when_ready(cover.url,
                           [this, model, cover, generation = load.generation](slint::Image image) {
                               if (generation != generation_)
                                   return;
                               patch_cover(*model, cover, std::move(image));
                           });
    }
}

} // namespace slidal
