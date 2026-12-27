#pragma once

#include <compare>
#include <optional>
#include <string>
#include <string_view>

namespace slidal::updates
{

enum class Channel { alpha,
                     beta,
                     stable };

struct Version {
    int major{};
    int minor{};
    int patch{};
    Channel channel{Channel::stable};
    int prerelease{};
    auto operator<=>(const Version &) const = default;
};

struct Release {
    Version version;
    std::string notes_markdown;
    std::string page_url;
};

[[nodiscard]] std::optional<Version> parse_version(std::string_view text);
[[nodiscard]] std::string to_string(const Version &version);
[[nodiscard]] std::string format_notes(std::string_view github_markdown);
[[nodiscard]] std::optional<Release> newest_release(std::string_view releases_json, bool include_prereleases);
[[nodiscard]] std::optional<Release> fetch_newest_release(bool include_prereleases);

}
