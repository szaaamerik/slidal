#pragma once

#include "playback_start.h"
#include <functional>
#include "core/audio/audio_engine.h"
#include "core/tidal/client.h"
#include "core/settings/settings_store.h"

namespace slidal
{

class AudioPlayback
{
  public:
    struct Events {
        std::function<void(std::uint64_t)> loaded;
        std::function<void(std::uint64_t)> finished;
        std::function<void(const UpcomingTrack &, std::uint64_t, std::uint64_t)> advanced;
        std::function<void(slint::SharedString, bool, playback::PlaybackFailure)> failed;
        std::function<void(slint::SharedString)> blocked;
        std::function<void()> preview_required;
        std::function<void()> preview_started;
    };
    AudioPlayback(audio::AudioEngine &engine, tidal::TidalClient &client, SettingsStore &settings,
                  slint::ComponentHandle<AppWindow> window, Events events)
        : events_(std::move(events)), engine_(engine), client_(client), settings_(settings), window_(std::move(window))
    {
    }
    void start(int track_id, PlaybackStart start);
    void restart(int track_id);
    void stop();
    void set_playing(bool play);
    void seek(std::uint64_t target);
    bool ended() const { return ended_; }
    void suspend()
    {
        stop();
        engine_.suspend();
    }
    PlaybackStart resume_point() const { return start_; }
    playback::PlaybackStatus status() const;
    void invalidate_prefetch(bool only_uncommitted = false);
    void prepare(UpcomingTrack track, std::uint64_t revision);
    void enrich(const UpcomingTrack &track, std::uint64_t revision);
    bool prefetching() const { return prefetch_.has_value(); }
    bool loading() const { return audio_loading_; }
    void apply_normalization_change(float target_lufs);

  private:
    struct Loudness {
        std::optional<float> track_gain_db;
        std::optional<float> album_gain_db;
        float track_peak{1.0f};
        float album_peak{1.0f};
    };

    struct Prefetch {
        UpcomingTrack song;
        std::uint64_t revision;
        std::optional<Loudness> loudness;
        std::string quality_label;
    };

    void bind_engine_events(std::uint64_t generation);
    void on_engine_error(audio::AudioEngine::Error error);
    void advance(std::uint64_t output_ns);
    bool ended_{};
    void resolve(int track_id, tidal::StreamingQuality quality, std::uint64_t generation, bool next = false);
    void on_playback_info(std::string body, int track_id, tidal::StreamingQuality quality, std::uint64_t generation,
                          bool next);
    void fallback_or_stop(int track_id, tidal::StreamingQuality quality, std::uint64_t generation, bool next,
                          const tidal::Error &error);

    float normalization_gain_db(const Loudness &loudness, float target_lufs) const;
    Events events_;
    PlaybackStart start_;
    std::uint64_t generation_{};
    bool active_{};
    audio::AudioEngine &engine_;
    tidal::TidalClient &client_;
    SettingsStore &settings_;
    slint::ComponentHandle<AppWindow> window_;
    bool audio_loading_{};
    bool resolving_audio_{};
    bool retrying_lossless_{};
    bool fallback_to_processing_{};
    std::optional<Prefetch> prefetch_;
    std::uint64_t prefetch_generation_{};
    Loudness current_loudness_;
};

}
