#pragma once

#include "app-window.h"

#include "controllers/audio_output_controller.h"
#include "controllers/cover_loader.h"
#include "controllers/equalizer_controller.h"
#include "core/audio/audio_engine.h"
#include "core/audio/default_device_monitor.h"
#include "core/dispatch.h"
#include "player/audio_playback.h"
#include "player/video_playback.h"
#include "player/system_media_controller.h"
#include "core/connect/queue.h"
#include "core/last_fm/playback_reporter.h"
#include "core/power/power_monitor.h"
#include "core/settings/settings_store.h"
#include "core/tidal/client.h"
#include "core/tidal/favorites.h"
#include "core/tidal/models.h"
#include "player/connect_queue.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace slidal
{

class PlayerController
{
  public:
    PlayerController(tidal::TidalClient &client, tidal::FavoritesService &favorites, CoverLoader &covers,
                     Dispatcher dispatch, SettingsStore &settings, slint::ComponentHandle<AppWindow> window);

    void play_track(const tidal::Track &track);
    bool play_remote_track(const tidal::Track &track, std::uint64_t position_ms, bool autoplay, bool new_session);

    void play();
    void pause();
    void stop();
    bool retry(std::uint64_t id);
    bool remote() const { return remote_.has_value(); }
    bool stopped() const { return media_stopped_; }
    bool volume_available() const { return video_.active() || !engine_.direct_active(); }
    double volume_level() const { return muted_ ? 0.0 : audio::displayed_volume(volume_) / 100.0; }
    const PlaybackQueue &queue() const { return queue_; }
    std::uint64_t track_revision() const { return track_revision_; }
    playback::PlaybackStatus status() const;
    void set_status_sink(std::function<void(playback::PlaybackStatus)> sink);
    void set_connect_queue_command_sink(std::function<void(connect::QueueCommand)> sink);
    ConnectQueue *remote_queue() { return remote_ ? &*remote_ : nullptr; }
    void release_remote() { set_remote_playback(false); }
    [[nodiscard]] std::uint64_t playback_generation() const { return generation_; }
    ~PlayerController();
    bool disconnect_last_fm();

    void play_songs(std::shared_ptr<slint::Model<Song>> songs, bool shuffled, const PlayContext &context);
    void play_video_solo(std::string video_id);
    void show_video_page(const std::string &video_id);
    [[nodiscard]] const std::string &current_video_id() const { return video_.id(); }
    void set_track_favorite(int track_id, bool favorite, bool is_video = false);
    void refresh_favorite();
    void set_position_sink(std::function<void(std::int64_t)> sink);
    void set_track_sink(std::function<void(const Track &)> sink);
    void set_video_page_sink(std::function<void(const std::string &)> sink);
    void apply_quality_change();
    void apply_normalization_change(float target_lufs);
    void sign_out_reset();

    void toggle_playback();
    void play_queue_index(int position, bool open_video_page = true);
    void toggle_shuffle();
    void set_local_repeat_mode(RepeatMode mode);
    void go_back();
    void skip_forward();
    void set_player_muted(bool muted);
    bool set_player_volume(int volume, bool unmute = false);
    void set_volume_curve(audio::VolumeCurve curve);
    void seek_playback(std::uint64_t target_ms);
    [[nodiscard]] bool has_current() const;
    [[nodiscard]] Track current_track() const;

  private:
    void apply_player_volume();
    void publish_volume();

    void play_context(std::shared_ptr<slint::Model<Song>> songs, int index, bool shuffled_request,
                      const PlayContext &context);
    void extend_radio();
    void stop_after_queue_end();
    void play_history(int position);
    void play_single_track(const tidal::Track &track, std::optional<PlaybackStart> remote);
    void initialize_playback(std::optional<PlaybackStart> remote);
    void start_track(const Track &track, std::optional<PlaybackStart> remote = std::nullopt);
    void remember_current();
    void renegotiate_audio_output();
    void recover_bit_perfect(bool use_processing);
    void block_bit_perfect(slint::SharedString reason);
    void play_video(std::string video_id, const Track &track, bool use_processing = false,
                    std::optional<PlaybackStart> remote = std::nullopt);
    void notify_video_page(const Track &track);
    void begin_track_from_queue_front();
    void refill_context();
    void jump_to_queue_row(int position);
    void set_remote_playback(bool remote, bool reset = false);
    void queue_remove(int position);
    void queue_clear();
    void rebuild_queue_model();
    void handle_playback_failure(slint::SharedString reason, bool skip,
                                 playback::PlaybackFailure failure = playback::PlaybackFailure::permanent);
    void apply_track(const Track &track, std::uint64_t generation);
    void on_audio_loaded(const Track &track, std::uint64_t output_ns);
    void on_finished(std::uint64_t output_ns);
    void on_advanced(const UpcomingTrack &next, std::uint64_t revision, std::uint64_t output_ns);
    void begin_last_fm_track(const Track &track, std::uint64_t output_ns);
    playback::PlaybackStatus publish_status();
    void tick();
    void finish_video();
    void fail_video(std::string_view error_message,
                    playback::PlaybackFailure failure = playback::PlaybackFailure::permanent);

    float gain() const;
    tidal::TidalClient &client_;
    tidal::FavoritesService &favorites_;
    CoverLoader &covers_;
    SettingsStore &settings_;
    slint::ComponentHandle<AppWindow> window_;
    last_fm::PlaybackReporter last_fm_;
    audio::AudioEngine engine_;
    AudioOutputController audio_output_;
    EqualizerController equalizer_;

    PlaybackQueue queue_;
    QueueModel model_{queue_, covers_, window_};
    AudioPlayback audio_;
    VideoPlayback video_;
    SystemMediaController media_{*this, window_};
    void update_now_playing_cover(const Track &track);
    int now_playing_cover_size_{};
    std::string now_playing_cover_url_;
    void request_motion_cover(int album_id);
    void start_motion_timeout();
    void sync_motion_timer();
    void update_motion_cover();
    void reset_motion_cover(int resolved_album);
    std::unique_ptr<video::VideoEngine> motion_cover_;
    int motion_album_id_{};
    slint::Timer motion_timer_;
    slint::Timer motion_timeout_;
    slint::Timer progress_timer_;
    slint::Timer settings_timer_;
    double volume_{70.0};
    bool muted_{false};
    std::uint64_t generation_{0};
    std::function<void(std::int64_t)> position_sink_;
    std::function<void(const Track &)> track_sink_;
    std::function<void(const std::string &)> video_page_sink_;
    std::unique_ptr<power::PowerMonitor> power_monitor_;
    std::unique_ptr<audio::DefaultDeviceMonitor> default_device_monitor_;
    bool media_stopped_{false};
    bool current_can_enter_history_{false};
    std::optional<std::pair<PlaybackQueue::Upcoming, std::uint64_t>> cleared_queue_;
    std::optional<ConnectQueue> remote_;
    std::uint64_t track_revision_{};
    playback::PlaybackFailure remote_failure_{playback::PlaybackFailure::none};
    std::uint64_t remote_last_position_ms_{};
    bool retry_autoplay_{};
    std::function<void(playback::PlaybackStatus)> status_sink_;
    std::function<void(connect::QueueCommand)> connect_queue_command_sink_;
    int consecutive_failures_{0};
    bool radio_extend_in_flight_{false};
};

} // namespace slidal
