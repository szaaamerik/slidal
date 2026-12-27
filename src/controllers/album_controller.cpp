#include "album_controller.h"

#include "controllers/ui_error.h"

#include "controllers/card_rows.h"
#include "controllers/song_rows.h"
#include "core/tidal/routes.h"

#include <chrono>
#include <charconv>
#include <cstddef>
#include <cstdio>
#include <memory>
#include <tuple>
#include <utility>

namespace slidal
{

namespace
{

constexpr int k_album_cover_size = 640;
constexpr std::size_t k_shelf_cap = 25;

std::string future_release_date(const std::string &release_date)
{
    if (release_date.size() != 10)
        return {};
    int year = 0;
    int month = 0;
    int day = 0;
    if (std::sscanf(release_date.c_str(), "%d-%d-%d", &year, &month, &day) != 3)
        return {};
    const std::chrono::year_month_day released{
        std::chrono::year{year}, std::chrono::month{static_cast<unsigned>(month)},
        std::chrono::day{static_cast<unsigned>(day)}};
    if (!released.ok())
        return {};
    const std::chrono::year_month_day today{std::chrono::floor<std::chrono::days>(
        local_time_or_utc(std::chrono::floor<std::chrono::seconds>(
            std::chrono::system_clock::now())))};
    if (released <= today)
        return {};
    return format_ymd(released);
}

} // namespace

AlbumController::AlbumController(tidal::TidalClient &client, tidal::FavoritesService &favorites,
                                 CoverLoader &covers, slint::ComponentHandle<AppWindow> window)
    : client_(client), favorites_(favorites), covers_(covers), window_(std::move(window))
{
}

void AlbumController::open(std::string_view album_id)
{
    const std::uint64_t generation = ++generation_;
    auto &view = window_->global<AlbumView>();
    window_->global<Navigation>().set_page(NavPage::Album);

    view.invoke_clear();
    view.set_album_id(slint::SharedString{album_id});
    view.set_share_url(slint::SharedString{"https://tidal.com/album/" + std::string(album_id)});
    view.set_loading(true);
    album_purchase_only_ = false;
    album_owned_ = false;
    purchases_requested_ = false;
    owned_tracks_.clear();

    tidal::Params params = {
        {"include", "items,items.artists,items.albums,artists,coverArt,providers,usageRules,"
                    "items.usageRules,items.providers"},
    };
    std::string country_code{client_.country_code()};
    if (!country_code.empty())
        params.emplace_back("countryCode", country_code);

    client_.get_json<tidal::AlbumDetail>(
        tidal::routes::album(album_id), std::move(params), tidal::parse_album_detail,
        [this, generation, country_code = std::move(country_code)](tidal::AlbumDetail detail) mutable {
            if (generation != generation_)
                return;
            apply_detail(std::move(detail), generation, std::move(country_code));
        },
        [this, generation](tidal::Error error) {
            if (generation != generation_)
                return;
            auto &view = window_->global<AlbumView>();
            view.set_loading(false);
            view.set_error(ui_error(window_, error.message,
                         window_->global<UiMessages>().invoke_could_not_load_album()));
            finish_shelves(generation);
        });
}

void AlbumController::clear()
{
    ++generation_;
    owned_tracks_.clear();
    auto &view = window_->global<AlbumView>();
    view.invoke_clear();
    view.set_loading(false);
    view.set_error(slint::SharedString{});
    view.set_album_id(slint::SharedString{});
    view.set_share_url(slint::SharedString{});
}

void AlbumController::apply_detail(tidal::AlbumDetail detail, std::uint64_t generation, std::string country_code)
{
    auto &view = window_->global<AlbumView>();
    album_purchase_only_ = detail.album.purchase_only;
    album_item_count_ = detail.album.number_of_items;

    int total_duration = detail.album.duration;
    if (total_duration <= 0)
        for (const auto &track : detail.tracks)
            total_duration += track.duration;

    auto title = detail.album.title;
    if (!detail.album.version.empty()) {
        const auto suffix = " (" + detail.album.version + ")";
        if (!title.ends_with(suffix))
            title += suffix;
    }
    view.set_title(slint::SharedString{title});
    view.set_is_explicit(detail.album.is_explicit);
    view.set_album_type(slint::SharedString{detail.album.album_type});
    view.set_duration_seconds(total_duration);
    view.set_disc_count(detail.album.number_of_volumes);
    view.set_release_date(slint::SharedString{detail.album.release_date});
    view.set_future_release_date(slint::SharedString{future_release_date(detail.album.release_date)});
    view.set_copyright(slint::SharedString{detail.album.copyright});
    view.set_label(slint::SharedString{detail.label});
    view.set_is_favorite(favorites_.is_favorite(tidal::fav_kind::album, detail.album.id));

    std::vector<ArtistRef> artists;
    artists.reserve(detail.artists.size());
    for (const auto &artist : detail.artists)
        artists.push_back(to_artist_ref(artist));
    view.set_artists(std::make_shared<slint::VectorModel<ArtistRef>>(std::move(artists)));

    const std::string url = tidal::cover_url(detail.album.cover, k_album_cover_size);
    view.set_cover(covers_.get(url));
    if (!url.empty() && covers_.get(url).size().width == 0) {
        covers_.when_ready(url,
                           [this, generation](slint::Image image) {
                               if (generation == generation_)
                                   window_->global<AlbumView>().set_cover(std::move(image));
                           });
    }

    auto songs_model = std::make_shared<slint::VectorModel<Song>>();
    insert_items(*songs_model, detail.tracks);
    view.set_songs(songs_model);
    view.set_loading(false);
    view.set_error(slint::SharedString{});
    update_playback_actions(generation);

    if (!detail.next_cursor.empty()) {
        const std::string album_id = detail.album.id;
        std::string cursor = std::move(detail.next_cursor);
        fetch_tracks_page(album_id, generation, std::move(cursor), std::move(songs_model), std::move(country_code));
    }

    view.set_shelves_loading(true);
    load_shelves(detail.album.id, generation);
}

void AlbumController::fetch_tracks_page(const std::string &album_id, std::uint64_t generation,
                                        std::string cursor,
                                        std::shared_ptr<slint::VectorModel<Song>> model, std::string country_code)
{
    tidal::Params params = {
        {"include", "items,items.artists,items.albums,items.albums.coverArt,items.usageRules,items.providers"},
    };
    if (!country_code.empty())
        params.emplace_back("countryCode", country_code);
    if (!cursor.empty())
        params.emplace_back("page[cursor]", std::move(cursor));

    client_.get_json<tidal::PlaylistItemsPage>(
        tidal::routes::album_items(album_id), std::move(params), tidal::parse_playlist_items,
        [this, album_id, generation, model, country_code = std::move(country_code)](tidal::PlaylistItemsPage page) mutable {
            if (generation != generation_)
                return;

            insert_items(*model, page.tracks);
            update_playback_actions(generation);

            if (!page.next_cursor.empty())
                fetch_tracks_page(album_id, generation, std::move(page.next_cursor), model, std::move(country_code));
        },
        [](tidal::Error) {});
}

void AlbumController::insert_items(slint::VectorModel<Song> &model,
                                   const std::vector<tidal::Track> &tracks)
{
    const auto &view = window_->global<AlbumView>();
    int video_count = view.get_video_count();
    for (const auto &track : tracks) {
        const auto kind = track.is_video ? tidal::fav_kind::video : tidal::fav_kind::track;
        auto song = to_song(track, favorites_.is_favorite(kind, std::to_string(track.id)));
        video_count += track.is_video;

        auto index = model.row_count();
        const auto position = std::tie(track.disc_number, track.track_number);
        song.track.disc_start = true;
        while (index > 0) {
            const auto previous = model.row_data(index - 1);
            if (std::tie(previous->track.disc_number, previous->track.track_number) <= position) {
                song.track.disc_start = previous->track.disc_number != track.disc_number;
                break;
            }
            --index;
        }
        model.insert(index, song);
        if (auto next = model.row_data(index + 1)) {
            const bool disc_start = next->track.disc_number != track.disc_number;
            if (next->track.disc_start != disc_start) {
                next->track.disc_start = disc_start;
                model.set_row_data(index + 1, *next);
            }
        }
    }
    view.set_video_count(video_count);
    view.set_track_count(std::max(album_item_count_, static_cast<int>(model.row_count())) - video_count);
}

void AlbumController::update_playback_actions(std::uint64_t generation)
{
    const auto &view = window_->global<AlbumView>();
    const auto songs = song_vector_model(view.get_songs());
    if (!songs)
        return;

    int first_playable = -1;
    int first_paid = -1;
    bool has_paid = album_purchase_only_;
    for (std::size_t i = 0; i < songs->row_count(); ++i) {
        auto song = *songs->row_data(i);
        if (song.track.purchase_only) {
            has_paid = true;
            if (album_owned_ || owned_tracks_.contains(song.track.id)) {
                song.track.purchase_only = false;
                songs->set_row_data(i, song);
            }
        }
        if (song.track.purchase_only && first_paid < 0)
            first_paid = static_cast<int>(i);
        if (!song.track.purchase_only && first_playable < 0)
            first_playable = static_cast<int>(i);
    }
    view.set_play_index(first_playable >= 0 ? first_playable : first_paid);
    view.set_can_shuffle(first_playable >= 0);
    view.set_show_tidal_listing(!album_owned_ && (album_purchase_only_ || first_paid >= 0));
    if (has_paid && !purchases_requested_) {
        purchases_requested_ = true;
        fetch_purchases(true, generation);
        fetch_purchases(false, generation);
    }
}

void AlbumController::fetch_purchases(bool albums, std::uint64_t generation, std::string cursor)
{
    tidal::Params params{{"filter[owners.id]", "me"}, {"filter[subject.type]", albums ? "albums" : "tracks"},
                         {"includeLinkage", "subject"}};
    if (!cursor.empty())
        params.emplace_back("page[cursor]", cursor);
    client_.get_json<tidal::PurchasesPage>(
        tidal::routes::purchases(), std::move(params), tidal::parse_purchases_page,
        [this, albums, generation, cursor = std::move(cursor)](tidal::PurchasesPage page) {
            if (generation != generation_)
                return;
            const auto album_id = window_->global<AlbumView>().get_album_id();
            for (const auto &id : page.subject_ids) {
                if (albums) {
                    if (std::string_view{album_id} == id)
                        album_owned_ = true;
                } else {
                    int track_id{};
                    const auto end = id.data() + id.size();
                    const auto [last, error] = std::from_chars(id.data(), end, track_id);
                    if (error == std::errc{} && last == end && track_id > 0)
                        owned_tracks_.insert(track_id);
                }
            }
            update_playback_actions(generation);
            if (!page.next_cursor.empty() && page.next_cursor != cursor)
                fetch_purchases(albums, generation, std::move(page.next_cursor));
        },
        [](tidal::Error) {});
}

void AlbumController::load_shelves(const std::string &album_id, std::uint64_t generation)
{
    auto params = client_.desktop_params();
    params.emplace_back("filter[pageType]", "ALBUM");
    params.emplace_back("filter[subject]", "albums:" + album_id);
    params.emplace_back("include",
                        "modules.items.coverArt,modules.items.profileArt,modules.items.thumbnailArt,"
                        "modules.items.artists");

    auto shelves = std::make_shared<slint::VectorModel<DiscographyShelfRef>>();
    window_->global<AlbumView>().set_shelves(shelves);
    client_.get_json<tidal::DynamicPage>(
        tidal::routes::dynamic_pages(), std::move(params), tidal::parse_dynamic_page,
        [this, album_id, generation, shelves](tidal::DynamicPage page) {
            apply_shelves(album_id, page.id, std::move(page.modules), std::move(page.next_cursor),
                          generation, shelves);
        },
        [this, generation](tidal::Error) { finish_shelves(generation); });
}

void AlbumController::apply_shelves(const std::string &album_id, const std::string &page_id,
                                    std::vector<tidal::DynamicModule> modules, std::string cursor,
                                    std::uint64_t generation,
                                    std::shared_ptr<slint::VectorModel<DiscographyShelfRef>> shelves)
{
    if (generation != generation_)
        return;

    for (auto &module : modules) {
        auto items = std::make_shared<slint::VectorModel<MediaCardRef>>();
        append_shelf_items(album_id, std::move(module.id), generation, items,
                           {std::move(module.items), std::move(module.items_next_cursor)});
        shelves->push_back({slint::SharedString{module.title}, std::move(items)});
    }

    if (cursor.empty()) {
        finish_shelves(generation);
        return;
    }

    auto params = client_.desktop_params();
    params.emplace_back("include",
                        "modules.items.coverArt,modules.items.profileArt,modules.items.thumbnailArt,"
                        "modules.items.artists");
    params.emplace_back("page[cursor]", std::move(cursor));
    client_.get_json<tidal::DynamicModulesPage>(
        tidal::routes::dynamic_page_modules(page_id), std::move(params),
        tidal::parse_dynamic_modules_page,
        [this, album_id, page_id, generation, shelves](tidal::DynamicModulesPage page) {
            apply_shelves(album_id, page_id, std::move(page.modules), std::move(page.next_cursor),
                          generation, shelves);
        },
        [this, generation](tidal::Error) { finish_shelves(generation); });
}

void AlbumController::finish_shelves(std::uint64_t generation)
{
    if (generation != generation_)
        return;

    window_->global<AlbumView>().set_shelves_loading(false);
}

void AlbumController::append_shelf_items(
    const std::string &album_id, std::string module_id,
    std::uint64_t generation, std::shared_ptr<slint::VectorModel<MediaCardRef>> model,
    tidal::DynamicItemsPage page)
{
    if (generation != generation_)
        return;

    std::vector<tidal::MediaCard> cards;
    for (auto &item : page.items) {
        if (model->row_count() + cards.size() >= k_shelf_cap)
            break;
        if (!item.is_track &&
            (item.card.kind != tidal::MediaCardKind::album || item.card.id != album_id))
            cards.push_back(std::move(item.card));
    }
    append_card_rows(covers_, model, cards, [this, generation] { return generation == generation_; });

    if (page.next_cursor.empty() || model->row_count() >= k_shelf_cap)
        return;

    auto params = client_.desktop_params();
    params.emplace_back("include", "items.coverArt,items.profileArt,items.thumbnailArt,items.artists");
    params.emplace_back("page[cursor]", std::move(page.next_cursor));
    const auto route = tidal::routes::dynamic_module_items(module_id);
    client_.get_json<tidal::DynamicItemsPage>(
        route, std::move(params), tidal::parse_dynamic_items_page,
        [this, album_id, module_id = std::move(module_id), generation, model](
            tidal::DynamicItemsPage next) {
            append_shelf_items(album_id, module_id, generation, model, std::move(next));
        },
        [](tidal::Error) {});
}

void AlbumController::set_track_favorite(int track_id, bool favorite, bool is_video)
{
    if (auto model = song_vector_model(window_->global<AlbumView>().get_songs()))
        apply_track_favorite(*model, track_id, favorite, is_video);
}

void AlbumController::set_album_favorite(const std::string &album_id, bool favorite)
{
    auto &view = window_->global<AlbumView>();
    if (std::string{view.get_album_id()} == album_id)
        view.set_is_favorite(favorite);
}

void AlbumController::refresh_favorites(tidal::fav_kind kind)
{
    auto &view = window_->global<AlbumView>();
    if (kind == tidal::fav_kind::album) {
        const auto album_id = view.get_album_id();
        if (!album_id.empty())
            view.set_is_favorite(favorites_.is_favorite(kind, album_id));
    } else if (auto model = song_vector_model(view.get_songs())) {
        seed_track_favorites(*model, favorites_, kind);
    }
}

} // namespace slidal
