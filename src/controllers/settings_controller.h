#pragma once

#include "app-window.h"
#include "core/settings/settings_store.h"

#include <slint.h>

#include <string_view>

namespace slidal
{

class PlayerController;
class ConnectController;
namespace tidal
{
class TidalClient;
}

class SettingsController
{
  public:
    SettingsController(SettingsStore &settings, PlayerController &player, tidal::TidalClient &client,
                       slint::ComponentHandle<AppWindow> window);

    void open();
    void bind_receiver(ConnectController &receiver);
    void set_quality(StreamingQuality quality);
    void set_video_quality(VideoQuality quality);
    void set_normalization_mode(NormalizationMode mode);
    void set_normalization_target(float target);
    void set_autoplay(bool enabled);
    void set_linear_volume(bool enabled);
    void set_hardware_acceleration(bool enabled);
    void set_launch_at_login(bool enabled);
    void set_theme_kind(ThemeKind kind);
    bool set_language(int index);
    void restore_theme();
    void clear_cover_cache();

  private:
    void publish();

    SettingsStore &settings_;
    PlayerController &player_;
    tidal::TidalClient &client_;
    slint::ComponentHandle<AppWindow> window_;
    slint::Timer receiver_save_timer_;
};

} // namespace slidal
