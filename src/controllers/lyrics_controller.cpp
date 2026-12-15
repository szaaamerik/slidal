#include "lyrics_controller.h"

#include "core/tidal/routes.h"

#include <algorithm>
#include <utility>

namespace slidal
{

namespace
{

constexpr std::int64_t k_scrub_back_ms = -100;
constexpr std::int64_t k_scrub_forward_ms = 1000;

std::optional<tidal::Lyrics> parse_lyrics(simdjson::dom::element root)
{
    return tidal::parse_lyrics_response(root);
}

} // namespace

LyricsController::LyricsController(tidal::TidalClient &client,
                                   slint::ComponentHandle<AppWindow> window)
    : client_(client), window_(std::move(window))
{
    auto &lyrics = window_->global<Lyrics>();
    lyrics.set_lines(model_);
    lyrics.on_toggled(
        [this] {
            if (!window_->global<Lyrics>().get_visible())
                return;
            const auto track = window_->global<Player>().get_current_track();
            if (track.id != 0 && track.id != applied_id_)
                fetch(track);
        });
}

void LyricsController::on_track_changed(const Track &track)
{
    reset();
    if (window_->global<Lyrics>().get_visible() && track.id != 0)
        fetch(track);
}

void LyricsController::set_position(std::int64_t position_ms)
{
    if (lines_.empty()) {
        last_position_.reset();
        return;
    }

    auto &lyrics = window_->global<Lyrics>();
    const std::int64_t now = position_ms + lyrics.get_offset_ms();

    std::int64_t index = active_;
    if (!last_position_ || now - *last_position_ < k_scrub_back_ms || now - *last_position_ > k_scrub_forward_ms) {
        index = -1;
        for (std::size_t i = 0; i < lines_.size(); ++i) {
            if (lines_[i].is_gap || lines_[i].time_ms > now)
                continue;
            index = static_cast<std::int64_t>(i);
        }
    } else {
        for (std::size_t i = static_cast<std::size_t>(std::max<std::int64_t>(active_ + 1, 0));
             i < lines_.size(); ++i) {
            if (lines_[i].is_gap)
                continue;
            if (lines_[i].time_ms > now)
                break;
            index = static_cast<std::int64_t>(i);
        }
    }
    last_position_ = now;

    if (index == active_)
        return;
    active_ = index;
    lyrics.set_active_index(static_cast<int>(index));
}

void LyricsController::reset()
{
    ++generation_;
    applied_id_ = 0;
    lines_.clear();
    active_ = -1;
    last_position_.reset();
    model_->set_vector({});
    auto &lyrics = window_->global<Lyrics>();
    lyrics.set_active_index(-1);
    lyrics.set_loading(false);
    lyrics.set_error({});
}

void LyricsController::fetch(const Track &track)
{
    const int track_id = track.id;
    const bool is_atmos = track.is_dolby_atmos && !track.is_video;
    applied_id_ = track_id;
    const std::uint64_t generation = ++generation_;

    auto &lyrics = window_->global<Lyrics>();
    lyrics.set_loading(true);
    lyrics.set_error({});

    if (const auto cached = cache_.find(track_id); cached != cache_.end()) {
        apply(cached->second);
        return;
    }

    client_.get_json<tidal::Lyrics>(
        tidal::routes::track_lyrics(std::to_string(track_id)), {{"include", "lyrics"}},
        parse_lyrics,
        [this, generation, track_id, is_atmos](tidal::Lyrics value) {
            if (generation_ != generation)
                return;
            if (value.lines.empty() && is_atmos)
                find_stereo_track(track_id, generation);
            else
                finish(track_id, std::move(value));
        },
        [this, generation, track_id, is_atmos](tidal::Error error) {
            if (generation_ != generation)
                return;
            if (error.status != 404)
                fail();
            else if (is_atmos)
                find_stereo_track(track_id, generation);
            else
                finish(track_id, {});
        });
}

void LyricsController::find_stereo_track(int track_id, std::uint64_t generation)
{
    const auto on_error = [this, generation](tidal::Error) {
        if (generation_ == generation)
            fail();
    };
    client_.get_json<tidal::Track>(
        tidal::routes::track(std::to_string(track_id)), {{"include", "artists"}}, tidal::parse_track,
        [this, generation, on_error](tidal::Track source) {
            if (generation_ != generation)
                return;
            if (source.artists.empty() || source.artists.front().name.empty() ||
                source.duration <= 0 || !source.explicit_rating.has_value()) {
                finish(source.id, {});
                return;
            }

            const auto query = source.title + " " + source.artists.front().name;
            client_.get_json<tidal::SearchResults>(
                tidal::routes::search_results(), {{"filter[query]", query}, {"include", "tracks,tracks.artists"}},
                tidal::parse_search_results,
                [this, generation, source = std::move(source)](tidal::SearchResults result) mutable {
                    if (generation_ != generation)
                        return;
                    auto search = std::make_shared<StereoSearch>();
                    search->source = std::move(source);
                    if (!search->add_matches(result.tracks)) {
                        finish(search->source.id, {});
                    } else if (!search->candidates.empty() || result.tracks_next_cursor.empty()) {
                        fetch_stereo_lyrics(search, generation);
                    } else if (result.id.empty() || result.id.find_first_not_of(
                                   "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_") != std::string::npos) {
                        fail();
                    } else {
                        search->search_id = std::move(result.id);
                        search_stereo_page(search, generation, std::move(result.tracks_next_cursor));
                    }
                },
                on_error);
        },
        on_error);
}

bool LyricsController::StereoSearch::add_matches(const std::vector<tidal::Track> &tracks)
{
    for (const auto &candidate : tracks) {
        if (!tidal::matches_stereo_lyrics_track(source, candidate) ||
            std::ranges::find(candidates, candidate.id) != candidates.end())
            continue;
        if (!candidates.empty() && (isrc.empty() || isrc != candidate.isrc))
            return false;
        isrc = candidate.isrc;
        candidates.push_back(candidate.id);
    }
    return true;
}

void LyricsController::search_stereo_page(std::shared_ptr<StereoSearch> search,
                                           std::uint64_t generation, std::string cursor)
{
    tidal::Params params{{"include", "tracks,tracks.artists"}};
    if (!cursor.empty())
        params.emplace_back("page[cursor]", std::move(cursor));
    const auto route = tidal::routes::search_result_tracks(search->search_id);
    client_.get_json<tidal::PlaylistItemsPage>(
        route, std::move(params), tidal::parse_playlist_items,
        [this, search, generation](tidal::PlaylistItemsPage page) {
            if (generation_ != generation)
                return;
            if (!search->add_matches(page.tracks)) {
                finish(search->source.id, {});
                return;
            }
            if (search->candidates.empty() && !page.next_cursor.empty())
                search_stereo_page(search, generation, std::move(page.next_cursor));
            else
                fetch_stereo_lyrics(search, generation);
        },
        [this, generation](tidal::Error) {
            if (generation_ == generation)
                fail();
        });
}

void LyricsController::fetch_stereo_lyrics(std::shared_ptr<StereoSearch> search,
                                            std::uint64_t generation, std::size_t index)
{
    if (index == search->candidates.size()) {
        finish(search->source.id, {});
        return;
    }
    client_.get_json<tidal::Lyrics>(
        tidal::routes::track_lyrics(std::to_string(search->candidates[index])), {{"include", "lyrics"}},
        parse_lyrics,
        [this, search, generation, index](tidal::Lyrics value) {
            if (generation_ != generation)
                return;
            if (value.lines.empty())
                fetch_stereo_lyrics(search, generation, index + 1);
            else
                finish(search->source.id, std::move(value));
        },
        [this, search, generation, index](tidal::Error error) {
            if (generation_ != generation)
                return;
            if (error.status == 404)
                fetch_stereo_lyrics(search, generation, index + 1);
            else
                fail();
        });
}

void LyricsController::finish(int track_id, tidal::Lyrics lyrics)
{
    cache_.insert_or_assign(track_id, lyrics);
    apply(std::move(lyrics));
}

void LyricsController::fail()
{
    applied_id_ = 0;
    auto &ui = window_->global<Lyrics>();
    ui.set_loading(false);
    ui.set_error(window_->global<UiMessages>().invoke_couldnt_load_lyrics());
}

void LyricsController::apply(tidal::Lyrics lyrics)
{
    lines_ = std::move(lyrics.lines);

    std::vector<LyricRow> rows;
    rows.reserve(lines_.size());
    for (const tidal::LyricLine &line : lines_)
        rows.push_back(LyricRow{static_cast<int>(line.time_ms), slint::SharedString{line.text},
                                line.is_gap});

    active_ = -1;
    last_position_.reset();

    auto &ui = window_->global<Lyrics>();
    model_->set_vector(std::move(rows));
    ui.set_right_to_left(lyrics.right_to_left);
    ui.set_loading(false);
    ui.set_error({});
    ui.set_active_index(-1);
}

} // namespace slidal
