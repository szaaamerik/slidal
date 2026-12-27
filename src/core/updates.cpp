#include "updates.h"

#include <cpr/cpr.h>
#include <simdjson.h>

#include <charconv>
#include <format>
#include <system_error>

namespace slidal::updates
{

namespace
{

// One page on purpose: 100 releases is the API maximum, and publishing keeps only three nightlies.
constexpr auto k_releases_api = "https://api.github.com/repos/szaaamerik/slidal/releases?per_page=100";
// StyledText draws paragraphs with no space between them.
constexpr std::string_view k_paragraph_gap = "\n&nbsp;\n\n";
constexpr std::string_view k_releases_page = "https://github.com/szaaamerik/slidal/releases";

bool consume(std::string_view &text, std::string_view prefix)
{
    if (!text.starts_with(prefix))
        return false;
    text.remove_prefix(prefix.size());
    return true;
}

bool consume_number(std::string_view &text, int &value)
{
    if (text.empty() || text.front() == '-')
        return false;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{})
        return false;
    text.remove_prefix(static_cast<std::size_t>(end - text.data()));
    return true;
}

void append_with_links(std::string &out, std::string_view line)
{
    constexpr std::string_view scheme = "https://";
    while (!line.empty()) {
        const auto start = line.find(scheme);
        const bool bare = start != std::string_view::npos && (start == 0 || line[start - 1] == ' ');
        if (!bare) {
            const auto length = start == std::string_view::npos ? line.size() : start + scheme.size();
            out += line.substr(0, length);
            line.remove_prefix(length);
            continue;
        }
        out += line.substr(0, start);
        line.remove_prefix(start);
        const auto url = line.substr(0, line.find(' '));
        const auto label = url.substr(url.rfind('/') + 1);
        const bool numbered = url.find("/pull/") != std::string_view::npos || url.find("/issues/") != std::string_view::npos;
        out += std::format("[{}{}]({})", numbered ? "#" : "", label.empty() ? url : label, url);
        line.remove_prefix(url.size());
    }
}

}

std::optional<Version> parse_version(std::string_view text)
{
    Version version;
    consume(text, "v");
    if (!consume_number(text, version.major) || !consume(text, ".") ||
        !consume_number(text, version.minor) || !consume(text, ".") ||
        !consume_number(text, version.patch))
        return std::nullopt;
    if (text.empty())
        return version;

    if (consume(text, "-alpha."))
        version.channel = Channel::alpha;
    else if (consume(text, "-beta."))
        version.channel = Channel::beta;
    else
        return std::nullopt;
    if (!consume_number(text, version.prerelease) || !text.empty())
        return std::nullopt;
    return version;
}

std::string to_string(const Version &version)
{
    auto text = std::format("{}.{}.{}", version.major, version.minor, version.patch);
    if (version.channel != Channel::stable)
        text += std::format("-{}.{}", version.channel == Channel::alpha ? "alpha" : "beta", version.prerelease);
    return text;
}

std::string format_notes(std::string_view github_markdown)
{
    // publish-release.sh opens every release with download instructions that make no sense inside the app.
    if (github_markdown.starts_with("Windows and Linux x64 build from")) {
        const auto heading = github_markdown.find("\n#");
        github_markdown = heading == std::string_view::npos ? std::string_view{} : github_markdown.substr(heading + 1);
    }

    std::string notes;
    while (!github_markdown.empty()) {
        const auto end = github_markdown.find('\n');
        auto line = github_markdown.substr(0, end);
        github_markdown.remove_prefix(end == std::string_view::npos ? github_markdown.size() : end + 1);
        if (line.ends_with('\r'))
            line.remove_suffix(1);
        if (line.starts_with("<!--"))
            continue;
        if (line.empty()) {
            if (!notes.empty() && !notes.ends_with(k_paragraph_gap))
                notes += k_paragraph_gap;
            continue;
        }

        const auto level = line.find_first_not_of('#');
        if (level != 0 && level != std::string_view::npos && line[level] == ' ')
            notes += std::format("**{}**", line.substr(level + 1));
        else
            append_with_links(notes, line);
        notes += '\n';
    }
    return notes;
}

std::optional<Release> newest_release(std::string_view releases_json, bool include_prereleases)
{
    simdjson::dom::parser parser;
    simdjson::dom::array releases;
    if (parser.parse(releases_json.data(), releases_json.size()).get(releases) != simdjson::SUCCESS)
        return std::nullopt;

    std::optional<Version> newest;
    simdjson::dom::element newest_json;
    for (const auto release : releases) {
        std::string_view tag;
        if (release["tag_name"].get(tag) != simdjson::SUCCESS)
            continue;
        const auto version = parse_version(tag);
        if (!version || (version->channel != Channel::stable && !include_prereleases))
            continue;
        if (!newest || *version > *newest) {
            newest = version;
            newest_json = release;
        }
    }
    if (!newest)
        return std::nullopt;

    Release result{.version = *newest,
                   .page_url = std::format("{}/tag/v{}", k_releases_page, to_string(*newest))};
    std::string_view body;
    if (newest_json["body"].get(body) == simdjson::SUCCESS)
        result.notes_markdown = format_notes(body);
    return result;
}

std::optional<Release> fetch_newest_release(bool include_prereleases)
{
    const auto response = cpr::Get(cpr::Url{k_releases_api},
                                   cpr::Header{{"Accept", "application/vnd.github+json"}, {"User-Agent", "slidal"}},
                                   cpr::ConnectTimeout{10000}, cpr::Timeout{20000});
    if (response.status_code != 200)
        return std::nullopt;
    return newest_release(response.text, include_prereleases);
}

}
