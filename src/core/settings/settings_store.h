#pragma once

#include "core/tidal/playback.h"
#include "core/audio/equalizer.h"
#include "core/audio/volume_curve.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace slidal
{

enum class ThemeId {
    plum_dark,
    olive_dark,
    espresso_dark,
    graphite_dark,
    cobalt_dark,
    honey_dark,
    linen_light,
    linen_dark,
    cobalt_light,
    forest_dark,
};

enum class VideoQualityTier { best,
                              medium,
                              data_saver };

enum class LoudnessMode { off,
                          track,
                          album };

struct ConnectSettings {
    std::optional<bool> enabled;
    std::string name;
    std::string certificate;
    std::string key;
    int port{};
    std::string addresses;
    bool operator==(const ConnectSettings &) const = default;
};

struct Settings {
    ConnectSettings connect;
    tidal::StreamingQuality streaming_quality{tidal::StreamingQuality::hi_res_lossless};
    VideoQualityTier video_quality{VideoQualityTier::best};
    LoudnessMode normalization_mode{LoudnessMode::album};
    float normalization_target{-16.0f};
    double volume{70.0};
    audio::VolumeCurve volume_curve{audio::VolumeCurve::perceptual};
    audio::EqSettings equalizer;
    ThemeId theme_kind{ThemeId::cobalt_dark};
    bool sidebar_collapsed{false};
    bool window_maximized{false};
    int window_x{0};
    int window_y{0};
    int window_width{0};
    int window_height{0};
    bool autoplay{true};
    bool hardware_acceleration{true};
    bool close_to_tray{false};
    bool show_track_analysis{false};
    bool alphanumeric_keys{false};
    bool automatic_update_checks{true};
    std::string skipped_update;
    std::int64_t update_reminder_at{};
    std::string language{"en"};
    std::string audio_output;
    bool bit_perfect{false};
    bool bit_perfect_strict{false};

    [[nodiscard]] bool window_geometry_valid() const { return window_width > 0 && window_height > 0; }
};

class SettingsStore
{
  public:
    SettingsStore();

    [[nodiscard]] const Settings &get() const { return settings_; }

    void set_streaming_quality(tidal::StreamingQuality quality);
    void set_video_quality(VideoQualityTier quality);
    void set_normalization_mode(LoudnessMode mode);
    void set_normalization_target(float target);
    void set_equalizer(const audio::EqSettings &equalizer);
    void set_connect(ConnectSettings settings);
    void set_volume(double volume);
    void set_volume_curve(audio::VolumeCurve curve, double volume);
    void set_theme_kind(ThemeId kind);
    void set_sidebar_collapsed(bool collapsed);
    void set_autoplay(bool enabled);
    void set_language(std::string_view language);
    void set_bit_perfect(bool enabled, bool strict);
    void set_audio_output(std::string_view output);
    void set_hardware_acceleration(bool enabled);
    void set_close_to_tray(bool enabled);
    void set_show_track_analysis(bool enabled);
    void set_alphanumeric_keys(bool enabled);
    void set_automatic_update_checks(bool enabled);
    void set_skipped_update(std::string_view version);
    void set_update_reminder_at(std::int64_t unix_seconds);
    void set_window_maximized(bool maximized);
    void set_window_geometry(int x, int y, int width, int height);

  private:
    void load();
    void save() const;

    Settings settings_;
    std::filesystem::path path_;
};

} // namespace slidal
