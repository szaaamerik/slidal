#include "audio_playback.h"
#include "core/tidal/routes.h"
#include "controllers/ui_error.h"
#include "playback_error.h"
#include "core/audio/dash_stream.h"
#include "core/audio/flac_decoder.h"
#include "core/audio/fmp4_decoder.h"
#include "core/audio/stream_source.h"
#include "core/tidal/playback.h"
#include <cmath>

namespace slidal
{
namespace
{
constexpr float k_tidal_reference_lufs = -16.0f;
std::unique_ptr<audio::AudioDecoder> make_decoder(const tidal::ResolvedTrack &resolved)
{
    if (resolved.is_dash()) {
        auto stream = std::make_shared<audio::DashStream>(resolved.dash_segments);
        return std::make_unique<audio::Fmp4Decoder>(stream, resolved.dash_segments, resolved.dash_segment_starts_ms,
                                                    resolved.dash_duration_ms);
    }
    auto stream = std::make_shared<audio::HttpStream>(resolved.url, resolved.key, resolved.iv, resolved.encrypted);
    return std::make_unique<audio::FlacDecoder>(std::move(stream));
}

slint::SharedString failure_reason(const slint::ComponentHandle<AppWindow> &window, const tidal::Error &error)
{
    const auto &messages = window->global<UiMessages>();
    if (error.status == 401)
        return messages.invoke_sign_in_expired();
    if (error.status == 403 || error.status == 404)
        return messages.invoke_track_unavailable_on_tidal();
    if (error.code == "parse")
        return messages.invoke_could_not_read_the_track_stream();
    return ui_error(window, error.message, messages.invoke_playback_failed());
}

}

void AudioPlayback::start(int track_id, PlaybackStart start)
{
    invalidate_prefetch();
    start_ = start;
    active_ = true;
    ended_ = false;
    audio_loading_ = true;
    resolving_audio_ = true;
    retrying_lossless_ = false;
    fallback_to_processing_ = false;
    engine_.pause();
    resolve(track_id, settings_.get().streaming_quality, ++generation_);
}

void AudioPlayback::restart(int track_id)
{
    if (!loading())
        start_.position_ms = engine_.position_ms();
    start(track_id, start_);
}

void AudioPlayback::stop()
{
    ++generation_;
    active_ = false;
    ended_ = false;
    audio_loading_ = false;
    resolving_audio_ = false;
    invalidate_prefetch();
    engine_.stop();
}

void AudioPlayback::set_playing(bool play)
{
    start_.autoplay = play;
    if (play)
        ended_ = false;
    if (!play)
        engine_.pause();
    else if (active_ && !resolving_audio_)
        engine_.play();
}

void AudioPlayback::seek(std::uint64_t target)
{
    ended_ = false;
    start_.position_ms = target;
    if (active_ && !resolving_audio_)
        engine_.seek_ms(target);
}

playback::PlaybackStatus AudioPlayback::status() const
{
    using playback::PlaybackState;
    playback::PlaybackStatus result;
    result.requested = start_.autoplay;
    if (!active_)
        return result;
    if (loading()) {
        result.state = PlaybackState::buffering;
        result.position_ms = start_.position_ms;
        return result;
    }
    result.position_ms = engine_.position_ms();
    result.duration_ms = engine_.duration_ms();
    if (ended_) {
        result.state = PlaybackState::ended;
        return result;
    }
    auto state = engine_.state();
    result.state = state == audio::AudioEngine::State::playing  ? PlaybackState::playing
                   : state == audio::AudioEngine::State::paused ? PlaybackState::paused
                                                                : PlaybackState::idle;
    return result;
}

void AudioPlayback::invalidate_prefetch(bool only_uncommitted)
{
    if (!prefetch_)
        return;
    if (only_uncommitted && prefetch_->loudness && !engine_.cancel_uncommitted_next())
        return;
    ++prefetch_generation_;
    prefetch_.reset();
    if (!only_uncommitted)
        engine_.abandon_next();
}

void AudioPlayback::resolve(int track_id, tidal::StreamingQuality quality, std::uint64_t generation, bool next)
{
    const auto prefetch_generation = prefetch_generation_;
    client_.get_raw(
        tidal::routes::playback_info(std::to_string(track_id), tidal::quality_name(quality)),
        tidal::Params{{"audioquality", std::string{tidal::quality_name(quality)}},
                      {"playbackmode", "STREAM"},
                      {"assetpresentation", !next && start_.preview ? "PREVIEW" : "FULL"}},
        [this, generation, track_id, quality, next, prefetch_generation](std::string body) mutable {
            if (generation_ == generation && (!next || prefetch_generation_ == prefetch_generation))
                on_playback_info(std::move(body), track_id, std::move(quality), generation, next);
        },
        [this, generation, track_id, quality, next, prefetch_generation](tidal::Error error) mutable {
            if (!next || prefetch_generation_ == prefetch_generation)
                fallback_or_stop(track_id, std::move(quality), generation, next, error);
        });
}

void AudioPlayback::on_playback_info(std::string body, int track_id, tidal::StreamingQuality quality,
                                     std::uint64_t generation, bool next)
{
    const auto resolved = tidal::parse_playback_info(body);
    if (!resolved) {
        fallback_or_stop(track_id, std::move(quality), generation, next,
                         tidal::Error{0, "parse", "Could not read the track stream"});
        return;
    }

    if (resolved->presentation == tidal::AssetPresentation::preview) {
        if (next)
            return;
        if (!start_.preview) {
            if (!start_.allow_preview) {
                events_.preview_required();
                return;
            }
            start_.preview = true;
            start_.position_ms = 0;
            events_.preview_started();
        }
    }
    const auto expected = !next && start_.preview ? tidal::AssetPresentation::preview : tidal::AssetPresentation::full;
    if (resolved->presentation != expected) {
        fallback_or_stop(track_id, std::move(quality), generation, next,
                         tidal::Error{0, "parse", "Unexpected playback presentation"});
        return;
    }

    const std::string label = tidal::format_quality(resolved->bit_depth, resolved->sample_rate, resolved->bitrate);
    Loudness loudness{resolved->track_gain_db, resolved->album_gain_db, resolved->track_peak, resolved->album_peak};
    auto decoder = make_decoder(*resolved);
    if (next) {
        if (!prefetch_ || prefetch_->loudness)
            return;
        prefetch_->loudness = loudness;
        prefetch_->quality_label = label;
        engine_.load_next(std::move(decoder), normalization_gain_db(loudness, settings_.get().normalization_target));
        return;
    }
    current_loudness_ = loudness;
    if (!engine_.ready()) {
        events_.failed(window_->global<UiMessages>().invoke_no_audio_output_device_available(), false,
                       playback::PlaybackFailure::permanent);
        return;
    }
    resolving_audio_ = false;
    bind_engine_events(generation);
    engine_.resume();

    auto loaded = [this, generation, label](std::uint64_t output_ns, unsigned bits, unsigned rate) {
        if (generation != generation_)
            return;
        audio_loading_ = false;
        events_.loaded(output_ns);
        const auto format = bits && rate ? tidal::format_quality(bits, rate, 0) : label;
        window_->global<Player>().set_quality_label(slint::SharedString{format});
    };
    std::function<void()> retry;
    if (quality == tidal::StreamingQuality::hi_res_lossless && !start_.use_processing && !fallback_to_processing_) {
        retry = [this, generation, track_id] {
            if (generation != generation_)
                return;
            resolving_audio_ = true;
            retrying_lossless_ = true;
            resolve(track_id, tidal::StreamingQuality::lossless, generation, false);
        };
    }

    engine_.load(std::move(decoder), start_.autoplay,
                 normalization_gain_db(loudness, settings_.get().normalization_target), std::move(loaded),
                 std::move(retry), start_.position_ms, start_.use_processing || fallback_to_processing_);
}

void AudioPlayback::fallback_or_stop(int track_id, tidal::StreamingQuality quality, std::uint64_t generation, bool next,
                                     const tidal::Error &error)
{
    if (generation_ != generation)
        return;

    if (!next && retrying_lossless_) {
        retrying_lossless_ = false;
        if (!settings_.get().audio_output.empty() && settings_.get().bit_perfect &&
            settings_.get().bit_perfect_strict) {
            events_.blocked(window_->global<UiMessages>().invoke_bit_perfect_incompatible());
            return;
        }
        fallback_to_processing_ = true;
        resolve(track_id, settings_.get().streaming_quality, generation, false);
        return;
    }
    if (error.status != 401) {
        if (const auto fallback = tidal::next_quality(quality)) {
            resolve(track_id, *fallback, generation, next);
            return;
        }
    }
    if (next) {
        prefetch_.reset();
        return;
    }
    events_.failed(failure_reason(window_, error), !start_.preview && error.status != 401,
                   playback_failure_kind(error));
}

void AudioPlayback::on_engine_error(audio::AudioEngine::Error error)
{
    const auto &messages = window_->global<UiMessages>();
    const auto message = [&] {
        switch (error) {
        case audio::AudioEngine::Error::no_output_device:
            return messages.invoke_no_audio_output_device_available();
        case audio::AudioEngine::Error::direct_volume_blocked:
            return messages.invoke_bit_perfect_volume_blocked();
        case audio::AudioEngine::Error::direct_incompatible:
            return messages.invoke_bit_perfect_incompatible();
        case audio::AudioEngine::Error::direct_unavailable:
            return messages.invoke_bit_perfect_output_unavailable();
        case audio::AudioEngine::Error::conversion_failed:
            return messages.invoke_audio_conversion_failed();
        case audio::AudioEngine::Error::stream_failed:
            return messages.invoke_audio_stream_failed();
        case audio::AudioEngine::Error::decode_failed:
            return messages.invoke_audio_decode_failed();
        case audio::AudioEngine::Error::seek_failed:
            return messages.invoke_audio_seek_failed();
        }
        return messages.invoke_playback_failed();
    }();
    if (error == audio::AudioEngine::Error::direct_unavailable ||
        error == audio::AudioEngine::Error::direct_incompatible ||
        error == audio::AudioEngine::Error::direct_volume_blocked) {
        if (engine_.duration_ms() != 0)
            start_.position_ms = engine_.position_ms();
        events_.blocked(message);
        return;
    }
    const bool fatal = engine_.state() == audio::AudioEngine::State::stopped || engine_.duration_ms() == 0;
    if (!fatal) {
        window_->global<Player>().set_error(message);
        return;
    }
    events_.failed(message, !start_.preview,
                   error == audio::AudioEngine::Error::stream_failed ? playback::PlaybackFailure::temporary
                                                                     : playback::PlaybackFailure::permanent);
}

float AudioPlayback::normalization_gain_db(const Loudness &loudness, float target_lufs) const
{
    const auto &settings = settings_.get();
    std::optional<float> gain;
    float peak = 1.0f;
    switch (settings.normalization_mode) {
    case LoudnessMode::off:
        return 0.0f;
    case LoudnessMode::track:
        gain = loudness.track_gain_db;
        peak = loudness.track_peak;
        break;
    case LoudnessMode::album:
        if (loudness.album_gain_db) {
            gain = loudness.album_gain_db;
            peak = loudness.album_peak;
        } else {
            gain = loudness.track_gain_db;
            peak = loudness.track_peak;
        }
        break;
    }
    if (!gain)
        return 0.0f;
    float total = *gain + (target_lufs - k_tidal_reference_lufs);
    if (peak > 0.0f)
        total = std::min(total, -20.0f * std::log10(peak));
    return total;
}

void AudioPlayback::apply_normalization_change(float target_lufs)
{
    engine_.set_gain_db(normalization_gain_db(current_loudness_, target_lufs));
}

void AudioPlayback::prepare(UpcomingTrack track, std::uint64_t revision)
{
    prefetch_ = Prefetch{std::move(track), revision, {}, {}};
    ++prefetch_generation_;
    resolve(prefetch_->song.track.id, settings_.get().streaming_quality, generation_, true);
}

void AudioPlayback::enrich(const UpcomingTrack &track, std::uint64_t revision)
{
    if (prefetch_ && prefetch_->revision == revision && prefetch_->song.item_id == track.item_id)
        prefetch_->song = track;
}

void AudioPlayback::bind_engine_events(std::uint64_t generation)
{
    engine_.set_on_error([this, generation](audio::AudioEngine::Error error) {
        if (generation == generation_ && !resolving_audio_)
            on_engine_error(error);
    });
    engine_.set_on_finished([this, generation](std::uint64_t output_ns) {
        if (generation != generation_ || audio_loading_ || ended_)
            return;
        ended_ = true;
        start_.autoplay = false;
        events_.finished(output_ns);
    });
    engine_.set_on_advanced([this, generation](std::uint64_t output_ns) {
        engine_.acknowledge_advance();
        if (generation == generation_ && prefetch_ && prefetch_->loudness)
            advance(output_ns);
    });
}

void AudioPlayback::advance(std::uint64_t output_ns)
{
    start_.position_ms = 0;
    ended_ = false;
    auto next = std::move(*prefetch_);
    prefetch_.reset();
    current_loudness_ = *next.loudness;
    events_.advanced(next.song, next.revision, output_ns);
    window_->global<Player>().set_quality_label(slint::SharedString{next.quality_label});
}
}
