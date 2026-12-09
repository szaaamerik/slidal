#include "search_controller.h"

#include "controllers/ui_error.h"

#include "controllers/card_rows.h"
#include "controllers/song_rows.h"
#include "core/tidal/routes.h"

#include <algorithm>
#include <cctype>
#include <memory>
#include <utility>

namespace slidal
{

namespace
{

constexpr std::size_t k_hit_cap = 6;
constexpr std::size_t k_query_cap = 5;

std::string trimmed(std::string_view text)
{
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin])))
        ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])))
        --end;
    return std::string{text.substr(begin, end - begin)};
}

std::shared_ptr<slint::VectorModel<slint::SharedString>>
query_model(const std::vector<std::string> &queries)
{
    std::vector<slint::SharedString> rows;
    rows.reserve(queries.size());
    for (const auto &query : queries)
        rows.emplace_back(query);
    return std::make_shared<slint::VectorModel<slint::SharedString>>(std::move(rows));
}

} // namespace

SearchController::SearchController(tidal::TidalClient &client, tidal::FavoritesService &favorites,
                                   CoverLoader &covers, RecentSearchStore &recents,
                                   slint::ComponentHandle<AppWindow> window)
    : client_(client), favorites_(favorites), covers_(covers), recents_store_(recents),
      window_(std::move(window))
{
}

void SearchController::request(std::string_view query)
{
    const std::string text = trimmed(query);
    auto &view = window_->global<SearchView>();
    if (std::string_view(view.get_query()) != query)
        return;

    if (text.empty()) {
        clear();
        return;
    }

    view.set_results_query(slint::SharedString{query});
    const std::uint64_t generation = ++suggestion_generation_;
    view.set_loading(true);
    view.set_error(slint::SharedString{});

    tidal::Params params = {
        {"filter[query]", text},
        {"collapseBy", "query"},
        {"include",
         "directHits,directHits.coverArt,directHits.profileArt,directHits.artists,"
         "directHits.albums,directHits.albums.coverArt,directHits.videos,"
         "directHits.videos.thumbnailArt,history"},
    };

    client_.get_json<tidal::SearchSuggestions>(
        tidal::routes::search_suggestions(), std::move(params), tidal::parse_search_suggestions,
        [this, generation](tidal::SearchSuggestions result) {
            if (generation != suggestion_generation_)
                return;
            apply(std::move(result));
        },
        [this, generation](tidal::Error error) {
            if (generation != suggestion_generation_)
                return;
            auto &view = window_->global<SearchView>();
            view.set_loading(false);
            view.set_error(ui_error(window_, error.message,
                         window_->global<UiMessages>().invoke_search_unavailable()));
        });
}

void SearchController::open_results(std::string_view query)
{
    const std::string text = trimmed(query);
    const std::uint64_t generation = ++results_generation_;

    clear();
    auto &view = window_->global<SearchResultsView>();
    window_->global<Navigation>().set_page(NavPage::Search);

    view.invoke_clear();
    view.set_query(slint::SharedString{text});

    if (text.empty())
        return;

    recents_store_.record_term(text);
    view.set_loading(true);

    // searchResults rejects include counts over 10; the page needs more, hence the split.
    tidal::Params main_params = {
        {"filter[query]", text},
        {"include",
         "topHits,topHits.coverArt,topHits.profileArt,"
         "tracks,tracks.artists,tracks.albums,tracks.albums.coverArt,"
         "albums,albums.coverArt,albums.artists"},
    };

    client_.get_json<tidal::SearchResults>(
        tidal::routes::search_results(), std::move(main_params), tidal::parse_search_results,
        [this, generation](tidal::SearchResults result) {
            if (generation != results_generation_)
                return;
            apply_main(std::move(result), generation);
        },
        [this, generation](tidal::Error error) {
            if (generation != results_generation_)
                return;
            auto &view = window_->global<SearchResultsView>();
            view.set_loading(false);
            view.set_error(ui_error(window_, error.message,
                         window_->global<UiMessages>().invoke_search_unavailable()));
        });

    tidal::Params shelf_params = {
        {"filter[query]", text},
        {"include",
         "artists,artists.profileArt,playlists,playlists.coverArt,videos,videos.thumbnailArt"},
    };

    client_.get_json<tidal::SearchResults>(
        tidal::routes::search_results(), std::move(shelf_params), tidal::parse_search_results,
        [this, generation](tidal::SearchResults result) {
            if (generation != results_generation_)
                return;
            apply_shelves(std::move(result));
        },
        [](tidal::Error) {});
}

std::optional<tidal::Track> SearchController::hit_track(std::string_view id) const
{
    for (const auto &track : hit_tracks_)
        if (std::to_string(track.id) == id)
            return track;
    return std::nullopt;
}

void SearchController::clear()
{
    ++suggestion_generation_;
    hit_tracks_.clear();
    hit_cards_.clear();
    auto &view = window_->global<SearchView>();
    view.invoke_clear();
}

void SearchController::show_recents()
{
    auto &view = window_->global<SearchView>();
    view.set_query(slint::SharedString{});
    view.set_suggestions(std::make_shared<slint::VectorModel<slint::SharedString>>());
    view.set_hits(std::make_shared<slint::VectorModel<MediaCardRef>>());
    view.set_history(std::make_shared<slint::VectorModel<SearchHistoryRef>>());
    view.set_active_index(-1);
    view.set_loading(false);
    view.set_error(slint::SharedString{});

    const auto &entries = recents_store_.all();
    std::vector<RecentSearchRef> rows;
    rows.reserve(entries.size());
    for (const auto &entry : entries) {
        RecentSearchRef row;
        row.key = slint::SharedString{entry.key};
        row.query = slint::SharedString{entry.query};
        row.id = slint::SharedString{entry.id};
        row.title = slint::SharedString{entry.title};
        row.subtitle = slint::SharedString{entry.subtitle};
        row.kind = entry.id.empty() ? MediaKind::None : to_media_kind(entry.kind);
        row.is_explicit = entry.is_explicit;
        rows.push_back(std::move(row));
    }

    auto model = std::make_shared<slint::VectorModel<RecentSearchRef>>(std::move(rows));
    for (std::size_t index = 0; index < entries.size(); ++index) {
        const std::string &url = entries[index].cover_url;
        if (url.empty())
            continue;

        if (const slint::Image cached = covers_.get(url); cached.size().width > 0) {
            RecentSearchRef row = model->row_data(index).value();
            row.cover = cached;
            model->set_row_data(index, row);
            continue;
        }

        covers_.when_ready(url,
                           [model, index](slint::Image image) {
                               RecentSearchRef row = model->row_data(index).value();
                               row.cover = std::move(image);
                               model->set_row_data(index, row);
                           });
    }

    view.set_recents(std::move(model));
}

void SearchController::remove_recent(std::string_view key)
{
    recents_store_.remove(key);
    show_recents();
}

void SearchController::clear_recents()
{
    recents_store_.clear();
    show_recents();
}

void SearchController::save_hit(std::string_view id)
{
    const auto match = std::find_if(hit_cards_.begin(), hit_cards_.end(),
                                    [&](const tidal::MediaCard &card) { return std::string_view{card.id} == id; });
    if (match != hit_cards_.end())
        recents_store_.record_item(*match);
}

void SearchController::remove_history(std::string_view id, std::string_view query)
{
    delete_entry(std::string{id}, std::string{query});
}

void SearchController::delete_entry(const std::string &id, const std::string &query)
{
    const std::uint64_t generation = ++delete_generation_;
    client_.mutate_json<bool>(
        tidal::http_method::del, tidal::routes::search_history_entry(id), {}, std::string{},
        [](simdjson::dom::element) { return std::optional<bool>{true}; },
        [this, id, generation](bool) {
            if (generation != delete_generation_)
                return;
            after_delete(id);
        },
        [this, id, query, generation](tidal::Error) {
            if (generation != delete_generation_)
                return;
            // Entry ids expire within minutes; re-list the query to mint a fresh one.
            client_.get_json<tidal::SearchSuggestions>(
                tidal::routes::search_suggestions(),
                tidal::Params{{"filter[query]", query},
                              {"collapseBy", "query"},
                              {"include", "history"}},
                tidal::parse_search_suggestions,
                [this, id, query, generation](tidal::SearchSuggestions result) {
                    if (generation != delete_generation_)
                        return;
                    const auto match = std::find_if(result.history.begin(), result.history.end(),
                                                    [&](const tidal::SearchHistoryEntry &entry) { return entry.query == query; });
                    if (match == result.history.end() || match->id == id)
                        return;
                    delete_entry(match->id, query);
                },
                [](tidal::Error) {});
        });
}

void SearchController::after_delete(const std::string &id)
{
    auto &view = window_->global<SearchView>();
    auto model = view.get_history();
    const auto key = std::string_view{id};
    std::vector<SearchHistoryRef> rows;
    for (std::size_t index = 0; index < model->row_count(); ++index) {
        const SearchHistoryRef row = model->row_data(index).value();
        if (std::string_view(row.id) != key)
            rows.push_back(row);
    }
    view.set_history(
        std::make_shared<slint::VectorModel<SearchHistoryRef>>(std::move(rows)));
}

void SearchController::apply(tidal::SearchSuggestions suggestions)
{
    auto &view = window_->global<SearchView>();

    if (suggestions.queries.size() > k_query_cap)
        suggestions.queries.resize(k_query_cap);

    const std::size_t query_count = suggestions.queries.size();
    hit_cards_ = suggestions.direct_hits;
    auto hits = build_hits(std::move(suggestions.direct_hits));
    const std::size_t hit_count = hits->row_count();

    hit_tracks_ = std::move(suggestions.direct_tracks);

    view.set_history(history_model(suggestions.history));

    view.set_suggestions(query_model(suggestions.queries));
    view.set_hits(std::move(hits));
    view.set_loading(false);
    view.set_error(slint::SharedString{});
    view.set_active_index(query_count + hit_count > 0 ? 0 : -1);
}

std::shared_ptr<slint::VectorModel<SearchHistoryRef>>
SearchController::history_model(const std::vector<tidal::SearchHistoryEntry> &entries) const
{
    std::vector<SearchHistoryRef> rows;
    rows.reserve(entries.size());
    for (const auto &entry : entries) {
        SearchHistoryRef row;
        row.id = slint::SharedString{entry.id};
        row.query = slint::SharedString{entry.query};
        rows.push_back(std::move(row));
    }
    return std::make_shared<slint::VectorModel<SearchHistoryRef>>(std::move(rows));
}

void SearchController::apply_main(tidal::SearchResults results, std::uint64_t generation)
{
    auto &view = window_->global<SearchResultsView>();

    std::vector<Song> songs;
    songs.reserve(results.tracks.size());
    for (const auto &track : results.tracks)
        songs.push_back(to_song(track, favorites_.is_favorite(tidal::fav_kind::track,
                                                              std::to_string(track.id))));
    auto song_model = std::make_shared<slint::VectorModel<Song>>(std::move(songs));

    for (std::size_t index = 0; index < results.tracks.size(); ++index) {
        const std::string url = tidal::cover_url(results.tracks[index].cover, k_card_cover_size);
        if (url.empty())
            continue;

        if (const slint::Image cached = covers_.get(url); cached.size().width > 0) {
            Song row = song_model->row_data(index).value();
            row.cover = cached;
            song_model->set_row_data(index, row);
            continue;
        }

        covers_.when_ready(url,
                           [this, song_model, index, generation](slint::Image image) {
                               if (generation != results_generation_)
                                   return;
                               Song row = song_model->row_data(index).value();
                               row.cover = std::move(image);
                               song_model->set_row_data(index, row);
                           });
    }

    view.set_tracks(std::move(song_model));

    view.set_albums(build_card_model(covers_, results.albums));
    set_top_result(std::move(results.top_result), generation);

    view.set_did_you_mean(slint::SharedString{results.did_you_mean});
    view.set_loading(false);
    view.set_error(slint::SharedString{});
}

void SearchController::apply_shelves(tidal::SearchResults results)
{
    auto &view = window_->global<SearchResultsView>();
    view.set_videos(build_card_model(covers_, results.videos));
    view.set_artists(build_card_model(covers_, results.artists));
    view.set_playlists(build_card_model(covers_, results.playlists));
}

void SearchController::set_top_result(tidal::MediaCard card, std::uint64_t generation)
{
    auto &view = window_->global<SearchResultsView>();

    if (card.id.empty()) {
        view.set_top_result(MediaCardRef{});
        return;
    }

    MediaCardRef row = to_card_ref(card);
    const std::string url = tidal::cover_url(card.cover, k_card_cover_size);
    if (!url.empty())
        row.cover = covers_.get(url);
    view.set_top_result(row);

    if (!url.empty() && row.cover.size().width == 0) {
        covers_.when_ready(url,
                           [this, generation](slint::Image image) {
                               if (generation != results_generation_)
                                   return;
                               auto &view = window_->global<SearchResultsView>();
                               MediaCardRef row = view.get_top_result();
                               row.cover = std::move(image);
                               view.set_top_result(row);
                           });
    }
}

std::shared_ptr<slint::VectorModel<MediaCardRef>>
SearchController::build_hits(std::vector<tidal::MediaCard> cards)
{
    if (cards.size() > k_hit_cap)
        cards.resize(k_hit_cap);
    return build_card_model(covers_, cards);
}

void SearchController::set_track_favorite(int track_id, bool favorite)
{
    if (auto model = song_vector_model(window_->global<SearchResultsView>().get_tracks()))
        apply_track_favorite(*model, track_id, favorite);
}

void SearchController::refresh_favorites()
{
    if (auto model = song_vector_model(window_->global<SearchResultsView>().get_tracks()))
        seed_track_favorites(*model, favorites_, tidal::fav_kind::track);
}

} // namespace slidal
