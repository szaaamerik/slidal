#include "credits.h"

#include "models.h"

#include <algorithm>
#include <format>

namespace slidal::tidal
{

namespace
{

bool read_credits(simdjson::dom::element root, const IncludedMap &included, TrackCredits &track)
{
    const auto data = json::array(root, "data");
    if (!data)
        return false;

    for (auto reference : *data) {
        const auto credit = resolve(included, json::str(reference, "type"), json::str(reference, "id"));
        if (!credit)
            return false;
        const auto attributes = json::field(*credit, "attributes");
        if (!attributes)
            return false;
        auto name = json::str(*attributes, "name");
        if (name.empty())
            return false;
        std::string artist_id;
        if (auto relationships = json::field(*credit, "relationships"))
            if (auto artist = json::field(*relationships, "artist"))
                if (auto data = json::field(*artist, "data"); data && json::str(*data, "type") == "artists")
                    artist_id = json::str(*data, "id");
        track.credits.push_back({std::move(name), json::str(*attributes, "role"), std::move(artist_id)});
    }

    track.next_cursor = next_page_cursor(root);
    return true;
}

std::vector<ArtworkFile> image_files(std::string image_id)
{
    std::vector<ArtworkFile> files;
    if (image_id.empty())
        return files;
    std::ranges::replace(image_id, '-', '/');
    for (const int size : {80, 160, 320, 640, 1280})
        files.push_back({std::format("https://resources.tidal.com/images/{}/{}x{}.jpg", image_id, size, size), size});
    return files;
}

Track contribution_track(simdjson::dom::element item, bool video)
{
    Track track;
    track.id = static_cast<int>(json::integer(item, "id"));
    track.title = json::str(item, "title");
    track.version = json::str(item, "version");
    track.duration = static_cast<int>(json::integer(item, "duration"));
    track.bpm = static_cast<int>(json::integer(item, "bpm"));
    track.explicit_rating = json::boolean(item, "explicit");
    track.purchase_only = json::boolean(item, "payToStream");
    track.is_uploaded = json::boolean(item, "upload");
    track.is_video = video;

    if (const auto artists = json::array(item, "artists"))
        for (auto artist : *artists)
            track.artists.push_back({static_cast<int>(json::integer(artist, "id")), json::str(artist, "name")});

    if (const auto modes = json::array(item, "audioModes"))
        for (auto entry : *modes)
            if (std::string_view mode; entry.get_string().get(mode) == simdjson::SUCCESS && mode == "DOLBY_ATMOS")
                track.is_dolby_atmos = true;

    if (const auto album = json::field(item, "album"); album && album->is_object()) {
        track.album = json::str(*album, "title");
        track.album_id = static_cast<int>(json::integer(*album, "id"));
        track.cover = image_files(json::str(*album, "cover"));
    }
    if (track.cover.empty())
        track.cover = image_files(json::str(item, "imageId"));
    return track;
}

std::optional<ContributionPage> read_contributions(simdjson::dom::element list)
{
    const auto items = json::array(list, "items");
    if (!items)
        return std::nullopt;

    ContributionPage page;
    page.offset = static_cast<int>(json::integer(list, "offset"));
    page.total = static_cast<int>(json::integer(list, "totalNumberOfItems"));
    for (auto entry : *items) {
        ++page.received;
        const auto item = json::field(entry, "item");
        if (!item || !item->is_object())
            continue;

        ContributionTrack contribution;
        contribution.track = contribution_track(*item, json::str(entry, "type") == "video");
        if (contribution.track.id <= 0)
            continue;

        if (const auto roles = json::array(entry, "roles")) {
            for (auto role : *roles) {
                if (const auto name = json::str(role, "name"); !name.empty()) {
                    if (!contribution.roles.empty())
                        contribution.roles += ", ";
                    contribution.roles += name;
                }
                contribution.categories.push_back(static_cast<int>(json::integer(role, "categoryId")));
            }
        }
        page.tracks.push_back(std::move(contribution));
    }
    return page;
}

}

std::optional<ContributionPage> parse_contribution_page(simdjson::dom::element root)
{
    return read_contributions(root);
}

std::optional<ContributorPage> parse_contributor_page(simdjson::dom::element root)
{
    const auto rows = json::array(root, "rows");
    if (!rows)
        return std::nullopt;

    ContributorPage page;
    bool listed = false;
    for (auto row : *rows) {
        const auto modules = json::array(row, "modules");
        if (!modules)
            continue;
        for (auto module : *modules) {
            const auto type = json::str(module, "type");
            if (type == "CONTRIBUTOR_HEADER") {
                if (const auto artist = json::field(module, "artist"))
                    page.artist_name = json::str(*artist, "name");
            } else if (type == "ITEM_LIST_WITH_ROLES") {
                const auto list = json::field(module, "pagedList");
                if (!list)
                    return std::nullopt;
                auto first = read_contributions(*list);
                if (!first)
                    return std::nullopt;
                page.first = std::move(*first);
                page.data_path = json::str(*list, "dataApiPath");
                if (const auto categories = json::array(module, "roleCategories"))
                    for (auto category : *categories)
                        page.categories.push_back({static_cast<int>(json::integer(category, "categoryId")),
                                                   json::str(category, "category")});
                listed = true;
            }
        }
    }
    if (!listed && page.artist_name.empty())
        return std::nullopt;
    return page;
}

std::optional<TrackCredits> parse_track_credits(simdjson::dom::element root)
{
    TrackCredits track;
    if (!read_credits(root, build_included_map(root), track))
        return std::nullopt;
    return track;
}

std::optional<CreditsPage> parse_album_credits(simdjson::dom::element root)
{
    const auto data = json::array(root, "data");
    if (!data)
        return std::nullopt;

    CreditsPage page;
    const auto included = build_included_map(root);
    for (auto reference : *data) {
        if (json::str(reference, "type") != "tracks")
            continue;

        TrackCredits track;
        track.id = json::str(reference, "id");
        const auto resource = resolve(included, "tracks", track.id);
        if (!resource)
            return std::nullopt;

        if (const auto meta = json::field(reference, "meta")) {
            track.disc = static_cast<int>(json::integer(*meta, "volumeNumber"));
            track.number = static_cast<int>(json::integer(*meta, "trackNumber"));
        }
        if (const auto attributes = json::field(*resource, "attributes"))
            track.title = json::str(*attributes, "title", "Track");

        if (const auto relationships = json::field(*resource, "relationships")) {
            if (const auto credits = json::field(*relationships, "credits")) {
                if (!read_credits(*credits, included, track))
                    return std::nullopt;
            }
        }
        page.tracks.push_back(std::move(track));
    }

    page.next_cursor = next_page_cursor(root);
    return page;
}

}
