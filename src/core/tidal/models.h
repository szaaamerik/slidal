#pragma once

#include "json_api.h"

#include <simdjson.h>

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace slidal::tidal
{

struct PlaylistCollaborator {
    std::string id;
    std::string username;
};

struct Playlist {
    std::string id;
    std::string title;
    std::string description;
    std::vector<ArtworkFile> cover;
    std::vector<PlaylistCollaborator> collaborators;
    std::string owner_name;
    std::string owner_id;
    int owner_artist_id{0};
    std::string share_url;
    std::string access_type;
    std::string playlist_type;
    int number_of_items{0};
    int number_of_followers{0};
    int duration{0};
    bool bounded{false};
    bool collaborators_visible{false};
    std::int64_t added_at{0};
    std::int64_t last_modified_at{0};

    [[nodiscard]] static Playlist from_v2(simdjson::dom::element resource,
                                          const IncludedMap &included);
};

struct Folder {
    std::string id;
    std::string name;
    int number_of_items{0};
    std::int64_t added_at{0};
    std::int64_t last_modified_at{0};

    [[nodiscard]] static Folder from_v2(simdjson::dom::element resource,
                                        const IncludedMap &included);
};

struct PlaylistShare {
    std::string id;
    std::string code;
    std::string role;
    std::string playlist_id;
    std::int64_t created_at{0};
    std::int64_t expires_at{0};
    std::optional<int> max_uses;
    std::optional<int> use_count;
};

struct SavedShare {
    std::string id;
    std::int64_t created_at{0};
};

struct TrackArtist {
    int id{0};
    std::string name;
};

struct Track {
    int id{0};
    std::string title;
    std::string version;
    std::vector<TrackArtist> artists;
    std::string album;
    int album_id{0};
    std::vector<ArtworkFile> cover;
    int duration{0};
    int bpm{0};
    std::string key;
    std::string key_scale;
    std::optional<bool> explicit_rating;
    bool is_dolby_atmos{false};
    std::string isrc;
    bool is_uploaded{false};
    bool has_upload_provider{false};
    bool is_video{false};
    bool purchase_only{false};
    int track_number{0};
    int disc_number{1};
    bool disc_start{false};
    std::string item_id;
    std::int64_t added_at{0};

    [[nodiscard]] static Track from_v2(simdjson::dom::element resource,
                                       const IncludedMap &included);
    [[nodiscard]] static Track video_from_v2(simdjson::dom::element resource,
                                             const IncludedMap &included);
};

struct Album {
    std::string id;
    std::string title;
    std::string version;
    std::string album_type;
    std::vector<ArtworkFile> cover;
    std::string release_date;
    std::string copyright;
    int number_of_items{0};
    int number_of_volumes{1};
    int duration{0};
    bool is_explicit{false};
    bool purchase_only{false};

    [[nodiscard]] static Album from_v2(simdjson::dom::element resource,
                                       const IncludedMap &included);
};

struct AlbumDetail {
    Album album;
    std::vector<TrackArtist> artists;
    std::string label;
    std::vector<Track> tracks;
    std::string next_cursor;
};

struct PurchasesPage {
    std::vector<std::string> subject_ids;
    std::string next_cursor;
};

[[nodiscard]] std::optional<PurchasesPage> parse_purchases_page(simdjson::dom::element root);

struct Artist {
    std::string id;
    std::string name;
    int number_of_followers{0};
    std::vector<ArtworkFile> cover;

    [[nodiscard]] static Artist from_v2(simdjson::dom::element resource,
                                        const IncludedMap &included);
};

struct ArtistDetail {
    Artist artist;
    std::string biography;
    std::string biography_preview;
};

enum class MediaCardKind { album,
                           artist,
                           playlist,
                           mix,
                           track,
                           folder,
                           video };

struct MediaCard {
    std::string id;
    std::string title;
    std::string subtitle;
    std::vector<ArtworkFile> cover;
    std::string album_type;
    std::string release_date;
    std::vector<std::string> artist_names;
    std::int64_t added_at{0};
    std::int64_t updated_at{0};
    int artist_id{0};
    MediaCardKind kind{MediaCardKind::album};
    std::string owner_id;
    bool is_explicit{false};
    int duration{0};
};

[[nodiscard]] std::optional<MediaCard> parse_media_card(simdjson::dom::element root);

struct SearchHistoryEntry {
    std::string id;
    std::string query;
};

struct SearchSuggestions {
    std::vector<std::string> queries;
    std::vector<SearchHistoryEntry> history;
    std::vector<MediaCard> direct_hits;
    std::vector<Track> direct_tracks;
};

struct SearchResults {
    MediaCard top_result;
    std::vector<Track> tracks;
    std::vector<MediaCard> albums;
    std::vector<MediaCard> artists;
    std::vector<MediaCard> playlists;
    std::vector<MediaCard> videos;
    std::string did_you_mean;
    std::string id;
    std::string tracks_next_cursor;
};

struct MediaCardPage {
    std::vector<MediaCard> cards;
    std::string next_cursor;
};

struct LibrarySnapshot {
    std::vector<Playlist> playlists;
    std::vector<Playlist> mixes;
    std::vector<Folder> folders;
    std::string next_cursor;
};

struct PlaylistItemsPage {
    std::vector<Track> tracks;
    std::string next_cursor;
};

struct PlaylistItemsAddResult {
    bool already_present{false};
    bool not_found{false};
};

struct ArtworkUpload {
    std::string id;
    std::string href;
    std::string method;
    std::vector<std::pair<std::string, std::string>> headers;
};

struct ArtworkStatus {
    std::string technical;
    std::string moderation;
};

struct DynamicItem {
    MediaCard card;
    Track track;
    bool is_track{false};
};

enum class DynamicLayout : int {
    grid = 0,
    list = 1,
    shortcut = 2,
    unknown = 3,
};

struct DynamicModule {
    std::string id;
    std::string title;
    DynamicLayout layout{DynamicLayout::unknown};
    std::vector<DynamicItem> items;
    std::string items_next_cursor;
    MediaCard seed;
    DynamicLayout view_all_layout{DynamicLayout::unknown};
};

struct DynamicItemsPage {
    std::vector<DynamicItem> items;
    std::string next_cursor;
};

struct DynamicPage {
    std::string id;
    std::string page_type;
    std::vector<DynamicModule> modules;
    std::string next_cursor;
};

struct DynamicModulesPage {
    std::vector<DynamicModule> modules;
    std::string next_cursor;
};

[[nodiscard]] std::optional<LibrarySnapshot> parse_library(simdjson::dom::element root);

[[nodiscard]] std::optional<Playlist> parse_playlist_detail(simdjson::dom::element root);

[[nodiscard]] std::optional<PlaylistItemsPage> parse_playlist_items(simdjson::dom::element root);

[[nodiscard]] std::optional<std::string> parse_radio_playlist_id(simdjson::dom::element root);

[[nodiscard]] std::optional<std::vector<std::string>> parse_playlist_ids(
    simdjson::dom::element root);

[[nodiscard]] std::optional<PlaylistItemsAddResult> parse_playlist_items_add(
    simdjson::dom::element root);

[[nodiscard]] std::optional<ArtworkUpload> parse_artwork_upload(simdjson::dom::element root);

[[nodiscard]] std::optional<ArtworkStatus> parse_artwork_status(simdjson::dom::element root);

[[nodiscard]] std::optional<std::vector<PlaylistCollaborator>>
parse_collaborators(simdjson::dom::element root);

[[nodiscard]] std::optional<PlaylistShare> parse_playlist_share(simdjson::dom::element root);

[[nodiscard]] std::optional<SavedShare> parse_saved_share(simdjson::dom::element root);

[[nodiscard]] std::optional<AlbumDetail> parse_album_detail(simdjson::dom::element root);

[[nodiscard]] std::optional<ArtistDetail> parse_artist_detail(simdjson::dom::element root);

[[nodiscard]] std::optional<std::vector<MediaCard>> parse_similar_albums(simdjson::dom::element root);

[[nodiscard]] std::optional<MediaCardPage> parse_artist_albums_page(simdjson::dom::element root);

[[nodiscard]] std::optional<MediaCardPage> parse_collection_albums(simdjson::dom::element root);

[[nodiscard]] std::optional<MediaCardPage> parse_collection_artists(simdjson::dom::element root);

[[nodiscard]] std::optional<MediaCardPage> parse_collection_videos(simdjson::dom::element root);

[[nodiscard]] std::optional<std::vector<MediaCard>> parse_similar_artists(simdjson::dom::element root);

[[nodiscard]] std::optional<std::vector<MediaCard>> parse_search_albums(simdjson::dom::element root);

[[nodiscard]] std::optional<Track> parse_track(simdjson::dom::element root);
[[nodiscard]] Track parse_connect_track(simdjson::dom::element envelope);

[[nodiscard]] std::optional<SearchSuggestions> parse_search_suggestions(simdjson::dom::element root);

[[nodiscard]] std::optional<SearchResults> parse_search_results(simdjson::dom::element root);

[[nodiscard]] std::optional<DynamicPage> parse_dynamic_page(simdjson::dom::element root);

[[nodiscard]] std::optional<DynamicModule> parse_dynamic_module(simdjson::dom::element root);

[[nodiscard]] std::optional<DynamicModulesPage> parse_dynamic_modules_page(simdjson::dom::element root);

[[nodiscard]] std::optional<DynamicItemsPage> parse_dynamic_items_page(simdjson::dom::element root);


[[nodiscard]] std::vector<TrackArtist> parse_artists(simdjson::dom::element resource, const IncludedMap &included);
[[nodiscard]] std::string next_page_cursor(simdjson::dom::element root);

} // namespace slidal::tidal
