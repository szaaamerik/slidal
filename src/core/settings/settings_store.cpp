#include "settings_store.h"

#include "languages.h"

#include "core/app_paths.h"
#include "core/tidal/json.h"

#include <simdjson.h>

#include <algorithm>
#include <filesystem>
#include <utility>
#include <fstream>
#include <optional>
#include <sstream>

namespace slidal
{

namespace
{

constexpr std::string_view k_version = "1";

std::string_view theme_id_name(ThemeId id)
{
    switch (id) {
    case ThemeId::plum_dark:
        return "plum-dark";
    case ThemeId::olive_dark:
        return "olive-dark";
    case ThemeId::espresso_dark:
        return "espresso-dark";
    case ThemeId::graphite_dark:
        return "graphite-dark";
    case ThemeId::cobalt_dark:
        return "cobalt-dark";
    case ThemeId::honey_dark:
        return "honey-dark";
    case ThemeId::linen_light:
        return "linen-light";
    case ThemeId::linen_dark:
        return "linen-dark";
    case ThemeId::cobalt_light:
        return "cobalt-light";
    case ThemeId::forest_dark:
        return "forest-dark";
    }
    return "cobalt-dark";
}

std::string_view video_quality_name(VideoQualityTier quality)
{
    switch (quality) {
    case VideoQualityTier::best:
        return "best";
    case VideoQualityTier::medium:
        return "medium";
    case VideoQualityTier::data_saver:
        return "data-saver";
    }
    return "best";
}

std::optional<VideoQualityTier> parse_video_quality(std::string_view name)
{
    if (name == "best")
        return VideoQualityTier::best;
    if (name == "medium")
        return VideoQualityTier::medium;
    if (name == "data-saver")
        return VideoQualityTier::data_saver;
    return std::nullopt;
}

std::string_view loudness_mode_name(LoudnessMode mode)
{
    switch (mode) {
    case LoudnessMode::off:
        return "off";
    case LoudnessMode::track:
        return "track";
    case LoudnessMode::album:
        return "album";
    }
    return "album";
}

std::optional<LoudnessMode> parse_normalization_mode(std::string_view name)
{
    if (name == "off")
        return LoudnessMode::off;
    if (name == "track")
        return LoudnessMode::track;
    if (name == "album")
        return LoudnessMode::album;
    return std::nullopt;
}

std::optional<ThemeId> parse_theme_id(std::string_view name)
{
    if (name == "plum-dark")
        return ThemeId::plum_dark;
    if (name == "olive-dark")
        return ThemeId::olive_dark;
    if (name == "espresso-dark")
        return ThemeId::espresso_dark;
    if (name == "graphite-dark")
        return ThemeId::graphite_dark;
    if (name == "cobalt-dark")
        return ThemeId::cobalt_dark;
    if (name == "honey-dark")
        return ThemeId::honey_dark;
    if (name == "linen-light")
        return ThemeId::linen_light;
    if (name == "linen-dark")
        return ThemeId::linen_dark;
    if (name == "cobalt-light")
        return ThemeId::cobalt_light;
    if (name == "forest-dark")
        return ThemeId::forest_dark;
    return std::nullopt;
}

std::string read_file(const std::filesystem::path &path)
{
    std::ifstream stream(path, std::ios::binary);
    if (!stream)
        return {};
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    return buffer.str();
}

} // namespace

SettingsStore::SettingsStore() : path_(settings_file())
{
    if (path_.empty())
        return;
    std::error_code ec;
    std::filesystem::create_directories(path_.parent_path(), ec);
    load();
}

void SettingsStore::load()
{
    if (path_.empty())
        return;

    const std::string body = read_file(path_);
    if (body.empty())
        return;

    simdjson::dom::parser parser;
    simdjson::dom::element root;
    if (parser.parse(body).get(root) != simdjson::SUCCESS)
        return;

    const auto quality = tidal::json::str(root, "streaming_quality");
    if (const auto parsed = tidal::parse_quality(quality))
        settings_.streaming_quality = *parsed;

    const auto video_quality = tidal::json::str(root, "video_quality");
    if (const auto parsed = parse_video_quality(video_quality))
        settings_.video_quality = *parsed;

    const auto normalization_mode = tidal::json::str(root, "normalization_mode");
    if (const auto parsed = parse_normalization_mode(normalization_mode))
        settings_.normalization_mode = *parsed;

    const auto normalization_target = tidal::json::real(root, "normalization_target", -16.0);
    if (normalization_target >= -60.0 && normalization_target <= 0.0)
        settings_.normalization_target = static_cast<float>(normalization_target);

    auto &eq = settings_.equalizer;
    const double preamp = tidal::json::real(root, "eq_preamp_db");
    if (preamp >= -24 && preamp <= 0)
        eq.preamp_db = preamp;
    if (auto bands = tidal::json::array(root, "eq_bands")) {
        for (auto row : *bands) {
            if (eq.bands.size() == audio::EqSettings::max_bands)
                break;
            audio::EqBand band;
            int64_t shape{}, slope{};
            if (row["shape"].get_int64().get(shape) || shape < 0 || shape > 4 ||
                row["slope"].get_int64().get(slope) || slope < 6 || slope > 96 || slope % 6)
                continue;
            band.shape = static_cast<audio::EqShape>(shape);
            band.slope = static_cast<int>(slope);
            band.hz = tidal::json::real(row, "hz");
            band.gain_db = tidal::json::real(row, "gain_db");
            band.q = tidal::json::real(row, "q");
            band.bypassed = tidal::json::boolean(row, "bypassed");
            if (band.hz >= 20 && band.hz <= 20000 && band.q >= 0.1 && band.q <= 12 &&
                band.gain_db >= -12 && band.gain_db <= 12)
                eq.bands.push_back(band);
        }
    }

    const auto volume = tidal::json::real(root, "volume", -1.0);
    if (volume >= 0.0 && volume <= 100.0)
        settings_.volume = volume;
    if (tidal::json::boolean(root, "linear_volume"))
        settings_.volume_curve = audio::VolumeCurve::linear;

    const auto theme_kind = tidal::json::str(root, "theme_kind");
    if (const auto parsed = parse_theme_id(theme_kind))
        settings_.theme_kind = *parsed;

    const auto sidebar_collapsed = tidal::json::integer(root, "sidebar_collapsed", -1);
    if (sidebar_collapsed >= 0)
        settings_.sidebar_collapsed = sidebar_collapsed != 0;

    const auto window_maximized = tidal::json::integer(root, "window_maximized", -1);
    if (window_maximized >= 0)
        settings_.window_maximized = window_maximized != 0;

    const auto autoplay = tidal::json::integer(root, "autoplay", -1);
    if (autoplay >= 0)
        settings_.autoplay = autoplay != 0;

    settings_.hardware_acceleration = tidal::json::integer(root, "hardware_acceleration", 1) != 0;
    settings_.close_to_tray = tidal::json::integer(root, "close_to_tray", 0) != 0;

    settings_.show_track_analysis = tidal::json::boolean(root, "show_track_analysis");
    settings_.alphanumeric_keys = tidal::json::boolean(root, "alphanumeric_keys");
    settings_.automatic_update_checks = tidal::json::integer(root, "automatic_update_checks", 1) != 0;
    settings_.skipped_update = tidal::json::str(root, "skipped_update");
    settings_.update_reminder_at = tidal::json::integer(root, "update_reminder_at", 0);

    settings_.language = k_languages[language_index(tidal::json::str(root, "language"))].id;
    settings_.bit_perfect = tidal::json::integer(root, "bit_perfect", 0) != 0;
    settings_.bit_perfect_strict = tidal::json::integer(root, "bit_perfect_strict", 0) != 0;
    settings_.audio_output = tidal::json::str(root, "audio_output");
    const auto connect_enabled = tidal::json::integer(root, "connect_enabled", -1);
    if (connect_enabled >= 0)
        settings_.connect.enabled = connect_enabled != 0;
    settings_.connect.name = tidal::json::str(root, "connect_name");
    settings_.connect.certificate = tidal::json::str(root, "connect_certificate");
    settings_.connect.key = tidal::json::str(root, "connect_key");
    settings_.connect.port = static_cast<int>(std::clamp(tidal::json::integer(root, "connect_port", 0),
                                                           std::int64_t{0}, std::int64_t{65535}));
    settings_.connect.addresses = tidal::json::str(root, "connect_addresses");

    const auto window_x = tidal::json::integer(root, "window_x", 0);
    const auto window_y = tidal::json::integer(root, "window_y", 0);
    const auto window_width = tidal::json::integer(root, "window_width", 0);
    const auto window_height = tidal::json::integer(root, "window_height", 0);
    if (window_width > 0 && window_height > 0) {
        settings_.window_x = static_cast<int>(window_x);
        settings_.window_y = static_cast<int>(window_y);
        settings_.window_width = static_cast<int>(window_width);
        settings_.window_height = static_cast<int>(window_height);
    }
}

void SettingsStore::save() const
{
    if (path_.empty())
        return;

    const auto body = tidal::json::emit([&](tidal::json::Writer &w) {
        w.kv("version", k_version);
        w.kv("streaming_quality", tidal::quality_name(settings_.streaming_quality));
        w.kv("video_quality", video_quality_name(settings_.video_quality));
        w.kv("normalization_mode", loudness_mode_name(settings_.normalization_mode));
        w.kv("normalization_target", settings_.normalization_target);
        w.kv("eq_preamp_db", settings_.equalizer.preamp_db);
        w.arr("eq_bands", [&](tidal::json::Writer &bands) {
            for (const auto &band : settings_.equalizer.bands) {
                bands.obj_item([&](tidal::json::Writer &row) {
                    row.kv("shape", static_cast<int>(band.shape));
                    row.kv("hz", band.hz);
                    row.kv("gain_db", band.gain_db);
                    row.kv("q", band.q);
                    row.kv("slope", band.slope);
                    row.kv("bypassed", band.bypassed);
                });
            }
        });
        w.kv("volume", settings_.volume);
        w.kv("linear_volume", settings_.volume_curve == audio::VolumeCurve::linear);
        w.kv("theme_kind", theme_id_name(settings_.theme_kind));
        w.kv("sidebar_collapsed", settings_.sidebar_collapsed ? 1 : 0);
        w.kv("window_maximized", settings_.window_maximized ? 1 : 0);
        w.kv("autoplay", settings_.autoplay ? 1 : 0);
        w.kv("show_track_analysis", settings_.show_track_analysis);
        w.kv("alphanumeric_keys", settings_.alphanumeric_keys);
        w.kv("automatic_update_checks", settings_.automatic_update_checks ? 1 : 0);
        w.kv("skipped_update", settings_.skipped_update);
        w.kv("update_reminder_at", settings_.update_reminder_at);
        w.kv("language", settings_.language);
        w.kv("audio_output", settings_.audio_output);
        if (settings_.connect.enabled)
            w.kv("connect_enabled", *settings_.connect.enabled ? 1 : 0);
        w.kv("connect_name", settings_.connect.name);
        w.kv("connect_certificate", settings_.connect.certificate);
        w.kv("connect_key", settings_.connect.key);
        w.kv("connect_port", settings_.connect.port);
        w.kv("connect_addresses", settings_.connect.addresses);
        w.kv("bit_perfect", settings_.bit_perfect ? 1 : 0);
        w.kv("bit_perfect_strict", settings_.bit_perfect_strict ? 1 : 0);
        w.kv("hardware_acceleration", settings_.hardware_acceleration ? 1 : 0);
        w.kv("close_to_tray", settings_.close_to_tray ? 1 : 0);
        if (settings_.window_geometry_valid()) {
            w.kv("window_x", settings_.window_x);
            w.kv("window_y", settings_.window_y);
            w.kv("window_width", settings_.window_width);
            w.kv("window_height", settings_.window_height);
        }
    });

    const std::filesystem::path tmp = path_.string() + ".tmp";
    {
        std::ofstream stream(tmp, std::ios::binary | std::ios::trunc);
        if (!stream)
            return;
        stream.write(body.data(), static_cast<std::streamsize>(body.size()));
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path_, ec);
    if (ec)
        std::filesystem::remove(tmp, ec);
}

void SettingsStore::set_streaming_quality(tidal::StreamingQuality quality)
{
    if (quality == settings_.streaming_quality)
        return;
    settings_.streaming_quality = quality;
    save();
}

void SettingsStore::set_video_quality(VideoQualityTier quality)
{
    if (quality == settings_.video_quality)
        return;
    settings_.video_quality = quality;
    save();
}

void SettingsStore::set_normalization_mode(LoudnessMode mode)
{
    if (mode == settings_.normalization_mode)
        return;
    settings_.normalization_mode = mode;
    save();
}

void SettingsStore::set_normalization_target(float target)
{
    if (target < -60.0f || target > 0.0f || target == settings_.normalization_target)
        return;
    settings_.normalization_target = target;
    save();
}

void SettingsStore::set_equalizer(const audio::EqSettings &equalizer)
{
    if (settings_.equalizer == equalizer)
        return;
    settings_.equalizer = equalizer;
    save();
}

void SettingsStore::set_volume(double volume)
{
    set_volume_curve(settings_.volume_curve, volume);
}

void SettingsStore::set_volume_curve(audio::VolumeCurve curve, double volume)
{
    if (volume < 0.0 || volume > 100.0 || (curve == settings_.volume_curve && volume == settings_.volume))
        return;
    settings_.volume_curve = curve;
    settings_.volume = volume;
    save();
}

void SettingsStore::set_theme_kind(ThemeId kind)
{
    if (kind == settings_.theme_kind)
        return;
    settings_.theme_kind = kind;
    save();
}

void SettingsStore::set_sidebar_collapsed(bool collapsed)
{
    if (collapsed == settings_.sidebar_collapsed)
        return;
    settings_.sidebar_collapsed = collapsed;
    save();
}

void SettingsStore::set_autoplay(bool enabled)
{
    if (enabled == settings_.autoplay)
        return;
    settings_.autoplay = enabled;
    save();
}

void SettingsStore::set_language(std::string_view language)
{
    if (language == settings_.language)
        return;
    settings_.language = language;
    save();
}

void SettingsStore::set_bit_perfect(bool enabled, bool strict)
{
    if (settings_.bit_perfect == enabled && settings_.bit_perfect_strict == strict)
        return;
    settings_.bit_perfect = enabled;
    settings_.bit_perfect_strict = strict;
    save();
}

void SettingsStore::set_connect(ConnectSettings settings)
{
    settings_.connect = std::move(settings);
    save();
}

void SettingsStore::set_audio_output(std::string_view output)
{
    if (settings_.audio_output == output)
        return;
    settings_.audio_output = output;
    save();
}

void SettingsStore::set_hardware_acceleration(bool enabled)
{
    if (enabled == settings_.hardware_acceleration)
        return;
    settings_.hardware_acceleration = enabled;
    save();
}

void SettingsStore::set_close_to_tray(bool enabled)
{
    if (enabled == settings_.close_to_tray)
        return;
    settings_.close_to_tray = enabled;
    save();
}

void SettingsStore::set_show_track_analysis(bool enabled)
{
    if (enabled == settings_.show_track_analysis)
        return;
    settings_.show_track_analysis = enabled;
    save();
}

void SettingsStore::set_alphanumeric_keys(bool enabled)
{
    if (enabled == settings_.alphanumeric_keys)
        return;
    settings_.alphanumeric_keys = enabled;
    save();
}

void SettingsStore::set_automatic_update_checks(bool enabled)
{
    if (enabled == settings_.automatic_update_checks)
        return;
    settings_.automatic_update_checks = enabled;
    save();
}

void SettingsStore::set_skipped_update(std::string_view version)
{
    if (version == settings_.skipped_update)
        return;
    settings_.skipped_update = version;
    save();
}

void SettingsStore::set_update_reminder_at(std::int64_t unix_seconds)
{
    if (unix_seconds == settings_.update_reminder_at)
        return;
    settings_.update_reminder_at = unix_seconds;
    save();
}

void SettingsStore::set_window_maximized(bool maximized)
{
    if (maximized == settings_.window_maximized)
        return;
    settings_.window_maximized = maximized;
    save();
}

void SettingsStore::set_window_geometry(int x, int y, int width, int height)
{
    if (width <= 0 || height <= 0)
        return;
    if (x == settings_.window_x && y == settings_.window_y && width == settings_.window_width && height == settings_.window_height && !settings_.window_maximized)
        return;
    settings_.window_x = x;
    settings_.window_y = y;
    settings_.window_width = width;
    settings_.window_height = height;
    settings_.window_maximized = false;
    save();
}

} // namespace slidal
