#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace slidal::tidal
{

struct ShareLink {
    enum class Kind { Unsupported, Album, Artist, Playlist, PlaylistInvite, Track, Video, Mix };
    Kind kind{Kind::Unsupported};
    std::string id;
};

[[nodiscard]] std::optional<ShareLink> parse_share_link(std::string_view text);

}
