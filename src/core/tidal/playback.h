#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace slidal::tidal
{

enum class AssetPresentation { unknown, full, preview };

struct ResolvedTrack {
    AssetPresentation presentation{AssetPresentation::unknown};
    std::string url;
    std::array<unsigned char, 16> key{};
    std::array<unsigned char, 16> iv{};
    bool encrypted{false};
    int bit_depth{0};
    int sample_rate{0};
    int bitrate{0};
    std::optional<float> track_gain_db;
    std::optional<float> album_gain_db;
    float track_peak{1.0f};
    float album_peak{1.0f};
    std::vector<std::string> dash_segments;
    std::vector<std::uint64_t> dash_segment_starts_ms;
    std::uint64_t dash_duration_ms{0};

    [[nodiscard]] bool is_dash() const { return !dash_segments.empty(); }
};

enum class StreamingQuality { low,
                              high,
                              lossless,
                              hi_res_lossless };

struct ResolvedVideoManifest {
    std::string url;
    bool encrypted{false};
};

[[nodiscard]] std::optional<ResolvedVideoManifest> parse_video_manifest(const std::string &body);

[[nodiscard]] std::optional<std::string> pick_hls_variant(
    const std::string &playlist, std::optional<long> target_bandwidth = {});

[[nodiscard]] std::optional<ResolvedTrack> parse_playback_info(const std::string &body);

[[nodiscard]] std::string_view quality_name(StreamingQuality quality);

[[nodiscard]] std::optional<StreamingQuality> parse_quality(std::string_view name);

[[nodiscard]] std::optional<StreamingQuality> next_quality(StreamingQuality quality);

[[nodiscard]] std::string format_quality(int bit_depth, int sample_rate, int bitrate);

} // namespace slidal::tidal
