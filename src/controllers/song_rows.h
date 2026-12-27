#pragma once

#include "app-window.h"

#include "controllers/cover_loader.h"
#include "core/text_collation.h"
#include "core/tidal/favorites.h"
#include "core/tidal/models.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace slidal
{

inline auto filter_songs(std::shared_ptr<slint::Model<Song>> songs, const slint::SharedString &query)
    -> std::shared_ptr<slint::Model<Song>>
{
    if (!songs || query.empty())
        return songs;

    return std::make_shared<slint::FilterModel<Song>>(std::move(songs),
                                                      [needle = query.to_lowercase()](const Song &song) {
                                                          const auto matches = [&needle](const slint::SharedString &value) {
                                                              return std::string_view(value.to_lowercase()).find(needle) != std::string_view::npos;
                                                          };
                                                          if (matches(song.track.title) || matches(song.track.album))
                                                              return true;
                                                          const auto &artists = song.track.artists;
                                                          if (artists) {
                                                              for (std::size_t index = 0; index < artists->row_count(); ++index)
                                                                  if (const auto artist = artists->row_data(index); artist && matches(artist->name))
                                                                      return true;
                                                          }
                                                          return false;
                                                      });
}

inline int unfiltered_song_index(const std::shared_ptr<slint::Model<Song>> &songs, int index)
{
    const auto filtered = std::dynamic_pointer_cast<slint::FilterModel<Song>>(songs);
    return filtered && index >= 0 && static_cast<std::size_t>(index) < filtered->row_count()
               ? filtered->unfiltered_row(index)
               : index;
}

inline constexpr int k_song_cover_size = 80;

inline ArtistRef to_artist_ref(const tidal::TrackArtist &artist)
{
    return ArtistRef{artist.id, slint::SharedString{artist.name}};
}

template <class OnMiss>
void attach_song_covers(CoverLoader &covers,
                        const std::shared_ptr<slint::VectorModel<Song>> &model,
                        std::size_t first_row, OnMiss on_miss)
{
    for (std::size_t index = first_row; index < model->row_count(); ++index) {
        auto row = model->row_data(index).value();
        const std::string url{row.track.cover_url};
        if (url.empty() || row.cover.size().width > 0)
            continue;

        if (auto cached = covers.get(url); cached.size().width > 0) {
            row.cover = std::move(cached);
            model->set_row_data(index, row);
            continue;
        }

        covers.when_ready(url, on_miss(index, row));
    }
}

inline void attach_song_covers(CoverLoader &covers,
                               const std::shared_ptr<slint::VectorModel<Song>> &model,
                               std::size_t first_row)
{
    attach_song_covers(covers, model, first_row, [weak = std::weak_ptr{model}](std::size_t index, const Song &) {
        return [weak, index](slint::Image image) {
            if (const auto rows = weak.lock()) {
                if (auto song = rows->row_data(index)) {
                    song->cover = std::move(image);
                    rows->set_row_data(index, *song);
                }
            }
        };
    });
}

inline std::chrono::local_time<std::chrono::seconds>
local_time_or_utc(std::chrono::sys_seconds instant)
{
    try {
        return std::chrono::zoned_time{std::chrono::current_zone(), instant}.get_local_time();
    } catch (...) {
        return std::chrono::local_time<std::chrono::seconds>{instant.time_since_epoch()};
    }
}

inline std::string format_ymd(const std::chrono::year_month_day &date)
{
    return std::format("{:%b} {}, {:%Y}", date, static_cast<unsigned>(date.day()), date);
}

inline std::string format_added_date(std::int64_t unix_seconds)
{
    const auto local = local_time_or_utc(std::chrono::sys_seconds{std::chrono::seconds{unix_seconds}});
    return format_ymd(std::chrono::year_month_day{std::chrono::floor<std::chrono::days>(local)});
}

inline void set_musical_key(Track &row, const tidal::Track &track)
{
    constexpr std::string_view notes[] = {
        "C", "CSharp", "D", "Eb", "E", "F", "FSharp", "G", "Ab", "A", "Bb", "B",
    };
    constexpr std::string_view labels[] = {
        "C", "C♯", "D", "E♭", "E", "F", "F♯", "G", "A♭", "A", "B♭", "B",
    };
    constexpr int major_codes[] = {8, 3, 10, 5, 12, 7, 2, 9, 4, 11, 6, 1};
    constexpr int minor_codes[] = {5, 12, 7, 2, 9, 4, 11, 6, 1, 8, 3, 10};
    const auto note = std::ranges::find(notes, track.key);
    if (note == std::end(notes))
        return;

    const auto pitch = note - std::begin(notes);
    const bool minor = track.key_scale == "MINOR" || track.key_scale == "AEOLIAN";
    const bool major = track.key_scale == "MAJOR";
    row.key_color_index = static_cast<int>(2 * pitch + (minor ? 1 : 0));
    row.musical_key = minor ? slint::SharedString{std::format("{}m", labels[pitch])}
                            : slint::SharedString{labels[pitch]};
    if (major || minor)
        row.camelot_key = slint::SharedString{
            std::format("{}{}", minor ? minor_codes[pitch] : major_codes[pitch], minor ? 'A' : 'B')};
}

inline Track to_track(const tidal::Track &track)
{
    std::vector<ArtistRef> artists;
    artists.reserve(track.artists.size());
    for (const auto &artist : track.artists)
        artists.push_back(to_artist_ref(artist));

    Track row;
    row.id = track.id;
    row.title = slint::SharedString{track.title};
    row.version = slint::SharedString{track.version};
    row.artists = std::make_shared<slint::VectorModel<ArtistRef>>(std::move(artists));
    row.album = slint::SharedString{track.album};
    row.album_id = track.album_id;
    row.cover_url = slint::SharedString{tidal::cover_url(track.cover, k_song_cover_size)};
    if (!track.cover.empty()) {
        std::vector<TrackArtwork> artwork;
        artwork.reserve(track.cover.size());
        for (const auto &file : track.cover)
            artwork.push_back({slint::SharedString{file.href}, file.width});
        row.artwork = std::make_shared<slint::VectorModel<TrackArtwork>>(std::move(artwork));
    }
    row.duration = track.duration;
    row.bpm = track.bpm;
    set_musical_key(row, track);
    row.is_explicit = track.explicit_rating.value_or(false);
    row.is_dolby_atmos = track.is_dolby_atmos;
    row.is_uploaded = track.is_uploaded;
    row.show_upload_badge = track.is_uploaded || track.has_upload_provider;
    row.is_video = track.is_video;
    row.purchase_only = track.purchase_only;
    row.track_number = track.track_number;
    row.disc_number = track.disc_number;
    row.disc_start = track.disc_start;
    return row;
}

inline Song to_song(const tidal::Track &track, bool favorited = false)
{
    Song song;
    song.track = to_track(track);
    song.item_id = slint::SharedString{track.item_id};
    song.is_favorite = favorited;
    song.added_at = static_cast<int>(track.added_at);
    if (track.added_at > 0)
        song.date_added = slint::SharedString{format_added_date(track.added_at)};
    return song;
}

struct SongSortState {
    explicit SongSortState(std::shared_ptr<const TextCollator> collator)
        : collator(std::move(collator))
    {
    }

    SongSort column{SongSort::None};
    bool ascending{true};
    bool active{true};
    std::shared_ptr<const TextCollator> collator;
};

inline slint::SharedString first_artist_name(const Song &song)
{
    if (song.track.artists)
        if (const auto artist = song.track.artists->row_data(0))
            return artist->name;
    return {};
}

inline int compare_added_at(int lhs, int rhs)
{
    return lhs == rhs ? 0 : lhs < rhs ? -1
                                      : 1;
}

inline int compare_duration(int lhs, int rhs)
{
    return lhs == rhs ? 0 : lhs < rhs ? -1
                                      : 1;
}

inline std::function<bool(const Song &, const Song &)>
song_comparator(std::shared_ptr<SongSortState> state)
{
    return [sort = std::move(state)](const Song &lhs, const Song &rhs) {
        if (!sort->active)
            return lhs.order < rhs.order;

        int result = 0;
        switch (sort->column) {
        case SongSort::Title:
            result = sort->collator->compare(lhs.track.title, rhs.track.title);
            if (result == 0)
                result = sort->collator->compare(lhs.track.version, rhs.track.version);
            break;
        case SongSort::Artist:
            result = sort->collator->compare(first_artist_name(lhs), first_artist_name(rhs));
            break;
        case SongSort::Album:
            result = sort->collator->compare(lhs.track.album, rhs.track.album);
            break;
        case SongSort::DateAdded:
            result = compare_added_at(lhs.added_at, rhs.added_at);
            break;
        case SongSort::Duration:
            result = compare_duration(lhs.track.duration, rhs.track.duration);
            break;
        case SongSort::None:
            break;
        }
        if (result == 0)
            return lhs.order < rhs.order;
        return sort->ascending ? result < 0 : result > 0;
    };
}

inline std::shared_ptr<slint::VectorModel<Song>>
song_vector_model(std::shared_ptr<slint::Model<Song>> model)
{
    return std::static_pointer_cast<slint::VectorModel<Song>>(std::move(model));
}

inline void apply_track_favorite(slint::VectorModel<Song> &model, int track_id, bool favorite,
                                 bool is_video = false)
{
    for (std::size_t index = 0; index < model.row_count(); ++index) {
        if (const auto row = model.row_data(index);
            row && row->track.id == track_id && row->track.is_video == is_video && row->is_favorite != favorite) {
            Song updated = *row;
            updated.is_favorite = favorite;
            model.set_row_data(index, updated);
        }
    }
}

inline void seed_track_favorites(slint::VectorModel<Song> &model,
                                 const tidal::FavoritesService &favorites,
                                 std::optional<tidal::fav_kind> only = std::nullopt)
{
    const auto seed = [&](Song &row) {
        const auto kind = row.track.is_video ? tidal::fav_kind::video : tidal::fav_kind::track;
        if (only && *only != kind)
            return false;

        const bool favorited = favorites.is_favorite(kind, std::to_string(row.track.id));
        return std::exchange(row.is_favorite, favorited) != favorited;
    };

    constexpr std::size_t batch_threshold = 64;
    std::vector<std::pair<std::size_t, Song>> changes;
    for (std::size_t index = 0; index < model.row_count(); ++index) {
        auto row = model.row_data(index).value();
        if (!seed(row))
            continue;

        changes.emplace_back(index, std::move(row));
        if (changes.size() == batch_threshold) {
            std::vector<Song> rows;
            rows.reserve(model.row_count());
            for (std::size_t index = 0; index < model.row_count(); ++index) {
                auto row = model.row_data(index).value();
                seed(row);
                rows.push_back(std::move(row));
            }
            model.set_vector(std::move(rows));
            return;
        }
    }

    for (const auto &[index, row] : changes)
        model.set_row_data(index, row);
}

} // namespace slidal
