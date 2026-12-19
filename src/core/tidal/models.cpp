#include "models.h"
#include "routes.h"
#include "url_policy.h"

#include <ada.h>

#include <charconv>
#include <chrono>
#include <cmath>
#include <limits>
#include <utility>

namespace slidal::tidal
{

namespace
{

int numeric_id(std::string_view text)
{
    int value = 0;
    std::from_chars(text.data(), text.data() + text.size(), value);
    return value;
}

bool permits_stream(simdjson::dom::element rules, std::string_view usage)
{
    if (const auto types = json::array(rules, usage))
        for (auto type : *types)
            if (std::string_view name; type.get_string().get(name) == simdjson::SUCCESS && name == "STREAM")
                return true;
    return false;
}

bool requires_purchase_to_stream(simdjson::dom::element resource, const IncludedMap &included)
{
    const auto rule = relationship_first(resource, "usageRules", included);
    if (!rule)
        return false;
    const auto attributes = json::field(*rule, "attributes");
    if (!attributes || json::str(*attributes, "countryCode").empty())
        return false;
    const auto valid_from = iso_timestamp_seconds(json::str(*attributes, "validFrom"));
    return std::chrono::sys_seconds{std::chrono::seconds{valid_from}} <= std::chrono::system_clock::now() &&
           permits_stream(*attributes, "paid") && !permits_stream(*attributes, "subscription") &&
           !permits_stream(*attributes, "free");
}

std::string cursor_from_links(simdjson::dom::element links)
{
    const std::string next = json::str(links, "next");
    if (next.empty())
        return {};

    auto base = ada::parse<ada::url_aggregator>(routes::openapi_base);
    if (!base)
        return {};

    auto url = ada::parse<ada::url_aggregator>(next, &*base);
    if (!url)
        return {};

    ada::url_search_params params{url->get_search()};
    if (auto cursor = params.get("page[cursor]"))
        return std::string{*cursor};
    return {};
}

MediaCard album_card(simdjson::dom::element resource, const IncludedMap &included)
{
    MediaCard card;
    card.id = json::str(resource, "id");
    card.kind = MediaCardKind::album;

    if (const auto attributes = json::field(resource, "attributes")) {
        card.title = json::str(*attributes, "title");
        card.is_explicit = json::boolean(*attributes, "explicit");
        card.album_type = json::str(*attributes, "albumType");
        card.release_date = json::str(*attributes, "releaseDate");
        card.duration = iso_duration_seconds(json::str(*attributes, "duration"));
    }

    card.cover = artwork_files(resource, "coverArt", included);

    const std::vector<TrackArtist> artists = parse_artists(resource, included);
    for (const auto &artist : artists)
        card.artist_names.push_back(artist.name);
    if (!artists.empty()) {
        if (artists.size() == 1)
            card.artist_id = artists.front().id;
        card.subtitle = artists.front().name;
    }
    if (card.subtitle.empty() && card.release_date.size() >= 4)
        card.subtitle = card.release_date.substr(0, 4);
    if (card.title.empty())
        card.title = "Unknown Album";

    return card;
}

MediaCard artist_card(simdjson::dom::element resource, const IncludedMap &included)
{
    MediaCard card;
    card.id = json::str(resource, "id");
    card.kind = MediaCardKind::artist;
    if (const auto attributes = json::field(resource, "attributes"))
        card.title = json::str(*attributes, "name");
    card.cover = artwork_files(resource, "profileArt", included);
    card.subtitle = "Artist";
    if (card.title.empty())
        card.title = "Unknown Artist";
    return card;
}

MediaCard playlist_card(simdjson::dom::element resource, const IncludedMap &included)
{
    MediaCard card;
    card.id = json::str(resource, "id");
    card.kind = MediaCardKind::playlist;
    card.subtitle = "Playlist";
    card.owner_id = relationship_reference_id(resource, "owners");
    if (const auto attributes = json::field(resource, "attributes")) {
        card.title = json::str(*attributes, "name");
        card.duration = iso_duration_seconds(json::str(*attributes, "duration"));
        if (json::str(*attributes, "playlistType") == "MIX") {
            card.kind = MediaCardKind::mix;
            card.subtitle = json::str(*attributes, "description");
        }
    }
    card.cover = artwork_files(resource, "coverArt", included);
    if (card.title.empty())
        card.title = "Untitled Playlist";
    return card;
}

MediaCard video_card(simdjson::dom::element resource, const IncludedMap &included)
{
    MediaCard card;
    card.id = json::str(resource, "id");
    card.kind = MediaCardKind::video;
    if (const auto attributes = json::field(resource, "attributes"))
        card.title = json::str(*attributes, "title");
    card.cover = artwork_files(resource, "thumbnailArt", included);
    card.subtitle = "Video";
    const auto artists = parse_artists(resource, included);
    if (artists.size() == 1)
        card.artist_id = artists.front().id;
    if (card.title.empty())
        card.title = "Untitled Video";
    return card;
}

MediaCard track_card(simdjson::dom::element resource, const IncludedMap &included)
{
    MediaCard card;
    card.id = json::str(resource, "id");
    card.kind = MediaCardKind::track;
    if (const auto attributes = json::field(resource, "attributes")) {
        card.title = json::str(*attributes, "title");
        card.is_explicit = json::boolean(*attributes, "explicit");
    }

    if (const auto artist = relationship_first(resource, "artists", included)) {
        if (const auto attributes = json::field(*artist, "attributes"))
            card.subtitle = json::str(*attributes, "name");
    }
    if (card.subtitle.empty())
        card.subtitle = "Song";

    if (const auto album = relationship_first(resource, "albums", included))
        card.cover = artwork_files(*album, "coverArt", included);

    if (card.title.empty())
        card.title = "Unknown Track";
    return card;
}

using CardFactory = MediaCard (*)(simdjson::dom::element, const IncludedMap &);

std::vector<MediaCard> relationship_cards(simdjson::dom::element root, std::string_view type,
                                          CardFactory make)
{
    std::vector<MediaCard> cards;
    const IncludedMap included = build_included_map(root);
    const auto data = json::array(root, "data");
    if (!data)
        return cards;

    for (auto reference : *data) {
        const auto resource = resolve(included, type, json::str(reference, "id"));
        if (resource)
            cards.push_back(make(*resource, included));
    }
    return cards;
}

PlaylistCollaborator collaborator_from(simdjson::dom::element reference,
                                       const IncludedMap &included)
{
    PlaylistCollaborator collaborator;
    collaborator.id = json::str(reference, "id");
    if (collaborator.id.empty())
        return collaborator;

    const std::string type = json::str(reference, "type", "users");
    if (const auto resource = resolve(included, type, collaborator.id)) {
        if (const auto attributes = json::field(*resource, "attributes"))
            collaborator.username = json::str(*attributes, "username");
    }
    return collaborator;
}

std::vector<PlaylistCollaborator> playlist_collaborators(simdjson::dom::element resource,
                                                         const IncludedMap &included,
                                                         bool &visible)
{
    std::vector<PlaylistCollaborator> collaborators;

    const auto relationships = json::field(resource, "relationships");
    if (!relationships)
        return collaborators;
    const auto relation = json::field(*relationships, "collaborators");
    if (!relation)
        return collaborators;
    visible = true;

    if (const auto data = json::array(*relation, "data")) {
        for (auto reference : *data) {
            PlaylistCollaborator collaborator = collaborator_from(reference, included);
            if (!collaborator.id.empty())
                collaborators.push_back(std::move(collaborator));
        }
    }
    return collaborators;
}

} // namespace

std::vector<TrackArtist> parse_artists(simdjson::dom::element resource,
                                       const IncludedMap &included)
{
    std::vector<TrackArtist> artists;

    const auto relationships = json::field(resource, "relationships");
    if (!relationships)
        return artists;
    const auto relation = json::field(*relationships, "artists");
    if (!relation)
        return artists;
    const auto data = json::array(*relation, "data");
    if (!data)
        return artists;

    for (auto reference : *data) {
        const std::string type = json::str(reference, "type");
        const std::string id = json::str(reference, "id");
        const auto artist = resolve(included, type, id);
        if (!artist)
            continue;

        TrackArtist entry;
        entry.id = numeric_id(id);
        if (const auto attributes = json::field(*artist, "attributes"))
            entry.name = json::str(*attributes, "name");
        artists.push_back(std::move(entry));
    }

    return artists;
}

std::string next_page_cursor(simdjson::dom::element root)
{
    const auto links = json::field(root, "links");
    if (!links)
        return {};

    return cursor_from_links(*links);
}

Playlist Playlist::from_v2(simdjson::dom::element resource, const IncludedMap &included)
{
    Playlist playlist;
    playlist.id = json::str(resource, "id");

    if (const auto attributes = json::field(resource, "attributes")) {
        playlist.title = json::str(*attributes, "name");
        playlist.description = json::str(*attributes, "description");
        playlist.number_of_items = static_cast<int>(json::integer(*attributes, "numberOfItems"));
        playlist.number_of_followers =
            static_cast<int>(json::integer(*attributes, "numberOfFollowers"));
        playlist.bounded = json::boolean(*attributes, "bounded");
        playlist.access_type = json::str(*attributes, "accessType");
        playlist.playlist_type = json::str(*attributes, "playlistType");
        playlist.duration = iso_duration_seconds(json::str(*attributes, "duration"));
        playlist.last_modified_at =
            iso_timestamp_seconds(json::str(*attributes, "lastModifiedAt"));

        if (const auto links = json::array(*attributes, "externalLinks")) {
            for (auto link : *links) {
                const auto meta = json::field(link, "meta");
                if (meta && json::str(*meta, "type") == "TIDAL_SHARING") {
                    playlist.share_url = json::str(link, "href");
                    break;
                }
            }
        }
    }

    if (playlist.title.empty())
        playlist.title = "Untitled Playlist";
    if (playlist.share_url.empty())
        playlist.share_url = "https://listen.tidal.com/playlist/" + playlist.id;

    playlist.cover = artwork_files(resource, "coverArt", included);
    playlist.collaborators =
        playlist_collaborators(resource, included, playlist.collaborators_visible);
    playlist.owner_id = relationship_reference_id(resource, "owners");

    if (const auto owner = relationship_first(resource, "ownerProfiles", included)) {
        if (const auto attributes = json::field(*owner, "attributes"))
            playlist.owner_name = json::str(*attributes, "name");
        if (json::str(*owner, "type") == "artists")
            playlist.owner_artist_id = numeric_id(json::str(*owner, "id"));
    }
    if (playlist.owner_name.empty()) {
        if (const auto owner = relationship_first(resource, "owners", included)) {
            if (const auto attributes = json::field(*owner, "attributes"))
                playlist.owner_name = json::str(*attributes, "username");
        }
    }

    return playlist;
}

Folder Folder::from_v2(simdjson::dom::element resource, const IncludedMap &included)
{
    (void)included;

    Folder folder;
    folder.id = json::str(resource, "id");
    if (const auto attributes = json::field(resource, "attributes")) {
        folder.name = json::str(*attributes, "name");
        folder.number_of_items = static_cast<int>(json::integer(*attributes, "numberOfItems"));
        folder.last_modified_at =
            iso_timestamp_seconds(json::str(*attributes, "lastModifiedAt"));
    }
    return folder;
}

Track Track::from_v2(simdjson::dom::element resource, const IncludedMap &included)
{
    Track track;
    track.id = numeric_id(json::str(resource, "id"));
    track.artists = parse_artists(resource, included);
    track.purchase_only = requires_purchase_to_stream(resource, included);
    if (const auto provider = relationship_first(resource, "providers", included))
        if (const auto attributes = json::field(*provider, "attributes"))
            track.has_upload_provider = json::str(*attributes, "name") == "TIDAL Uploads";

    if (const auto attributes = json::field(resource, "attributes")) {
        track.title = json::str(*attributes, "title");
        track.version = json::str(*attributes, "version");
        track.duration = iso_duration_seconds(json::str(*attributes, "duration"));
        const double bpm = json::real(*attributes, "bpm");
        if (bpm > 0 && bpm <= std::numeric_limits<int>::max())
            track.bpm = static_cast<int>(std::lround(bpm));
        track.key = json::str(*attributes, "key");
        track.key_scale = json::str(*attributes, "keyScale");
        if (const auto explicit_value = json::field(*attributes, "explicit")) {
            bool rating;
            if (explicit_value->get_bool().get(rating) == simdjson::SUCCESS)
                track.explicit_rating = rating;
        }

        if (const auto tags = json::array(*attributes, "mediaTags"))
            for (auto entry : *tags)
                if (std::string_view tag; entry.get_string().get(tag) == simdjson::SUCCESS && tag == "DOLBY_ATMOS") {
                    track.is_dolby_atmos = true;
                    break;
                }

        track.isrc = json::str(*attributes, "isrc");
        track.is_uploaded = track.isrc.starts_with("UPL");
    }

    if (const auto album = relationship_first(resource, "albums", included)) {
        track.album_id = numeric_id(json::str(*album, "id"));
        if (const auto attributes = json::field(*album, "attributes"))
            track.album = json::str(*attributes, "title");
        track.cover = artwork_files(*album, "coverArt", included);
    }

    if (track.title.empty())
        track.title = "Unknown Track";

    return track;
}

Track Track::video_from_v2(simdjson::dom::element resource, const IncludedMap &included)
{
    Track track;
    track.is_video = true;
    track.id = numeric_id(json::str(resource, "id"));
    track.artists = parse_artists(resource, included);

    if (const auto attributes = json::field(resource, "attributes")) {
        track.title = json::str(*attributes, "title");
        track.version = json::str(*attributes, "version");
        track.duration = iso_duration_seconds(json::str(*attributes, "duration"));
        if (const auto explicit_value = json::field(*attributes, "explicit")) {
            bool rating;
            if (explicit_value->get_bool().get(rating) == simdjson::SUCCESS)
                track.explicit_rating = rating;
        }
    }

    track.cover = artwork_files(resource, "thumbnailArt", included);

    if (track.title.empty())
        track.title = "Unknown Video";

    return track;
}

Album Album::from_v2(simdjson::dom::element resource, const IncludedMap &included)
{
    Album album;
    album.id = json::str(resource, "id");
    album.purchase_only = requires_purchase_to_stream(resource, included);

    if (const auto attributes = json::field(resource, "attributes")) {
        album.title = json::str(*attributes, "title");
        album.version = json::str(*attributes, "version");
        album.album_type = json::str(*attributes, "albumType");
        album.release_date = json::str(*attributes, "releaseDate");
        album.number_of_items = static_cast<int>(json::integer(*attributes, "numberOfItems"));
        album.number_of_volumes = static_cast<int>(json::integer(*attributes, "numberOfVolumes", 1));
        album.duration = iso_duration_seconds(json::str(*attributes, "duration"));
        album.is_explicit = json::boolean(*attributes, "explicit");

        if (const auto copyright = json::field(*attributes, "copyright"))
            album.copyright = json::str(*copyright, "text");
    }

    if (album.number_of_volumes < 1)
        album.number_of_volumes = 1;
    album.cover = artwork_files(resource, "coverArt", included);
    if (album.title.empty())
        album.title = "Unknown Album";

    return album;
}

Artist Artist::from_v2(simdjson::dom::element resource, const IncludedMap &included)
{
    Artist artist;
    artist.id = json::str(resource, "id");

    if (const auto attributes = json::field(resource, "attributes")) {
        artist.name = json::str(*attributes, "name");
        artist.number_of_followers =
            static_cast<int>(json::integer(*attributes, "numberOfFollowers"));
    }

    artist.cover = artwork_files(resource, "profileArt", included);
    if (artist.name.empty())
        artist.name = "Unknown Artist";

    return artist;
}

std::optional<LibrarySnapshot> parse_library(simdjson::dom::element root)
{
    if (!root.is_object())
        return std::nullopt;

    LibrarySnapshot snapshot;
    snapshot.next_cursor = next_page_cursor(root);
    const IncludedMap included = build_included_map(root);

    const auto data = json::array(root, "data");
    if (!data)
        return snapshot;

    for (auto entry : *data) {
        const std::string type = json::str(entry, "type");
        const std::string id = json::str(entry, "id");

        if (type == "playlists") {
            const auto resource = resolve(included, type, id);
            Playlist playlist = Playlist::from_v2(resource ? *resource : entry, included);
            if (const auto meta = json::field(entry, "meta"))
                playlist.added_at = iso_timestamp_seconds(json::str(*meta, "addedAt"));
            if (playlist.playlist_type == "MIX")
                snapshot.mixes.push_back(std::move(playlist));
            else
                snapshot.playlists.push_back(std::move(playlist));
        } else if (type == "userCollectionFolders") {
            if (const auto resource = resolve(included, type, id)) {
                Folder folder = Folder::from_v2(*resource, included);
                if (const auto meta = json::field(entry, "meta"))
                    folder.added_at = iso_timestamp_seconds(json::str(*meta, "addedAt"));
                snapshot.folders.push_back(std::move(folder));
            }
        }
    }

    return snapshot;
}

std::optional<MediaCard> parse_media_card(simdjson::dom::element root)
{
    const auto data = json::field(root, "data");
    if (!data || json::str(*data, "id").empty())
        return std::nullopt;
    const auto type = json::str(*data, "type");
    const auto included = build_included_map(root);
    if (type == "albums")
        return album_card(*data, included);
    if (type == "artists")
        return artist_card(*data, included);
    if (type == "playlists")
        return playlist_card(*data, included);
    if (type == "videos")
        return video_card(*data, included);
    return std::nullopt;
}

std::optional<Playlist> parse_playlist_detail(simdjson::dom::element root)
{
    if (!root.is_object())
        return std::nullopt;

    const auto data = json::field(root, "data");
    if (!data)
        return std::nullopt;

    const IncludedMap included = build_included_map(root);
    return Playlist::from_v2(*data, included);
}

std::optional<PlaylistItemsPage> parse_playlist_items(simdjson::dom::element root)
{
    if (!root.is_object())
        return std::nullopt;

    const IncludedMap included = build_included_map(root);
    PlaylistItemsPage page;

    if (const auto data = json::array(root, "data")) {
        for (auto entry : *data) {
            const std::string type = json::str(entry, "type");
            const std::string id = json::str(entry, "id");
            const auto resource = resolve(included, type, id);
            Track track =
                type == "videos" ? Track::video_from_v2(resource ? *resource : entry, included)
                                 : Track::from_v2(resource ? *resource : entry, included);
            if (const auto meta = json::field(entry, "meta")) {
                track.added_at = iso_timestamp_seconds(json::str(*meta, "addedAt"));
                track.item_id = json::str(*meta, "itemId");
                track.track_number = static_cast<int>(json::integer(*meta, "trackNumber"));
                track.disc_number = static_cast<int>(json::integer(*meta, "volumeNumber", 1));
            }
            page.tracks.push_back(std::move(track));
        }
    }

    page.next_cursor = next_page_cursor(root);
    return page;
}

std::optional<std::string> parse_radio_playlist_id(simdjson::dom::element root)
{
    if (!root.is_object())
        return std::nullopt;

    const auto data = json::array(root, "data");
    if (!data)
        return std::nullopt;

    // An existing but empty relationship means "no mix generated"; an empty
    // string distinguishes that from a malformed response.
    std::string id;
    for (auto entry : *data)
        if (json::str(entry, "type") == "playlists") {
            id = json::str(entry, "id");
            if (!id.empty())
                return id;
        }
    return id;
}

std::optional<std::vector<std::string>> parse_playlist_ids(simdjson::dom::element root)
{
    if (!root.is_object())
        return std::nullopt;

    const auto data = json::array(root, "data");
    if (!data)
        return std::nullopt;

    std::vector<std::string> ids;
    for (auto entry : *data)
        if (json::str(entry, "type") == "playlists") {
            const std::string id = json::str(entry, "id");
            if (!id.empty())
                ids.push_back(id);
        }
    return ids;
}

std::optional<PlaylistItemsAddResult> parse_playlist_items_add(simdjson::dom::element root)
{
    if (!root.is_object())
        return std::nullopt;

    PlaylistItemsAddResult result;

    if (const auto meta = json::field(root, "meta")) {
        if (const auto skipped = json::array(*meta, "skipped")) {
            for (auto entry : *skipped) {
                const std::string reason = json::str(entry, "reason");
                if (reason == "ALREADY_PRESENT")
                    result.already_present = true;
                else if (reason == "NOT_FOUND")
                    result.not_found = true;
            }
        }
    }

    return result;
}

std::optional<std::vector<PlaylistCollaborator>>
parse_collaborators(simdjson::dom::element root)
{
    if (!root.is_object())
        return std::nullopt;

    const auto data = json::array(root, "data");
    if (!data)
        return std::nullopt;

    const IncludedMap included = build_included_map(root);
    std::vector<PlaylistCollaborator> collaborators;

    for (auto entry : *data) {
        PlaylistCollaborator collaborator = collaborator_from(entry, included);
        if (!collaborator.id.empty())
            collaborators.push_back(std::move(collaborator));
    }

    return collaborators;
}

std::optional<PlaylistShare> parse_playlist_share(simdjson::dom::element root)
{
    if (!root.is_object())
        return std::nullopt;

    const auto data = json::field(root, "data");
    if (!data)
        return std::nullopt;

    simdjson::dom::element resource = *data;
    if (data->is_array()) {
        simdjson::dom::array items;
        if (data->get_array().get(items) != simdjson::SUCCESS)
            return std::nullopt;
        const auto first = json::first(items);
        if (!first)
            return std::nullopt;
        resource = *first;
    }

    PlaylistShare share;
    share.id = json::str(resource, "id");
    if (share.id.empty())
        return std::nullopt;

    if (const auto attributes = json::field(resource, "attributes")) {
        share.code = json::str(*attributes, "code");
        share.role = json::str(*attributes, "role");
        share.created_at = iso_timestamp_seconds(json::str(*attributes, "createdAt"));
        share.expires_at = iso_timestamp_seconds(json::str(*attributes, "expiresAt"));
        if (json::field(*attributes, "maxUses"))
            share.max_uses = static_cast<int>(json::integer(*attributes, "maxUses"));
        if (json::field(*attributes, "useCount"))
            share.use_count = static_cast<int>(json::integer(*attributes, "useCount"));
    }

    if (const auto relationships = json::field(resource, "relationships")) {
        if (const auto shared = json::field(*relationships, "sharedResources")) {
            if (const auto references = json::array(*shared, "data")) {
                if (const auto first = json::first(*references))
                    share.playlist_id = json::str(*first, "id");
            }
        }
    }

    return share;
}

std::optional<SavedShare> parse_saved_share(simdjson::dom::element root)
{
    if (!root.is_object())
        return std::nullopt;

    const auto data = json::field(root, "data");
    if (!data)
        return std::nullopt;

    SavedShare saved;
    saved.id = json::str(*data, "id");
    if (saved.id.empty())
        return std::nullopt;

    if (const auto attributes = json::field(*data, "attributes"))
        saved.created_at = iso_timestamp_seconds(json::str(*attributes, "createdAt"));

    return saved;
}

std::optional<AlbumDetail> parse_album_detail(simdjson::dom::element root)
{
    if (!root.is_object())
        return std::nullopt;

    const auto data = json::field(root, "data");
    if (!data)
        return std::nullopt;

    const IncludedMap included = build_included_map(root);
    AlbumDetail detail;
    detail.album = Album::from_v2(*data, included);
    detail.artists = parse_artists(*data, included);

    if (const auto provider = relationship_first(*data, "providers", included)) {
        if (const auto attributes = json::field(*provider, "attributes"))
            detail.label = json::str(*attributes, "name");
    }

    const auto relationships = json::field(*data, "relationships");
    if (!relationships)
        return detail;
    const auto items = json::field(*relationships, "items");
    if (!items)
        return detail;
    if (const auto links = json::field(*items, "links"))
        detail.next_cursor = cursor_from_links(*links);
    const auto entries = json::array(*items, "data");
    if (!entries)
        return detail;

    int current_disc = 0;
    for (auto entry : *entries) {
        const auto resource = resolve(included, json::str(entry, "type"), json::str(entry, "id"));
        if (!resource)
            continue;

        Track track = Track::from_v2(*resource, included);
        if (const auto meta = json::field(entry, "meta")) {
            track.track_number = static_cast<int>(json::integer(*meta, "trackNumber"));
            track.disc_number = static_cast<int>(json::integer(*meta, "volumeNumber", 1));
        }
        if (track.disc_number != current_disc) {
            track.disc_start = true;
            current_disc = track.disc_number;
        }
        detail.tracks.push_back(std::move(track));
    }

    for (auto &track : detail.tracks) {
        if (track.album_id == 0)
            track.album_id = numeric_id(detail.album.id);
        if (track.album.empty())
            track.album = detail.album.title;
        if (track.cover.empty())
            track.cover = detail.album.cover;
    }

    return detail;
}

std::string format_biography(std::string_view text, bool markdown)
{
    constexpr std::string_view open_tag = "[wimpLink";
    constexpr std::string_view close_tag = "[/wimpLink]";

    std::string out;
    out.reserve(text.size());

    auto decode_entity = [&](std::size_t i) -> std::optional<std::pair<char, std::size_t>> {
        struct Entity {
            std::string_view name;
            char value;
        };
        static constexpr Entity entities[] = {
            {"&amp;", '&'},
            {"&lt;", '<'},
            {"&gt;", '>'},
            {"&quot;", '"'},
            {"&apos;", '\''},
            {"&#39;", '\''},
            {"&nbsp;", ' '},
        };
        for (const auto &entity : entities) {
            if (text.compare(i, entity.name.size(), entity.name) == 0)
                return std::pair{entity.value, entity.name.size()};
        }
        return std::nullopt;
    };

    for (std::size_t i = 0; i < text.size();) {
        if (text.compare(i, open_tag.size(), open_tag) == 0) {
            const std::size_t attrs_start = i + open_tag.size();
            const std::size_t attrs_end = text.find(']', attrs_start);
            const std::size_t label_start = attrs_end == std::string_view::npos
                                                ? std::string_view::npos
                                                : attrs_end + 1;
            const std::size_t label_end = label_start == std::string_view::npos
                                              ? std::string_view::npos
                                              : text.find(close_tag, label_start);
            if (label_end == std::string_view::npos) {
                i = text.size();
                break;
            }
            const std::string_view attrs = text.substr(attrs_start, attrs_end - attrs_start);
            const std::string_view label = text.substr(label_start, label_end - label_start);

            if (!markdown) {
                out.append(label);
                i = label_end + close_tag.size();
                continue;
            }

            std::string_view kind;
            std::string_view id;
            for (const std::string_view key : {"artistId", "albumId"}) {
                const std::size_t key_start = attrs.find(key);
                if (key_start == std::string_view::npos)
                    continue;
                const std::size_t value_start = attrs.find('"', key_start + key.size());
                const std::size_t value_end =
                    value_start == std::string_view::npos
                        ? std::string_view::npos
                        : attrs.find('"', value_start + 1);
                if (value_end == std::string_view::npos)
                    continue;
                kind = key;
                id = attrs.substr(value_start + 1, value_end - value_start - 1);
                break;
            }

            if (kind.empty() || id.empty()) {
                out.append(label);
            } else {
                out.push_back('[');
                for (const char ch : label) {
                    if (ch == '[' || ch == ']')
                        out.push_back('\\');
                    out.push_back(ch);
                }
                out.append("](slidal://" + std::string{kind} + '/' + std::string{id} + ')');
            }
            i = label_end + close_tag.size();
            continue;
        }
        if (text.compare(i, 4, "<br/") == 0 || text.compare(i, 3, "<br") == 0) {
            const std::size_t tag_end = text.find('>', i);
            if (tag_end == std::string_view::npos) {
                i = text.size();
                break;
            }
            out.append(markdown ? "\n\n" : "\n");
            i = tag_end + 1;
            continue;
        }
        if (text[i] == '&') {
            if (const auto entity = decode_entity(i)) {
                out.push_back(entity->first);
                i += entity->second;
                continue;
            }
        }
        out.push_back(text[i]);
        ++i;
    }

    while (!out.empty() && (out.back() == '\n' || out.back() == ' '))
        out.pop_back();
    return out;
}

std::optional<ArtistDetail> parse_artist_detail(simdjson::dom::element root)
{
    if (!root.is_object())
        return std::nullopt;

    const auto data = json::field(root, "data");
    if (!data)
        return std::nullopt;

    const IncludedMap included = build_included_map(root);
    ArtistDetail detail;
    detail.artist = Artist::from_v2(*data, included);

    if (const auto biography = relationship_first(*data, "biography", included)) {
        if (const auto attributes = json::field(*biography, "attributes")) {
            const std::string raw = json::str(*attributes, "text");
            detail.biography = format_biography(raw, true);
            detail.biography_preview = format_biography(raw, false);
        }
    }

    return detail;
}

std::optional<std::vector<MediaCard>> parse_similar_albums(simdjson::dom::element root)
{
    if (!root.is_object())
        return std::nullopt;
    return relationship_cards(root, "albums", &album_card);
}

std::optional<MediaCardPage> parse_artist_albums_page(simdjson::dom::element root)
{
    if (!root.is_object())
        return std::nullopt;
    MediaCardPage page;
    page.cards = relationship_cards(root, "albums", &album_card);
    page.next_cursor = next_page_cursor(root);
    return page;
}

static std::optional<MediaCardPage> parse_collection_cards(simdjson::dom::element root,
                                                           CardFactory make_card)
{
    if (!root.is_object())
        return std::nullopt;

    MediaCardPage page;
    const IncludedMap included = build_included_map(root);
    if (const auto data = json::array(root, "data")) {
        page.cards.reserve((*data).size());
        for (auto entry : *data) {
            const auto resource = resolve(included, json::str(entry, "type"), json::str(entry, "id"));
            MediaCard card = make_card(resource ? *resource : entry, included);
            if (const auto meta = json::field(entry, "meta"))
                card.added_at = iso_timestamp_seconds(json::str(*meta, "addedAt"));
            page.cards.push_back(std::move(card));
        }
    }
    page.next_cursor = next_page_cursor(root);
    return page;
}

std::optional<MediaCardPage> parse_collection_albums(simdjson::dom::element root)
{
    return parse_collection_cards(root, album_card);
}

std::optional<MediaCardPage> parse_collection_artists(simdjson::dom::element root)
{
    return parse_collection_cards(root, artist_card);
}

std::optional<MediaCardPage> parse_collection_videos(simdjson::dom::element root)
{
    return parse_collection_cards(root, video_card);
}

std::optional<std::vector<MediaCard>> parse_similar_artists(simdjson::dom::element root)
{
    if (!root.is_object())
        return std::nullopt;
    return relationship_cards(root, "artists", &artist_card);
}

std::optional<std::vector<MediaCard>> parse_search_albums(simdjson::dom::element root)
{
    if (!root.is_object())
        return std::nullopt;

    std::vector<MediaCard> cards;
    const IncludedMap included = build_included_map(root);
    if (const auto items = json::array(root, "included")) {
        for (auto item : *items) {
            if (json::str(item, "type") != "albums")
                continue;
            cards.push_back(album_card(item, included));
        }
    }
    return cards;
}

std::optional<Track> parse_track(simdjson::dom::element root)
{
    const auto resource = json::field(root, "data");
    if (!resource || !resource->is_object() || json::str(*resource, "type") != "tracks")
        return std::nullopt;
    const IncludedMap included = build_included_map(root);
    auto track = Track::from_v2(*resource, included);
    if (track.id <= 0)
        return std::nullopt;
    return track;
}

Track parse_connect_track(simdjson::dom::element envelope)
{
    const auto bounded_id = [](simdjson::dom::element object, std::string_view key) {
        std::uint64_t id{};
        if (object[key].get(id) || id > std::numeric_limits<int>::max())
            return 0;
        return static_cast<int>(id);
    };
    Track track;
    track.id = bounded_id(envelope, "id");
    track.item_id = json::str(envelope, "itemId");
    std::uint64_t media_type{};
    track.is_video = !envelope["mediaType"].get(media_type) && media_type == 1;
    const auto metadata = json::field(envelope, "metadata");
    if (!metadata)
        return track;

    track.title = json::str(*metadata, "title");
    track.album = json::str(*metadata, "albumTitle");
    track.is_uploaded = json::boolean(*metadata, "isUploaded") || json::str(*metadata, "isrc").starts_with("UPL");
    std::uint64_t duration{};
    (void)(*metadata)["duration"].get(duration);
    track.duration = static_cast<int>(std::min<std::uint64_t>(duration / 1000, std::numeric_limits<int>::max()));
    if (const auto artists = json::array(*metadata, "artists")) {
        for (const auto artist : *artists) {
            std::string_view text;
            auto name = !artist.get(text) ? std::string{text} : json::str(artist, "name");
            if (!name.empty())
                track.artists.push_back({bounded_id(artist, "id"), std::move(name)});
        }
    } else if (auto name = json::str(*metadata, "artists"); !name.empty()) {
        track.artists.push_back({0, std::move(name)});
    }

    const auto cover = [](auto &search, simdjson::dom::element value, unsigned depth) -> std::string {
        if (depth == 0)
            return {};
        std::string_view candidate;
        if (!value.get(candidate)) {
            const auto url = ada::parse<ada::url_aggregator>(candidate);
            if (url && is_trusted_tidal_url(*url) && url->get_hostname() == "resources.tidal.com" &&
                url->get_username().empty() && url->get_password().empty() && url->get_port().empty())
                return std::string{candidate};
        }
        if (simdjson::dom::array entries; !value.get(entries)) {
            for (const auto entry : entries)
                if (auto found = search(search, entry, depth - 1); !found.empty())
                    return found;
        }
        if (simdjson::dom::object entries; !value.get(entries)) {
            for (const auto entry : entries)
                if (auto found = search(search, entry.value, depth - 1); !found.empty())
                    return found;
        }
        return {};
    };
    for (const auto key : {"images", "cover"}) {
        if (const auto value = json::field(*metadata, key)) {
            if (auto url = cover(cover, *value, 8); !url.empty()) {
                track.cover.push_back({std::move(url)});
                break;
            }
        }
    }
    return track;
}

std::optional<SearchSuggestions> parse_search_suggestions(simdjson::dom::element root)
{
    if (!root.is_object())
        return std::nullopt;

    const auto data = json::array(root, "data");
    if (!data)
        return std::nullopt;
    const auto resource = json::first(*data);
    if (!resource)
        return std::nullopt;

    const IncludedMap included = build_included_map(root);
    SearchSuggestions result;

    if (const auto items = json::array(root, "included")) {
        for (auto item : *items) {
            if (json::str(item, "type") != "searchHistoryEntries")
                continue;
            SearchHistoryEntry entry{json::str(item, "id"), {}};
            if (const auto attributes = json::field(item, "attributes"))
                entry.query = json::str(*attributes, "query");
            result.history.push_back(std::move(entry));
        }
    }

    if (const auto attributes = json::field(*resource, "attributes")) {
        if (const auto suggestions = json::array(*attributes, "suggestions")) {
            for (auto suggestion : *suggestions)
                result.queries.push_back(json::str(suggestion, "query"));
        }
    }

    const auto relationships = json::field(*resource, "relationships");
    if (!relationships)
        return result;
    const auto direct = json::field(*relationships, "directHits");
    if (!direct)
        return result;
    const auto references = json::array(*direct, "data");
    if (!references)
        return result;

    for (auto reference : *references) {
        const std::string type = json::str(reference, "type");
        const auto hit = resolve(included, type, json::str(reference, "id"));
        if (!hit)
            continue;
        if (type == "albums")
            result.direct_hits.push_back(album_card(*hit, included));
        else if (type == "artists")
            result.direct_hits.push_back(artist_card(*hit, included));
        else if (type == "playlists")
            result.direct_hits.push_back(playlist_card(*hit, included));
        else if (type == "videos")
            result.direct_hits.push_back(video_card(*hit, included));
        else if (type == "tracks") {
            result.direct_hits.push_back(track_card(*hit, included));
            result.direct_tracks.push_back(Track::from_v2(*hit, included));
        }
    }

    return result;
}

std::optional<SearchResults> parse_search_results(simdjson::dom::element root)
{
    if (!root.is_object())
        return std::nullopt;

    const auto data = json::array(root, "data");
    if (!data)
        return std::nullopt;
    const auto resource = json::first(*data);
    if (!resource)
        return std::nullopt;

    const IncludedMap included = build_included_map(root);
    SearchResults result;
    result.id = json::str(*resource, "id");

    if (const auto attributes = json::field(*resource, "attributes"))
        result.did_you_mean = json::str(*attributes, "didYouMean");

    const auto relationships = json::field(*resource, "relationships");
    if (!relationships)
        return result;

    const auto references = [&](std::string_view name) -> std::optional<simdjson::dom::array> {
        const auto relation = json::field(*relationships, name);
        if (!relation)
            return std::nullopt;
        return json::array(*relation, "data");
    };

    const auto collect = [&](std::string_view name, CardFactory make) {
        std::vector<MediaCard> cards;
        if (const auto entries = references(name)) {
            for (auto reference : *entries) {
                const auto card = resolve(included, json::str(reference, "type"),
                                          json::str(reference, "id"));
                if (card)
                    cards.push_back(make(*card, included));
            }
        }
        return cards;
    };

    if (const auto tracks = json::field(*relationships, "tracks"))
        if (const auto links = json::field(*tracks, "links"))
            result.tracks_next_cursor = cursor_from_links(*links);

    if (const auto entries = references("tracks")) {
        for (auto reference : *entries) {
            if (json::str(reference, "type") != "tracks")
                continue;
            const auto track = resolve(included, "tracks", json::str(reference, "id"));
            if (track)
                result.tracks.push_back(Track::from_v2(*track, included));
        }
    }

    result.albums = collect("albums", &album_card);
    result.artists = collect("artists", &artist_card);
    result.playlists = collect("playlists", &playlist_card);
    result.videos = collect("videos", &video_card);

    if (const auto entries = references("topHits")) {
        for (auto reference : *entries) {
            const std::string type = json::str(reference, "type");
            CardFactory make = nullptr;
            if (type == "albums")
                make = &album_card;
            else if (type == "artists")
                make = &artist_card;
            else if (type == "playlists")
                make = &playlist_card;
            else
                continue;
            const auto card = resolve(included, type, json::str(reference, "id"));
            if (card) {
                result.top_result = make(*card, included);
                break;
            }
        }
    }

    return result;
}

namespace
{

DynamicLayout module_layout(std::string_view preview_layout)
{
    if (preview_layout == "GRID")
        return DynamicLayout::grid;
    if (preview_layout == "LIST")
        return DynamicLayout::list;
    if (preview_layout == "SHORTCUT" || preview_layout == "COMPACT")
        return DynamicLayout::shortcut;
    return DynamicLayout::unknown;
}

DynamicItem module_item(simdjson::dom::element reference, const IncludedMap &included)
{
    DynamicItem item;

    const std::string type = json::str(reference, "type");
    const auto resource = resolve(included, type, json::str(reference, "id"));
    if (!resource)
        return item;

    if (type == "tracks") {
        item.is_track = true;
        item.track = Track::from_v2(*resource, included);
        return item;
    }

    if (type == "albums")
        item.card = album_card(*resource, included);
    else if (type == "artists")
        item.card = artist_card(*resource, included);
    else if (type == "playlists")
        item.card = playlist_card(*resource, included);
    else if (type == "videos")
        item.card = video_card(*resource, included);

    return item;
}

DynamicModule module_from(simdjson::dom::element resource, const IncludedMap &included)
{
    DynamicModule module;
    module.id = json::str(resource, "id");

    if (const auto attributes = json::field(resource, "attributes")) {
        module.title = json::str(*attributes, "title");
        module.layout = module_layout(json::str(*attributes, "previewLayout"));
        module.view_all_layout = module_layout(json::str(*attributes, "viewAllLayout"));
    }

    const auto relationships = json::field(resource, "relationships");
    if (!relationships)
        return module;

    if (const auto seed = json::field(*relationships, "seedItem")) {
        if (const auto reference = json::field(*seed, "data")) {
            auto item = module_item(*reference, included);
            if (item.is_track) {
                module.seed.id = std::to_string(item.track.id);
                module.seed.kind = MediaCardKind::track;
                module.seed.title = std::move(item.track.title);
                module.seed.cover = std::move(item.track.cover);
                module.seed.is_explicit = item.track.explicit_rating.value_or(false);
            } else {
                module.seed = std::move(item.card);
            }
        }
    }

    const auto relation = json::field(*relationships, "items");
    if (!relation)
        return module;

    if (const auto data = json::array(*relation, "data")) {
        for (auto reference : *data) {
            DynamicItem item = module_item(reference, included);
            if (item.is_track || !item.card.id.empty())
                module.items.push_back(std::move(item));
        }
    }

    if (const auto links = json::field(*relation, "links")) {
        if (const auto meta = json::field(*links, "meta"))
            module.items_next_cursor = json::str(*meta, "nextCursor");
    }

    return module;
}

} // namespace

std::optional<DynamicPage> parse_dynamic_page(simdjson::dom::element root)
{
    if (!root.is_object())
        return std::nullopt;

    const auto data = json::array(root, "data");
    if (!data)
        return std::nullopt;
    const auto resource = json::first(*data);
    if (!resource)
        return std::nullopt;

    const IncludedMap included = build_included_map(root);

    DynamicPage page;
    page.id = json::str(*resource, "id");

    const auto attributes = json::field(*resource, "attributes");
    if (!attributes)
        return std::nullopt;
    page.page_type = json::str(*attributes, "pageType");

    const auto relationships = json::field(*resource, "relationships");
    if (!relationships)
        return page;

    const auto modules = json::field(*relationships, "modules");
    if (!modules)
        return page;

    if (const auto references = json::array(*modules, "data")) {
        for (auto reference : *references) {
            const auto module =
                resolve(included, "dynamicModules", json::str(reference, "id"));
            if (module)
                page.modules.push_back(module_from(*module, included));
        }
    }

    if (const auto links = json::field(*modules, "links")) {
        if (const auto meta = json::field(*links, "meta"))
            page.next_cursor = json::str(*meta, "nextCursor");
    }

    return page;
}

std::optional<DynamicModule> parse_dynamic_module(simdjson::dom::element root)
{
    const auto data = json::field(root, "data");
    if (!data)
        return std::nullopt;

    const IncludedMap included = build_included_map(root);
    return module_from(*data, included);
}

std::optional<DynamicItemsPage> parse_dynamic_items_page(simdjson::dom::element root)
{
    if (!root.is_object())
        return std::nullopt;

    const IncludedMap included = build_included_map(root);
    DynamicItemsPage page;
    if (const auto data = json::array(root, "data")) {
        for (auto reference : *data) {
            DynamicItem item = module_item(reference, included);
            if (item.is_track || !item.card.id.empty())
                page.items.push_back(std::move(item));
        }
    }
    page.next_cursor = next_page_cursor(root);
    return page;
}

std::optional<DynamicModulesPage> parse_dynamic_modules_page(simdjson::dom::element root)
{
    if (!root.is_object())
        return std::nullopt;

    const IncludedMap included = build_included_map(root);
    DynamicModulesPage page;
    if (const auto items = json::array(root, "data")) {
        for (auto reference : *items) {
            if (json::str(reference, "type") != "dynamicModules")
                continue;
            if (const auto module = resolve(included, "dynamicModules", json::str(reference, "id")))
                page.modules.push_back(module_from(*module, included));
        }
    }
    page.next_cursor = next_page_cursor(root);
    return page;
}

std::optional<PurchasesPage> parse_purchases_page(simdjson::dom::element root)
{
    const auto data = json::array(root, "data");
    if (!data)
        return std::nullopt;

    PurchasesPage page;
    for (auto purchase : *data) {
        const auto attributes = json::field(purchase, "attributes");
        const auto relationships = json::field(purchase, "relationships");
        if (!attributes || json::str(*attributes, "status") != "ACTIVE" || !relationships)
            continue;
        const auto subject = json::field(*relationships, "subject");
        if (const auto entry = subject ? json::field(*subject, "data") : std::nullopt) {
            auto id = json::str(*entry, "id");
            if (!id.empty())
                page.subject_ids.push_back(std::move(id));
        }
    }
    page.next_cursor = next_page_cursor(root);
    return page;
}

std::optional<ArtworkUpload> parse_artwork_upload(simdjson::dom::element root)
{
    const auto data = json::field(root, "data");
    if (!data)
        return std::nullopt;

    ArtworkUpload upload;
    upload.id = json::str(*data, "id");
    if (upload.id.empty())
        return std::nullopt;

    const auto attributes = json::field(*data, "attributes");
    if (!attributes)
        return std::nullopt;
    const auto source_file = json::field(*attributes, "sourceFile");
    if (!source_file)
        return std::nullopt;
    const auto upload_link = json::field(*source_file, "uploadLink");
    if (!upload_link)
        return std::nullopt;

    upload.href = json::str(*upload_link, "href");
    if (upload.href.empty())
        return std::nullopt;

    const auto meta = json::field(*upload_link, "meta");
    if (!meta)
        return std::nullopt;
    upload.method = json::str(*meta, "method");
    if (upload.method.empty())
        return std::nullopt;

    if (const auto headers = json::field(*meta, "headers")) {
        simdjson::dom::object object;
        if (headers->get_object().get(object) == simdjson::SUCCESS) {
            for (auto [key, value] : object) {
                std::string_view text;
                if (value.get_string().get(text) == simdjson::SUCCESS)
                    upload.headers.emplace_back(std::string{key}, std::string{text});
            }
        }
    }
    return upload;
}

std::optional<ArtworkStatus> parse_artwork_status(simdjson::dom::element root)
{
    const auto data = json::field(root, "data");
    if (!data)
        return std::nullopt;
    const auto attributes = json::field(*data, "attributes");
    if (!attributes)
        return std::nullopt;
    const auto source_file = json::field(*attributes, "sourceFile");
    if (!source_file)
        return std::nullopt;
    const auto status = json::field(*source_file, "status");
    if (!status)
        return std::nullopt;

    ArtworkStatus result;
    result.technical = json::str(*status, "technicalFileStatus");
    result.moderation = json::str(*status, "moderationFileStatus");
    return result;
}

} // namespace slidal::tidal
