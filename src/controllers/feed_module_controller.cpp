#include "feed_module_controller.h"

#include "controllers/card_rows.h"
#include "controllers/song_rows.h"
#include "controllers/ui_error.h"
#include "core/tidal/routes.h"

namespace slidal
{

FeedModuleController::FeedModuleController(tidal::TidalClient &client, tidal::FavoritesService &favorites,
                                           CoverLoader &covers, slint::ComponentHandle<AppWindow> window)
    : client_(client), favorites_(favorites), covers_(covers), window_(std::move(window))
{
    window_->global<FeedModuleView>().on_retry([this] {
        const auto &view = window_->global<FeedModuleView>();
        if (!id_.empty() && !view.get_loading() && !view.get_error().empty())
            fetch_page();
    });
}

void FeedModuleController::open(std::string id, std::string_view title,
                                ModuleLayout layout, std::string seed)
{
    auto &view = window_->global<FeedModuleView>();
    window_->global<Navigation>().set_page(NavPage::FeedModule);
    if (id_ == id && seed_ == seed)
        return;

    ++generation_;
    id_ = std::move(id);
    seed_ = std::move(seed);
    cursor_.clear();

    cards_ = std::make_shared<slint::VectorModel<MediaCardRef>>();
    rows_ = std::make_shared<slint::VectorModel<HomeRowRef>>();
    songs_ = std::make_shared<slint::VectorModel<Song>>();
    view.set_cards(cards_);
    view.set_rows(rows_);
    view.set_songs(songs_);
    view.set_module_id(slint::SharedString{id_});
    view.set_title(slint::SharedString{title});
    view.set_layout(layout);
    fetch_page();
}

void FeedModuleController::clear()
{
    ++generation_;
    id_.clear();
    seed_.clear();
    cursor_.clear();
    cards_.reset();
    rows_.reset();
    songs_.reset();
    auto &view = window_->global<FeedModuleView>();
    view.set_cards({});
    view.set_rows({});
    view.set_songs({});
    view.set_module_id({});
    view.set_title({});
    view.set_loading(false);
    view.set_error({});
}

void FeedModuleController::fetch_page()
{
    auto &view = window_->global<FeedModuleView>();
    view.set_loading(true);
    view.set_error({});

    tidal::Params params = client_.desktop_params();
    params.emplace_back("include", "items.coverArt,items.profileArt,items.thumbnailArt,items.artists,items.albums.coverArt");
    params.emplace_back("refreshSeed", seed_);
    if (!cursor_.empty())
        params.emplace_back("page[cursor]", cursor_);

    const auto generation = generation_;
    client_.get_json<tidal::DynamicItemsPage>(
        tidal::routes::dynamic_module_items(id_), std::move(params), tidal::parse_dynamic_items_page,
        [this, generation](tidal::DynamicItemsPage page) {
            if (generation != generation_)
                return;

            append_items(page.items, generation);
            if (!page.next_cursor.empty() && page.next_cursor != cursor_) {
                cursor_ = std::move(page.next_cursor);
                fetch_page();
            } else {
                window_->global<FeedModuleView>().set_loading(false);
            }
        },
        [this, generation](tidal::Error error) {
            if (generation != generation_)
                return;

            auto &view = window_->global<FeedModuleView>();
            view.set_loading(false);
            view.set_error(ui_error(window_, error.message,
                window_->global<UiMessages>().invoke_could_not_load_collection()));
        });
}

void FeedModuleController::append_items(const std::vector<tidal::DynamicItem> &items,
                                        std::uint64_t generation)
{
    const bool list_layout = window_->global<FeedModuleView>().get_layout() == ModuleLayout::List;
    for (const auto &item : items) {
        HomeRowRef row;
        const auto row_index = rows_->row_count();
        if (item.is_track) {
            const auto &track = item.track;
            row.kind = MediaKind::Track;
            row.id = slint::SharedString{std::to_string(track.id)};
            row.title = slint::SharedString{track.title};
            row.track_index = static_cast<int>(songs_->row_count());
            row.song = to_song(track, favorites_.is_favorite(tidal::fav_kind::track, row.id));
            songs_->push_back(row.song);
        } else {
            row.card = to_card_ref(item.card);
            row.kind = row.card.kind;
            row.id = row.card.id;
            row.title = row.card.title;
            row.subtitle = row.card.subtitle;
            row.is_explicit = row.card.is_explicit;
            row.duration = item.card.duration;
            cards_->push_back(row.card);
        }
        rows_->push_back(row);
        if (list_layout)
            load_row_playlist_duration(client_, rows_, row_index, [this, generation] {
                return generation == generation_;
            });
        const auto &artwork = item.is_track ? item.track.cover : item.card.cover;
        const auto url = tidal::cover_url(artwork, k_card_cover_size);
        if (!url.empty()) {
            const auto card_index = item.is_track ? 0 : cards_->row_count() - 1;
            covers_.when_ready(url, [this, generation, row_index, card_index](slint::Image image) {
                if (generation != generation_)
                    return;

                auto entry = rows_->row_data(row_index).value();
                entry.cover = image;
                if (entry.kind == MediaKind::Track) {
                    const auto track_index = static_cast<std::size_t>(entry.track_index);
                    auto song = songs_->row_data(track_index).value();
                    song.cover = image;
                    songs_->set_row_data(track_index, song);
                    entry.song = std::move(song);
                } else {
                    entry.card.cover = std::move(image);
                    cards_->set_row_data(card_index, entry.card);
                }
                rows_->set_row_data(row_index, entry);
            });
        }
    }
}

void FeedModuleController::set_track_favorite(int id, bool favorite, bool video)
{
    if (!songs_)
        return;

    for (std::size_t index = 0; index < songs_->row_count(); ++index) {
        auto song = songs_->row_data(index).value();
        if (song.track.id == id && song.track.is_video == video) {
            song.is_favorite = favorite;
            songs_->set_row_data(index, song);
        }
    }
}

}
