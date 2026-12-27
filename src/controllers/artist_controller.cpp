#include "artist_controller.h"

#include "controllers/ui_error.h"

#include "controllers/card_rows.h"
#include "controllers/song_rows.h"
#include "core/tidal/routes.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <utility>

namespace slidal
{

namespace
{

constexpr int k_artist_cover_size = 480;
constexpr std::size_t k_shelf_cap = 25;
constexpr int k_discography_section_cap = 3;
constexpr std::size_t k_biography_limit = 1024;

std::string shortened_biography(std::string_view text, bool &expandable)
{
    expandable = text.size() > k_biography_limit;
    if (!expandable)
        return std::string{text};

    std::size_t cut = k_biography_limit;
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80)
        --cut;

    std::string preview{text.substr(0, cut)};
    while (!preview.empty() &&
           (preview.back() == ' ' || preview.back() == '\n' || preview.back() == '\r'))
        preview.pop_back();
    return preview + "...";
}

} // namespace

ArtistController::ArtistController(tidal::TidalClient &client, tidal::FavoritesService &favorites,
                                   CoverLoader &covers, slint::ComponentHandle<AppWindow> window)
    : client_(client), favorites_(favorites), covers_(covers), window_(std::move(window))
{
}

void ArtistController::open(std::string_view artist_id)
{
    const std::uint64_t generation = ++generation_;
    auto &view = window_->global<ArtistView>();
    window_->global<Navigation>().set_page(NavPage::Artist);

    view.invoke_clear();
    view.set_artist_id(slint::SharedString{artist_id});
    view.set_loading(true);
    view.set_is_following(
        favorites_.is_favorite(tidal::fav_kind::artist, std::string{artist_id}));
    view.set_is_blocked(
        favorites_.is_favorite(tidal::fav_kind::blocked_artist, std::string{artist_id}));
    view.set_share_url(slint::SharedString{"https://listen.tidal.com/artist/" +
                                           std::string{artist_id}});

    tidal::Params params = {
        {"include", "biography,profileArt"},
    };

    client_.get_json<std::string>(
        tidal::routes::artist_radio(std::string{artist_id}), {}, tidal::parse_radio_playlist_id,
        [this, generation](std::string mix_id) {
            if (generation != generation_)
                return;
            window_->global<ArtistView>().set_has_radio(!mix_id.empty());
        },
        [this, generation](tidal::Error) {
            if (generation != generation_)
                return;
            window_->global<ArtistView>().set_has_radio(false);
        });

    client_.get_json<tidal::ArtistDetail>(
        tidal::routes::artist(artist_id), std::move(params), tidal::parse_artist_detail,
        [this, generation](tidal::ArtistDetail detail) {
            if (generation != generation_)
                return;
            apply_detail(std::move(detail), generation);
        },
        [this, generation](tidal::Error error) {
            if (generation != generation_)
                return;
            auto &view = window_->global<ArtistView>();
            view.set_loading(false);
            view.set_error(ui_error(window_, error.message,
                         window_->global<UiMessages>().invoke_could_not_load_artist()));
        });
}

void ArtistController::clear()
{
    ++generation_;
    ++top_tracks_generation_;
    auto &view = window_->global<ArtistView>();
    view.invoke_clear();
    view.set_loading(false);
    view.set_error(slint::SharedString{});
    view.set_artist_id(slint::SharedString{});
    view.set_share_url(slint::SharedString{});
}

void ArtistController::apply_detail(tidal::ArtistDetail detail, std::uint64_t generation)
{
    auto &view = window_->global<ArtistView>();

    view.set_name(slint::SharedString{detail.artist.name});
    view.set_fan_count(detail.artist.number_of_followers);

    bool biography_expandable = false;
    const std::string preview = shortened_biography(detail.biography_preview, biography_expandable);
    if (auto styled = slint::StyledText::from_markdown(detail.biography))
        view.set_biography(std::move(*styled));
    else
        view.set_biography(slint::StyledText::from_plain_text(detail.biography));
    view.set_biography_short(slint::SharedString{preview});
    view.set_biography_expandable(biography_expandable);

    const std::string url = tidal::cover_url(detail.artist.cover, k_artist_cover_size);
    view.set_portrait(covers_.get(url));
    if (!url.empty() && covers_.get(url).size().width == 0) {
        covers_.when_ready(url,
                           [this, generation](slint::Image image) {
                               if (generation == generation_)
                                   window_->global<ArtistView>().set_portrait(std::move(image));
                           });
    }

    view.set_loading(false);
    view.set_error(slint::SharedString{});

    const std::string artist_id = detail.artist.id;
    load_top_tracks(artist_id, generation);
    load_discography(artist_id, generation);
}

void ArtistController::open_top_tracks(std::string_view artist_id)
{
    const std::uint64_t generation = ++top_tracks_generation_;
    auto &view = window_->global<ArtistTopTracksView>();
    window_->global<Navigation>().set_page(NavPage::ArtistTopTracks);

    view.invoke_clear();
    view.set_artist_id(slint::SharedString{artist_id});
    view.set_artist_name(window_->global<ArtistView>().get_name());
    view.set_loading(true);
    auto model = std::make_shared<slint::VectorModel<Song>>(std::vector<Song>{});
    view.set_songs(model);

    fetch_top_tracks_page(std::string{artist_id}, generation, {}, model,
                          std::make_shared<std::vector<Song>>());
}

void ArtistController::fetch_top_tracks_page(const std::string &artist_id,
                                             std::uint64_t generation, std::string cursor,
                                             std::shared_ptr<slint::VectorModel<Song>> model,
                                             std::shared_ptr<std::vector<Song>> accumulated)
{
    tidal::Params params = {
        {"collapseBy", "FINGERPRINT"},
        {"include", "tracks,tracks.artists,tracks.albums,tracks.albums.coverArt"},
    };
    if (!cursor.empty())
        params.emplace_back("page[cursor]", std::move(cursor));

    client_.get_json<tidal::PlaylistItemsPage>(
        tidal::routes::artist_tracks(artist_id), std::move(params), tidal::parse_playlist_items,
        [this, artist_id, generation, model, accumulated](tidal::PlaylistItemsPage page) {
            if (generation != top_tracks_generation_)
                return;

            const std::size_t first_row = model->row_count();
            for (const auto &track : page.tracks) {
                Song song = to_song(track, favorites_.is_favorite(tidal::fav_kind::track,
                                                                  std::to_string(track.id)));
                model->push_back(song);
                accumulated->push_back(std::move(song));
            }
            attach_song_covers(covers_, model, first_row);

            auto &view = window_->global<ArtistTopTracksView>();
            view.set_loading(false);

            if (!page.tracks.empty() && !page.next_cursor.empty())
                fetch_top_tracks_page(artist_id, generation, std::move(page.next_cursor), model,
                                      accumulated);
        },
        [this, generation, accumulated](tidal::Error error) {
            if (generation != top_tracks_generation_)
                return;

            auto &view = window_->global<ArtistTopTracksView>();
            view.set_loading(false);
            if (!accumulated->empty())
                return;

            view.set_error(ui_error(window_, error.message,
                         window_->global<UiMessages>().invoke_could_not_load_top_tracks()));
        });
}

void ArtistController::load_top_tracks(const std::string &artist_id, std::uint64_t generation)
{
    tidal::Params params = {
        {"collapseBy", "FINGERPRINT"},
        {"include", "tracks,tracks.artists,tracks.albums,tracks.albums.coverArt"},
    };

    client_.get_json<tidal::PlaylistItemsPage>(
        tidal::routes::artist_tracks(artist_id), std::move(params), tidal::parse_playlist_items,
        [this, generation](tidal::PlaylistItemsPage page) {
            if (generation != generation_)
                return;

            if (page.tracks.size() > top_tracks_preview_limit)
                page.tracks.resize(top_tracks_preview_limit);

            window_->global<ArtistView>().set_top_tracks(build_songs(std::move(page.tracks)));
        },
        [this, generation](tidal::Error) {
            if (generation != generation_)
                return;
        });
}

void ArtistController::load_discography(const std::string &artist_id, std::uint64_t generation)
{
    auto load = std::make_shared<DiscographyLoad>();
    load->generation = generation;

    tidal::Params params = client_.desktop_params();
    params.emplace_back("filter[pageType]", "ARTIST");
    params.emplace_back("filter[subject]", "artists:" + artist_id);
    params.emplace_back("include", "modules");

    client_.get_json<tidal::DynamicPage>(
        tidal::routes::dynamic_pages(), std::move(params), tidal::parse_dynamic_page,
        [this, load](tidal::DynamicPage page) {
            if (load->generation != generation_)
                return;
            walk_discography_sections(page.id, load, {}, 0);
        },
        [this, load](tidal::Error) {
            if (load->generation != generation_)
                return;
            settle_discography(load);
        });
}

void ArtistController::walk_discography_sections(const std::string &page_id,
                                                 std::shared_ptr<DiscographyLoad> load,
                                                 std::string cursor, int section)
{
    tidal::Params params = client_.desktop_params();
    params.emplace_back("include",
                        "modules.items,modules.items.coverArt,modules.items.thumbnailArt,"
                        "modules.items.profileArt,modules.items.artists");
    if (!cursor.empty())
        params.emplace_back("page[cursor]", std::move(cursor));

    client_.get_json<tidal::DynamicModulesPage>(
        tidal::routes::dynamic_page_modules(page_id), std::move(params),
        tidal::parse_dynamic_modules_page,
        [this, page_id, load, section](tidal::DynamicModulesPage page) {
            if (load->generation != generation_)
                return;

            for (auto &module : page.modules) {
                if (module.items.empty())
                    continue;
                const tidal::MediaCardKind kind = module.items.front().is_track
                                                      ? tidal::MediaCardKind::track
                                                      : module.items.front().card.kind;
                if (kind == tidal::MediaCardKind::track)
                    continue;

                DiscographyShelf shelf;
                shelf.id = module.id;
                shelf.title = module.title;
                shelf.next_cursor = module.items_next_cursor;
                shelf.cards.reserve(module.items.size());
                for (auto &item : module.items)
                    shelf.cards.push_back(std::move(item.card));
                load->shelves.push_back(std::move(shelf));
            }

            if (section + 1 < k_discography_section_cap && !page.next_cursor.empty()) {
                walk_discography_sections(page_id, load, std::move(page.next_cursor), section + 1);
                return;
            }
            settle_discography(load);
        },
        [this, load](tidal::Error) {
            if (load->generation != generation_)
                return;
            settle_discography(load);
        });
}

void ArtistController::settle_discography(const std::shared_ptr<DiscographyLoad> &load)
{
    if (load->settled)
        return;
    load->settled = true;

    for (std::size_t index = 0; index < load->shelves.size(); ++index) {
        DiscographyShelf &shelf = load->shelves[index];
        if (shelf.next_cursor.empty() || shelf.cards.size() >= k_shelf_cap)
            continue;
        fetch_more_shelf_items(load, index, std::move(shelf.next_cursor));
    }

    if (load->pending == 0)
        publish_shelves(*load);
}

void ArtistController::fetch_more_shelf_items(const std::shared_ptr<DiscographyLoad> &load,
                                              std::size_t index, std::string cursor)
{
    if (index >= load->shelves.size())
        return;

    tidal::Params params = client_.desktop_params();
    params.emplace_back("include", "items.coverArt,items.thumbnailArt,items.profileArt,items.artists");
    params.emplace_back("page[cursor]", std::move(cursor));

    ++load->pending;
    client_.get_json<tidal::DynamicItemsPage>(
        tidal::routes::dynamic_module_items(load->shelves[index].id), std::move(params),
        tidal::parse_dynamic_items_page,
        [this, load, index](tidal::DynamicItemsPage page) {
            if (load->generation != generation_)
                return;

            DiscographyShelf &shelf = load->shelves[index];
            for (auto &item : page.items) {
                if (item.is_track || shelf.cards.size() >= k_shelf_cap)
                    continue;
                shelf.cards.push_back(std::move(item.card));
            }

            if (!page.next_cursor.empty() && shelf.cards.size() < k_shelf_cap) {
                fetch_more_shelf_items(load, index, std::move(page.next_cursor));
                return;
            }
            finish_shelf_page(load);
        },
        [this, load](tidal::Error) {
            if (load->generation != generation_)
                return;
            finish_shelf_page(load);
        });
}

void ArtistController::finish_shelf_page(const std::shared_ptr<DiscographyLoad> &load)
{
    if (load->pending > 0)
        --load->pending;
    if (load->pending == 0)
        publish_shelves(*load);
}

void ArtistController::publish_shelves(const DiscographyLoad &load)
{
    std::vector<DiscographyShelfRef> rows;
    rows.reserve(load.shelves.size());
    for (const auto &shelf : load.shelves) {
        DiscographyShelfRef row;
        row.title = slint::SharedString{shelf.title};
        row.items = build_cards(shelf.cards, load.generation);
        rows.push_back(std::move(row));
    }

    window_->global<ArtistView>().set_discography(
        std::make_shared<slint::VectorModel<DiscographyShelfRef>>(std::move(rows)));
}

std::shared_ptr<slint::VectorModel<MediaCardRef>>
ArtistController::build_cards(std::span<const tidal::MediaCard> cards, std::uint64_t generation)
{
    return build_card_model(covers_, cards.first(std::min(cards.size(), k_shelf_cap)),
                            [this, generation] { return generation == generation_; });
}

std::shared_ptr<slint::VectorModel<Song>>
ArtistController::build_songs(std::vector<tidal::Track> tracks)
{
    std::vector<Song> songs;
    songs.reserve(tracks.size());
    for (const auto &track : tracks)
        songs.push_back(to_song(track, favorites_.is_favorite(tidal::fav_kind::track,
                                                              std::to_string(track.id))));

    auto model = std::make_shared<slint::VectorModel<Song>>(std::move(songs));
    attach_song_covers(covers_, model, 0);
    return model;
}

void ArtistController::set_track_favorite(int track_id, bool favorite)
{
    if (auto model = song_vector_model(window_->global<ArtistView>().get_top_tracks()))
        apply_track_favorite(*model, track_id, favorite);
    if (auto model = song_vector_model(window_->global<ArtistTopTracksView>().get_songs()))
        apply_track_favorite(*model, track_id, favorite);
}

void ArtistController::set_following(const std::string &artist_id, bool following)
{
    auto &view = window_->global<ArtistView>();
    if (std::string{view.get_artist_id()} == artist_id)
        view.set_is_following(following);
}

void ArtistController::set_blocked(const std::string &artist_id, bool blocked)
{
    auto &view = window_->global<ArtistView>();
    if (std::string_view(view.get_artist_id()) == artist_id)
        view.set_is_blocked(blocked);
}

void ArtistController::refresh_favorites(tidal::fav_kind kind)
{
    auto &view = window_->global<ArtistView>();
    if (kind == tidal::fav_kind::blocked_artist) {
        const auto artist_id = view.get_artist_id();
        if (!artist_id.empty())
            view.set_is_blocked(favorites_.is_favorite(kind, artist_id));
        return;
    }
    if (kind == tidal::fav_kind::artist) {
        const auto artist_id = view.get_artist_id();
        if (!artist_id.empty())
            view.set_is_following(favorites_.is_favorite(kind, artist_id));
        return;
    }
    if (auto model = song_vector_model(view.get_top_tracks()))
        seed_track_favorites(*model, favorites_, kind);
    if (auto model = song_vector_model(window_->global<ArtistTopTracksView>().get_songs()))
        seed_track_favorites(*model, favorites_, kind);
}

} // namespace slidal
