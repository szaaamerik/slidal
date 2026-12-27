#include "artist_credits_controller.h"

#include "controllers/song_rows.h"
#include "controllers/ui_error.h"

#include <algorithm>

namespace slidal
{

namespace
{

constexpr int k_page_size = 50;
constexpr std::size_t k_analysis_batch_size = 20;
constexpr std::string_view k_data_path_prefix = "pages/data/";

bool is_data_path(std::string_view path)
{
    return path.starts_with(k_data_path_prefix) &&
           path.substr(k_data_path_prefix.size()).find_first_not_of("0123456789abcdefABCDEF-") ==
               std::string_view::npos;
}

} // namespace

ArtistCreditsController::ArtistCreditsController(tidal::TidalClient &client,
                                                 tidal::FavoritesService &favorites,
                                                 CoverLoader &covers,
                                                 slint::ComponentHandle<AppWindow> window)
    : client_(client), favorites_(favorites), covers_(covers), window_(std::move(window))
{
}

void ArtistCreditsController::open(std::string_view artist_id, std::string_view artist_name)
{
    window_->global<Navigation>().set_page(NavPage::ArtistCredits);
    active_ = true;

    auto &view = window_->global<ArtistCreditsView>();
    const bool cached = songs_ && std::string_view(view.get_artist_id()) == artist_id &&
                        (view.get_loaded_count() > 0 || view.get_loading());
    if (cached) {
        load_next_analysis();
        if (!fetching_ && !view.get_incomplete() && view.get_loading_more())
            load_next_page();
        return;
    }

    clear();
    active_ = true;
    view.set_artist_id(slint::SharedString{artist_id});
    view.set_artist_name(slint::SharedString{artist_name});
    load_first_page();
}

void ArtistCreditsController::pause()
{
    active_ = false;
}

void ArtistCreditsController::clear()
{
    ++generation_;
    active_ = false;
    fetching_ = false;
    songs_.reset();
    categories_.reset();
    role_ids_.clear();
    analysis_rows_.clear();
    analysing_ = false;
    data_path_.clear();
    next_offset_ = 0;
    total_ = 0;

    auto &view = window_->global<ArtistCreditsView>();
    view.set_artist_id({});
    view.set_artist_name({});
    view.set_tracks({});
    view.set_roles({});
    view.set_role_index(0);
    view.set_loaded_count(0);
    view.set_loading(false);
    view.set_loading_more(false);
    view.set_error({});
    view.set_incomplete(false);
}

void ArtistCreditsController::retry()
{
    if (fetching_)
        return;

    auto &view = window_->global<ArtistCreditsView>();
    view.set_error({});
    view.set_incomplete(false);
    if (view.get_loaded_count() == 0 || data_path_.empty()) {
        load_first_page();
        return;
    }
    view.set_loading_more(true);
    load_next_page();
}

void ArtistCreditsController::select_role(int index)
{
    window_->global<ArtistCreditsView>().set_role_index(index);
    publish_tracks();
}

void ArtistCreditsController::load_first_page()
{
    auto &view = window_->global<ArtistCreditsView>();
    view.set_loading(true);
    songs_ = std::make_shared<slint::VectorModel<Song>>();
    categories_ = std::make_shared<CategoryMap>();
    fetching_ = true;

    tidal::Params params = client_.desktop_params();
    params.emplace_back("artistId", std::string_view(view.get_artist_id()));
    params.emplace_back("countryCode", client_.country_code());

    client_.get_json<tidal::ContributorPage>(
        tidal::routes::contributor_page(), std::move(params), tidal::parse_contributor_page,
        [this, generation = generation_](tidal::ContributorPage page) {
            if (generation != generation_)
                return;
            fetching_ = false;

            auto &view = window_->global<ArtistCreditsView>();
            if (!page.artist_name.empty())
                view.set_artist_name(slint::SharedString{page.artist_name});

            std::vector<slint::SharedString> names{window_->global<UiMessages>().invoke_all_roles()};
            role_ids_.clear();
            for (const auto &category : page.categories) {
                role_ids_.push_back(category.id);
                names.emplace_back(category.name);
            }
            view.set_roles(std::make_shared<slint::VectorModel<slint::SharedString>>(std::move(names)));

            const auto path = std::string_view{page.data_path}.substr(0, page.data_path.find('?'));
            data_path_ = is_data_path(path) ? std::string{path} : std::string{};
            total_ = page.first.total;
            next_offset_ = page.first.offset + page.first.received;
            view.set_loading(false);

            const bool more = page.first.received > 0 && next_offset_ < total_;
            view.set_loading_more(more && !data_path_.empty());
            view.set_incomplete(more && data_path_.empty());
            append(std::move(page.first.tracks));
            publish_tracks();

            if (view.get_loading_more() && active_)
                load_next_page();
        },
        [this, generation = generation_](const tidal::Error &error) {
            if (generation != generation_)
                return;
            fetching_ = false;
            auto &view = window_->global<ArtistCreditsView>();
            view.set_loading(false);
            view.set_error(ui_error(window_, error.message,
                                    window_->global<UiMessages>().invoke_could_not_load_credits()));
        });
}

void ArtistCreditsController::load_next_page()
{
    if (data_path_.empty())
        return;
    fetching_ = true;

    tidal::Params params = client_.desktop_params();
    params.emplace_back("artistId", std::string_view(window_->global<ArtistCreditsView>().get_artist_id()));
    params.emplace_back("countryCode", client_.country_code());
    params.emplace_back("offset", std::to_string(next_offset_));
    params.emplace_back("limit", std::to_string(k_page_size));

    client_.get_json<tidal::ContributionPage>(
        tidal::routes::page_data(data_path_), std::move(params), tidal::parse_contribution_page,
        [this, generation = generation_](tidal::ContributionPage page) {
            if (generation != generation_)
                return;
            fetching_ = false;
            next_offset_ += page.received;

            auto &view = window_->global<ArtistCreditsView>();
            const bool more = page.received > 0 && next_offset_ < total_;
            append(std::move(page.tracks));
            view.set_loading_more(more);
            if (more && active_)
                load_next_page();
        },
        [this, generation = generation_](const tidal::Error &) {
            if (generation != generation_)
                return;
            fetching_ = false;
            auto &view = window_->global<ArtistCreditsView>();
            view.set_loading_more(false);
            view.set_incomplete(true);
        });
}

void ArtistCreditsController::append(std::vector<tidal::ContributionTrack> tracks)
{
    const std::size_t first_row = songs_->row_count();
    for (auto &entry : tracks) {
        const auto kind = entry.track.is_video ? tidal::fav_kind::video : tidal::fav_kind::track;
        Song song = to_song(entry.track, favorites_.is_favorite(kind, std::to_string(entry.track.id)));
        song.credit = slint::SharedString{entry.roles};
        (*categories_)[entry.track.id] = std::move(entry.categories);
        if (!entry.track.is_video)
            analysis_rows_.push_back(songs_->row_count());
        songs_->push_back(song);
    }
    attach_song_covers(covers_, songs_, first_row);
    window_->global<ArtistCreditsView>().set_loaded_count(static_cast<int>(songs_->row_count()));
    load_next_analysis();
}

void ArtistCreditsController::load_next_analysis()
{
    if (!active_ || analysing_ || analysis_rows_.empty() ||
        !window_->global<SettingsView>().get_show_track_analysis())
        return;
    analysing_ = true;

    const auto count = std::min(k_analysis_batch_size, analysis_rows_.size());
    std::vector<std::size_t> rows(analysis_rows_.begin(), analysis_rows_.begin() + count);
    analysis_rows_.erase(analysis_rows_.begin(), analysis_rows_.begin() + count);

    tidal::Params params{{"countryCode", std::string{client_.country_code()}}};
    for (const auto row : rows)
        params.emplace_back("filter[id]", std::to_string(songs_->row_data(row)->track.id));

    client_.get_json<tidal::PlaylistItemsPage>(
        tidal::routes::tracks(), std::move(params), tidal::parse_playlist_items,
        [this, generation = generation_, rows](tidal::PlaylistItemsPage page) {
            if (generation != generation_)
                return;
            analysing_ = false;
            for (const auto row : rows) {
                auto song = *songs_->row_data(row);
                const auto match = std::ranges::find(page.tracks, song.track.id, &tidal::Track::id);
                if (match == page.tracks.end())
                    continue;
                song.track.bpm = match->bpm;
                set_musical_key(song.track, *match);
                songs_->set_row_data(row, song);
            }
            load_next_analysis();
        },
        [this, generation = generation_, rows](const tidal::Error &) {
            if (generation != generation_)
                return;
            analysing_ = false;
            analysis_rows_.insert(analysis_rows_.begin(), rows.begin(), rows.end());
        });
}

void ArtistCreditsController::publish_tracks()
{
    if (!songs_)
        return;

    auto &view = window_->global<ArtistCreditsView>();
    const int index = view.get_role_index();
    if (index <= 0 || static_cast<std::size_t>(index) > role_ids_.size()) {
        view.set_tracks(songs_);
        return;
    }

    view.set_tracks(std::make_shared<slint::FilterModel<Song>>(
        songs_, [categories = categories_, role = role_ids_[index - 1]](const Song &song) {
            const auto found = categories->find(song.track.id);
            return found != categories->end() && std::ranges::find(found->second, role) != found->second.end();
        }));
}

void ArtistCreditsController::set_track_favorite(int track_id, bool favorite, bool is_video)
{
    if (songs_)
        apply_track_favorite(*songs_, track_id, favorite, is_video);
}

void ArtistCreditsController::refresh_favorites(tidal::fav_kind kind)
{
    if (songs_)
        seed_track_favorites(*songs_, favorites_, kind);
}

} // namespace slidal
