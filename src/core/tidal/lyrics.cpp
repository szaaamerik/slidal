#include "lyrics.h"

#include "models.h"

#include <algorithm>

namespace slidal::tidal
{

namespace
{

std::optional<std::int64_t> parse_all_digits(std::string_view text)
{
    if (text.empty())
        return std::nullopt;
    std::int64_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9')
            return std::nullopt;
        value = value * 10 + (c - '0');
    }
    return value;
}

std::optional<std::int64_t> parse_stamp(std::string_view tag)
{
    const std::size_t colon = tag.find(':');
    if (colon == std::string_view::npos)
        return std::nullopt;
    const auto minutes = parse_all_digits(tag.substr(0, colon));
    if (!minutes)
        return std::nullopt;
    const std::size_t dot = tag.find('.', colon);
    const std::string_view seconds_text = dot == std::string_view::npos
                                              ? tag.substr(colon + 1)
                                              : tag.substr(colon + 1, dot - colon - 1);
    if (seconds_text.size() != 2)
        return std::nullopt;
    const auto seconds = parse_all_digits(seconds_text);
    if (!seconds)
        return std::nullopt;
    std::int64_t fraction = 0;
    if (dot != std::string_view::npos) {
        const std::string_view fraction_text = tag.substr(dot + 1);
        const auto value = parse_all_digits(fraction_text);
        if (!value || fraction_text.empty() || fraction_text.size() > 3)
            return std::nullopt;
        fraction = *value;
        for (std::size_t i = fraction_text.size(); i < 3; ++i)
            fraction *= 10;
    }
    return (*minutes * 60 + *seconds) * 1000 + fraction;
}

std::string_view trim_spaces(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r'))
        text.remove_suffix(1);
    return text;
}

} // namespace

std::vector<LyricLine> parse_lrc(std::string_view lrc_text)
{
    std::vector<LyricLine> lines;
    std::size_t pos = 0;
    while (pos < lrc_text.size()) {
        const std::size_t end = lrc_text.find('\n', pos);
        const std::string_view raw = lrc_text.substr(pos, end == std::string_view::npos
                                                              ? std::string_view::npos
                                                              : end - pos);
        pos = end == std::string_view::npos ? lrc_text.size() : end + 1;

        std::string_view text = raw;
        std::vector<std::int64_t> stamps;
        while (!text.empty() && text.front() == '[') {
            const std::size_t close = text.find(']');
            if (close == std::string_view::npos)
                break;
            const auto stamp = parse_stamp(text.substr(1, close - 1));
            if (!stamp)
                break;
            stamps.push_back(*stamp);
            text.remove_prefix(close + 1);
        }

        if (stamps.empty())
            continue;
        text = trim_spaces(text);
        if (text.empty()) {
            lines.push_back(LyricLine{stamps.front(), {}, true});
            continue;
        }
        for (const std::int64_t stamp : stamps)
            lines.push_back(LyricLine{stamp, std::string{text}, false});
    }
    std::sort(lines.begin(), lines.end(),
              [](const LyricLine &a, const LyricLine &b) { return a.time_ms < b.time_ms; });
    return lines;
}

bool matches_stereo_lyrics_track(const Track &source, const Track &candidate)
{
    return candidate.id > 0 && candidate.id != source.id && !candidate.is_dolby_atmos &&
           !candidate.is_video && source.duration > 0 && source.explicit_rating.has_value() &&
           source.title == candidate.title && source.version == candidate.version &&
           source.duration == candidate.duration && source.explicit_rating == candidate.explicit_rating &&
           !source.artists.empty() && std::ranges::is_permutation(
               source.artists, candidate.artists,
               [](const TrackArtist &a, const TrackArtist &b) { return a.id > 0 && a.id == b.id; });
}

Lyrics parse_lyrics_response(simdjson::dom::element root)
{
    Lyrics lyrics;
    simdjson::dom::element included;
    if (root["included"].get(included) != simdjson::SUCCESS)
        return lyrics;
    for (simdjson::dom::element entry : included) {
        std::string_view type;
        if (entry["type"].get_string().get(type) != simdjson::SUCCESS || type != "lyrics")
            continue;
        std::string_view lrc_text;
        if (entry["attributes"]["lrcText"].get_string().get(lrc_text) == simdjson::SUCCESS && !lrc_text.empty())
            lyrics.lines = parse_lrc(lrc_text);
        std::string_view direction;
        if (entry["attributes"]["direction"].get_string().get(direction) == simdjson::SUCCESS && direction == "RIGHT_TO_LEFT")
            lyrics.right_to_left = true;
        break;
    }
    return lyrics;
}

} // namespace slidal::tidal
