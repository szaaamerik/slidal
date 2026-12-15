#pragma once

#include "app-window.h"
#include "core/media/media_controls.h"
#include "core/playback_status.h"
#include <optional>

namespace slidal
{

class PlayerController;
class SystemMediaController
{
  public:
    SystemMediaController(PlayerController &player, slint::ComponentHandle<AppWindow> window)
        : player_(player), window_(std::move(window))
    {
    }
    void update_media_metadata(const Track &track);
    void thumbnail(const std::string &path);
    void update(const playback::PlaybackStatus &state);
    void position(const playback::PlaybackStatus &state);
    void stopped();
    void reset();
    void notify_seek(std::uint64_t position)
    {
        if (media_controls_)
            media_controls_->notify_seek(position);
    }
    void set_volume(double volume)
    {
        if (media_controls_)
            media_controls_->set_volume(volume);
    }
    void set_navigation(bool next, bool previous)
    {
        if (media_controls_)
            media_controls_->set_navigation(next, previous);
    }

  private:
    void ensure_media_controls();
    void push_media_metadata(std::vector<std::byte> thumbnail);
    PlayerController &player_;
    slint::ComponentHandle<AppWindow> window_;
    std::unique_ptr<media::MediaControls> media_controls_;
    media::MediaMetadata media_metadata_;
    std::optional<media::PlaybackStatus> media_status_;
};

}
