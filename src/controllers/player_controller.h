#pragma once

#include "app-window.h"

#include "controllers/audio_output_controller.h"
#include "controllers/cover_loader.h"
#include "controllers/equalizer_controller.h"
#include "core/audio/audio_engine.h"
#include "core/audio/default_device_monitor.h"
#include "core/dispatch.h"
#include "core/last_fm/playback_reporter.h"
#include "core/media/media_controls.h"
#include "core/power/power_monitor.h"
#include "core/settings/settings_store.h"
#include "core/tidal/client.h"
#include "core/tidal/favorites.h"
#include "core/tidal/models.h"
#include "core/video/video_engine.h"

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace slidal
{

class PlayerController
{
  public:
    PlayerController(tidal::TidalClient &client, tidal::FavoritesService &favorites,
                     CoverLoader &covers, Dispatcher dispatch,
                     SettingsStore &settings,
                     slint::ComponentHandle<AppWindow> window);

    void play_track(const tidal::Track &track);
    ~PlayerController();
    bool disconnect_last_fm();

    void play_songs(std::shared_ptr<slint::Model<Song>> songs, bool shuffled,
                    const PlayContext &context);
    void play_video_solo(std::string video_id);
    void show_video_page(const std::string &video_id);
    [[nodiscard]] const std::string &current_video_id() const { return current_video_id_; }
    void set_track_favorite(int track_id, bool favorite, bool is_video = false);
    void refresh_favorite();
    void set_position_sink(std::function<void(std::int64_t)> sink);
    void set_track_sink(std::function<void(int)> sink);
    void set_video_page_sink(std::function<void(const std::string &)> sink);
    void apply_quality_change();
    void apply_normalization_change(float target_lufs);
    void sign_out_reset();

  private:
    struct Loudness {
        std::optional<float> track_gain_db;
        std::optional<float> album_gain_db;
        float track_peak{1.0f};
        float album_peak{1.0f};
    };

    void play_context(std::shared_ptr<slint::Model<Song>> songs, int index, bool shuffled_request,
                      const PlayContext &context);
    void extend_radio();
    void stop_after_queue_end();
    void play_queue_index(int position, bool open_video_page = true);
    void play_history(int position);
    void start_track(const Track &track);
    void resolve_current_audio();
    void renegotiate_audio_output();
    void recover_bit_perfect(bool use_processing);
    void block_bit_perfect(slint::SharedString reason);
    void set_audio_playing(bool play);
    void play_video(std::string video_id, const Track &track, bool use_processing = false);
    void notify_video_page(const Track &track);
    void begin_track_from_queue_front();
    void refill_context();
    void smart_shuffle(std::vector<Track>::iterator first, std::vector<Track>::iterator last,
                       const Track *previous_track = nullptr);
    void remove_context_track(int track_id);
    void go_back();
    void skip_forward();
    void queue_remove(int position);
    void queue_clear();
    void toggle_shuffle();
    void rebuild_queue_model();
    void insert_queue_rows(std::size_t index, std::size_t count);
    void remove_queue_rows(std::size_t index, std::size_t count);
    void update_queue_runtime();
    void hydrate_queue_covers();
    void request_cover(std::shared_ptr<slint::VectorModel<Song>> model, const Track &track,
                       std::size_t index);
    void sync_history_model();
    void invalidate_prefetch(bool only_uncommitted = false);
    void push_history(const Track &track);
    [[nodiscard]] bool has_current() const;
    [[nodiscard]] Track current_track() const;
    [[nodiscard]] bool is_context_track(int track_id) const;
    [[nodiscard]] std::optional<std::size_t> next_index() const;
    void resolve(int track_id, tidal::StreamingQuality quality, std::uint64_t generation,
                 bool next = false);
    void on_playback_info(std::string body, int track_id, tidal::StreamingQuality quality,
                          std::uint64_t generation, bool next);
    void fallback_or_stop(int track_id, tidal::StreamingQuality quality, std::uint64_t generation,
                          bool next, const tidal::Error &error);
    void on_engine_error(audio::AudioEngine::Error error);
    void handle_playback_failure(slint::SharedString reason, bool skip);
    void apply_track(const Track &track, std::uint64_t generation);
    void toggle_playback();
    void ensure_media_controls();
    void update_media_metadata(const Track &track);
    void push_media_metadata(std::vector<std::byte> thumbnail);
    void push_media_position();
    void update_media_status();
    void on_finished(std::uint64_t output_ns);
    void on_advanced(std::uint64_t output_ns);
    void begin_last_fm_track(const Track &track, std::uint64_t output_ns);
    void tick();
    void fetch_video_info(const std::string &video_id, std::uint64_t generation, bool autoplay);
    void on_video_manifest(const std::string &video_id, std::string body, std::uint64_t generation);
    void end_video(std::string_view error_message);
    void finish_video();
    void fail_video(std::string_view error_message);
    void apply_video_frame();
    [[nodiscard]] std::string video_quality_label(std::uint32_t height) const;
    [[nodiscard]] float normalization_gain_db(const Loudness &loudness, float target_lufs) const;

    tidal::TidalClient &client_;
    tidal::FavoritesService &favorites_;
    CoverLoader &covers_;
    SettingsStore &settings_;
    slint::ComponentHandle<AppWindow> window_;
    last_fm::PlaybackReporter last_fm_;
    audio::AudioEngine engine_;
    AudioOutputController audio_output_;
    EqualizerController equalizer_;
    video::VideoEngine video_engine_;
    slint::Timer progress_timer_;
    slint::Timer video_frame_timer_;
    slint::Timer settings_timer_;

    // ponytail: all playback state is session-only PODs; JSON snapshot for
    // resume-after-restart when wanted.
    std::vector<Track> queue_;
    std::vector<Track> context_full_;
    std::vector<Track> preceding_;
    std::deque<Track> history_;
    int manual_count_{0};
    std::shared_ptr<slint::VectorModel<Song>> queue_model_ =
        std::make_shared<slint::VectorModel<Song>>();
    std::shared_ptr<slint::VectorModel<Song>> history_model_ =
        std::make_shared<slint::VectorModel<Song>>();
    std::size_t queue_cover_cursor_{0};
    bool shuffled_{false};
    RepeatMode repeat_mode_{RepeatMode::Off};
    int volume_{70};
    bool muted_{false};
    std::uint64_t generation_{0};
    std::uint64_t playing_generation_{0};
    std::function<void(std::int64_t)> position_sink_;
    std::function<void(int)> track_sink_;
    std::function<void(const std::string &)> video_page_sink_;
    std::unique_ptr<media::MediaControls> media_controls_;
    std::unique_ptr<power::PowerMonitor> power_monitor_;
    std::unique_ptr<audio::DefaultDeviceMonitor> default_device_monitor_;
    media::MediaMetadata media_metadata_;
    std::optional<media::PlaybackStatus> media_status_;
    bool media_stopped_{false};
    bool play_requested_{false};
    bool audio_loading_{false};
    bool resolving_audio_{false};
    bool use_processing_{false};
    bool retrying_lossless_{false};
    bool fallback_to_processing_{false};
    std::uint64_t restore_position_ms_{0};
    int consecutive_failures_{0};
    std::optional<std::size_t> prefetched_index_;
    bool prefetch_in_flight_{false};
    std::uint64_t prefetch_generation_{0};
    Loudness current_loudness_;
    Loudness prefetched_loudness_;
    bool radio_extend_in_flight_{false};
    std::string pending_quality_label_;
    std::mt19937 random_{std::random_device{}()};
    std::string current_video_id_;
    bool video_active_{false};
    bool video_error_shown_{false};
    std::chrono::steady_clock::time_point last_pip_frame_{};
};

} // namespace slidal
