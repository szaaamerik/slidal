#pragma once

#include "playback_start.h"
#include <functional>
#include "core/video/video_engine.h"
#include "controllers/cover_loader.h"
#include "core/tidal/client.h"
#include "core/settings/settings_store.h"

namespace slidal
{

class VideoPlayback
{
  public:
    struct Events {
        std::function<void(const Track &)> metadata;
        std::function<void(const std::string &)> thumbnail;
        std::function<void()> finished;
        std::function<void(std::string_view, playback::PlaybackFailure)> failed;
        std::function<void(slint::SharedString)> blocked;
    };
    VideoPlayback(tidal::TidalClient &client, CoverLoader &covers, SettingsStore &settings,
                  slint::ComponentHandle<AppWindow> window, Events events)
        : events_(std::move(events)), client_(client), covers_(covers), settings_(settings), window_(std::move(window))
    {
    }
    static int video_numeric_id(std::string_view id);
    void start(std::string video_id, const Track &track, PlaybackStart start, float gain, bool metadata_required);
    void show_video_page(const std::string &video_id);
    void end_video(std::string_view error_message);
    void seek(std::uint64_t target_ms);
    void tick();
    void set_playing(bool play);
    void set_volume(float gain)
    {
        gain_ = gain;
        video_engine_.set_volume(gain);
    }
    playback::PlaybackStatus status() const;
    void cancel_preview()
    {
        if (!video_active_)
            ++generation_;
    }
    bool active() const { return video_active_; }
    bool loading() const { return video_loading_; }
    const std::string &id() const { return current_video_id_; }
    void clear_id() { current_video_id_.clear(); }

  private:
    void fetch_video_info(const std::string &video_id, std::uint64_t generation, bool autoplay);
    void on_video_manifest(const std::string &video_id, std::string body, std::uint64_t generation);
    void apply_video_frame();
    std::string video_quality_label(std::uint32_t height) const;
    void fail(std::string_view reason, playback::PlaybackFailure failure = playback::PlaybackFailure::permanent)
    {
        events_.failed(reason, failure);
    }
    Events events_;
    std::uint64_t generation_{};
    std::optional<std::uint64_t> pending_seek_;
    bool requested_{};
    bool ended_{};
    bool metadata_required_{};
    float gain_{};
    tidal::TidalClient &client_;
    CoverLoader &covers_;
    SettingsStore &settings_;
    slint::ComponentHandle<AppWindow> window_;
    video::VideoEngine video_engine_;
    slint::Timer video_frame_timer_;
    std::string current_video_id_;
    bool video_active_{};
    bool video_loading_{};
    std::optional<std::chrono::steady_clock::time_point> video_seek_deadline_;
    std::chrono::steady_clock::time_point last_pip_frame_{};
};

}
