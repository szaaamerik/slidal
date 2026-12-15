#pragma once

#include <simdjson.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace slidal::tidal
{

struct Track;

struct LyricLine {
    std::int64_t time_ms{0};
    std::string text;
    bool is_gap{false};
};

struct Lyrics {
    bool right_to_left{false};
    std::vector<LyricLine> lines;
};

[[nodiscard]] std::vector<LyricLine> parse_lrc(std::string_view lrc_text);
[[nodiscard]] bool matches_stereo_lyrics_track(const Track &source, const Track &candidate);
[[nodiscard]] Lyrics parse_lyrics_response(simdjson::dom::element root);

} // namespace slidal::tidal
