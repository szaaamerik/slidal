#include "share_link.h"

#include "../uuid.h"

#include <ada.h>
#include <algorithm>
#include <charconv>
#include <utility>

namespace slidal::tidal
{
namespace
{

bool is_catalog_id(std::string_view id)
{
    int number{};
    const auto end = id.data() + id.size();
    const auto result = std::from_chars(id.data(), end, number);
    return result.ec == std::errc{} && result.ptr == end && number > 0;
}

}

std::optional<ShareLink> parse_share_link(std::string_view text)
{
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos)
        return std::nullopt;
    text = text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
    if (text.find_first_of(" \t\r\n\\") != std::string_view::npos)
        return std::nullopt;
    const auto url = ada::parse<ada::url_aggregator>(text);
    if (!url || (url->get_hostname() != "tidal.com" && url->get_hostname() != "listen.tidal.com"))
        return std::nullopt;
    if (url->get_protocol() != "https:" || !url->get_port().empty()
        || !url->get_username().empty() || !url->get_password().empty())
        return ShareLink{};

    auto path = url->get_pathname();
    if (path.starts_with("/browse/"))
        path.remove_prefix(7);
    if (path.empty() || path == "/")
        return ShareLink{};
    path.remove_prefix(1);
    if (path.ends_with('/'))
        path.remove_suffix(1);
    const auto separator = path.find('/');
    if (separator == std::string_view::npos)
        return ShareLink{};
    const auto resource = path.substr(0, separator);
    auto id = path.substr(separator + 1);
    if ((resource == "album" || resource == "artist" || resource == "track") && id.ends_with("/u"))
        id.remove_suffix(2);

    using Kind = ShareLink::Kind;
    if (resource == "album") {
        const auto track_separator = id.find("/track/");
        if (track_separator != std::string_view::npos && is_catalog_id(id.substr(0, track_separator))) {
            const auto track_id = id.substr(track_separator + 7);
            if (is_catalog_id(track_id))
                return ShareLink{Kind::Track, std::string{track_id}};
        }
    }
    if (resource == "playlist" && is_uuid(id))
        return ShareLink{Kind::Playlist, std::string{id}};
    if (resource == "playlist" && id.ends_with("/invite") && is_uuid(id.substr(0, id.size() - 7))) {
        const auto code = ada::url_search_params{url->get_search()}.get("code");
        return code && is_uuid(*code) ? ShareLink{Kind::PlaylistInvite, std::string{*code}} : ShareLink{};
    }
    if (resource == "mix" && !id.empty() && std::ranges::all_of(id, [](char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_';
    }))
        return ShareLink{Kind::Mix, std::string{id}};

    if (is_catalog_id(id)) {
        constexpr std::pair<std::string_view, Kind> resources[]{
            {"album", Kind::Album}, {"artist", Kind::Artist},
            {"track", Kind::Track}, {"video", Kind::Video},
        };
        for (const auto &[name, kind] : resources) {
            if (resource == name)
                return ShareLink{kind, std::string{id}};
        }
    }
    return ShareLink{};
}

}
