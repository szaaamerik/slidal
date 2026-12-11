#define MINIAUDIO_IMPLEMENTATION

#include "audio_engine.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <future>
#include <optional>
#include <thread>
#include <string_view>
#include <utility>

namespace slidal::audio
{

using namespace std::chrono_literals;

AudioEngine::AudioEngine(Dispatcher dispatch, std::string preferred_output)
    : dispatch_(std::move(dispatch)), device_{}, preferred_output_(std::move(preferred_output))
{
    if (!rb_.init(ma_format_f32, static_cast<ma_uint32>(output_channels_),
                  static_cast<ma_uint32>(ring_capacity_))) {
        device_error_ = "Audio ring buffer initialization failed";
        return;
    }

    spectrum_ready_ = spectrum_buffer_.init(ma_format_f32, 4,
                                           8192, spectrum_storage_.data());
    init_ok_.store(true, std::memory_order_relaxed);
    prepare_ = std::jthread([this](std::stop_token stop) { prepare_loop(std::move(stop)); });
    worker_ = std::jthread(
        [this](std::stop_token stop) {
            run(std::move(stop));
            close_device();
            if (alsa_context_ready_)
                ma_context_uninit(&alsa_context_);
            if (audio_context_ready_)
                ma_context_uninit(&audio_context_);
        });
}

std::string AudioEngine::device_error()
{
    std::lock_guard lock(command_mutex_);
    return device_error_;
}

bool AudioEngine::init_device(std::uint64_t rate, bool start)
{
    if (!ensure_audio_context())
        return false;

    auto *context = context_for_output();
    if (!context)
        return false;
    ma_device_config config = ma_device_config_init(ma_device_type_playback);
    auto endpoint = active_output_;
    const auto physical_endpoint = endpoint;
    if (endpoint && context->backend == ma_backend_alsa &&
        std::string_view(endpoint->alsa).starts_with("hw:")) {
        const std::string plug = std::string("plug") + endpoint->alsa;
        if (plug.size() >= sizeof(endpoint->alsa))
            return false;
        std::memcpy(endpoint->alsa, plug.c_str(), plug.size() + 1);
    }
    if (!endpoint && context->backend == ma_backend_pulseaudio) {
        ma_device_info default_output{};
        if (ma_context_get_device_info(&audio_context_, ma_device_type_playback, nullptr,
                                       &default_output) != MA_SUCCESS)
            return false;
        endpoint = default_output.id;
    }
    config.playback.pDeviceID = endpoint ? &*endpoint : nullptr;
    config.playback.format = ma_format_f32;
    config.playback.channels = static_cast<ma_uint32>(output_channels_);
    config.sampleRate = static_cast<ma_uint32>(rate);
    config.dataCallback = render_trampoline;
    config.pUserData = this;
    // ponytail: miniaudio's auto-reroute stops/reinits the device from the OS notification
    // thread and deadlocked against our uninit (dump: OnDeviceStateChanged -> ma_device_stop
    // vs ensure_device_running -> ma_device_uninit). The engine worker owns device recovery.
    config.wasapi.noAutoStreamRouting = MA_TRUE;

    if (ma_device_init(context, &config, &device_) != MA_SUCCESS)
        return false;
    if (!start) {
        ma_device_uninit(&device_);
        return true;
    }
    ma_device_set_master_volume(&device_, volume_.load(std::memory_order_relaxed));
    if (ma_device_start(&device_) != MA_SUCCESS) {
        ma_device_uninit(&device_);
        return false;
    }
    opened_backend_ = context->backend;
    opened_output_ = physical_endpoint ? physical_endpoint : endpoint;
    if (context->backend == ma_backend_wasapi)
        opened_output_ = device_.playback.id;
    device_rate_.store(device_.playback.internalSampleRate);
    return true;
}

bool AudioEngine::init_direct_device(std::uint64_t rate, unsigned bits)
{
    direct_format_rejected_ = false;
    if (!direct_armed_.load())
        return false;
    auto *context = context_for_output();
    if (!context || !active_output_ || (context->backend != ma_backend_wasapi &&
        (context->backend != ma_backend_alsa ||
         !std::string_view(active_output_->alsa).starts_with("hw:"))))
        return false;

    const std::array formats{ma_format_s16, ma_format_s24, ma_format_s32};
    for (const auto format : formats) {
        if (ma_get_bytes_per_sample(format) * 8 < bits)
            continue;
        auto config = ma_device_config_init(ma_device_type_playback);
        config.playback.pDeviceID = &*active_output_;
        config.playback.shareMode = ma_share_mode_exclusive;
        config.playback.format = format;
        config.playback.channels = 2;
        config.sampleRate = static_cast<ma_uint32>(rate);
        config.dataCallback = render_trampoline;
        config.pUserData = this;
        config.wasapi.noAutoStreamRouting = MA_TRUE;
        config.wasapi.exactExclusiveValidBits = static_cast<ma_uint8>(bits);
        config.wasapi.noHardwareOffloading = MA_TRUE;
        config.alsa.exactExclusiveValidBits = static_cast<ma_uint8>(bits);
        config.alsa.noAutoFormat = MA_TRUE;
        config.alsa.noAutoChannels = MA_TRUE;
        config.alsa.noAutoResample = MA_TRUE;
        const auto result = ma_device_init(context, &config, &device_);
        if (result == MA_BUSY || result == MA_SHARE_MODE_NOT_SUPPORTED) {
            direct_format_rejected_ = false;
            return false;
        }
        if (result != MA_SUCCESS) {
            direct_format_rejected_ |= result == MA_FORMAT_NOT_SUPPORTED;
            continue;
        }
        const bool exact = device_.playback.internalSampleRate == rate &&
            device_.playback.internalChannels == 2 &&
            device_.playback.internalFormat == format &&
            device_.playback.converter.isPassthrough;
        if (exact && direct_armed_.load() && !suspended() && ma_device_start(&device_) == MA_SUCCESS) {
            opened_backend_ = context->backend;
            opened_output_ = device_.playback.id;
            device_rate_.store(static_cast<unsigned>(rate));
            set_direct_status(DirectStatus::active, bits);
            return true;
        }
        ma_device_uninit(&device_);
        if (exact) {
            direct_format_rejected_ = false;
            return false;
        }
        direct_format_rejected_ = true;
    }
    return false;
}

void AudioEngine::close_device()
{
    opened_output_.reset();
    device_rate_.store(0);
    if (ma_device_get_state(&device_) != ma_device_state_uninitialized) {
        ma_device_uninit(&device_);
        spectrum_buffer_.flush();
    }
    if (direct_active_.load())
        set_direct_status(DirectStatus::idle);
}

bool AudioEngine::select_output_rate(std::uint64_t rate)
{
    if (rate == output_rate_.load() && ma_device_get_state(&device_) == ma_device_state_started)
        return true;

    close_device();
    // The callback is stopped, so the worker can discard the outgoing track's frames.
    rb_.check_flush();
    auto selected_rate = rate;
    if (!suspended()) {
        while (!init_device(rate)) {
            if (init_device(0)) {
                selected_rate = device_.sampleRate;
                break;
            }
            if (!active_output_ || (direct_output_enabled() && !use_processing_))
                return false;
            active_output_.reset();
            publish_outputs();
        }
    }

    std::lock_guard lock(equalizer_mutex_);
    output_rate_.store(selected_rate);
    equalizer_.publish(design_equalizer(equalizer_settings_, selected_rate));
    flush_ring();
    return true;
}

bool AudioEngine::can_splice() const
{
    return next_decoder_ && next_decoder_->sample_rate() == decoder_rate_ &&
        (direct_track_bits_ ? direct_output_enabled() && next_decoder_->channels() == 2 &&
            next_decoder_->pcm_bits() == direct_track_bits_
          : !direct_output_enabled());
}

void AudioEngine::set_equalizer(const EqSettings &settings)
{
    std::lock_guard lock(equalizer_mutex_);
    equalizer_settings_ = settings;
    equalizer_.publish(design_equalizer(settings, output_rate()));
}

void AudioEngine::ensure_device_running(std::stop_token stop)
{
    if (suspended())
        return;

    if (ma_device_get_state(&device_) == ma_device_state_started)
        return;

    if (opened_output_) {
        update_outputs(false);
        close_device();
    }
    if (state() != State::playing)
        return;

    close_device();

    while (!stopped_.load(std::memory_order_relaxed) && !stop.stop_requested() && !suspended()) {
        const bool requires_selected_device = direct_output_enabled() && !use_processing_;
        const bool opened = direct_track_bits_ ? init_direct_device(output_rate_.load(), direct_track_bits_)
            : (!requires_selected_device || active_output_) && init_device(output_rate_.load());
        if (opened) {
            if (!direct_track_bits_ && direct_status_ != DirectStatus::idle)
                publish_outputs();
            std::lock_guard lock(command_mutex_);
            device_error_.clear();
            device_error_reported_.store(false, std::memory_order_relaxed);
            return;
        }
        if (direct_track_bits_ || (requires_selected_device && !active_output_)) {
            std::function<void(Error)> on_error;
            {
                std::lock_guard lock(command_mutex_);
                on_error = on_error_;
            }
            state_.store(State::paused);
            set_direct_status(DirectStatus::unavailable);
            if (on_error && dispatch_)
                dispatch_([on_error] { on_error(Error::direct_unavailable); });
            return;
        }
        if (active_output_ && !requires_selected_device) {
            active_output_.reset();
            publish_outputs();
            continue;
        }
        std::function<void(Error)> on_error;
        {
            std::lock_guard lock(command_mutex_);
            device_error_ = "No audio output device available";
            if (!device_error_reported_.load(std::memory_order_relaxed)) {
                on_error = on_error_;
                if (on_error)
                    device_error_reported_.store(true, std::memory_order_relaxed);
            }
        }
        if (on_error && dispatch_)
            dispatch_([on_error] { on_error(Error::no_output_device); });
        std::unique_lock lock(command_mutex_);
        if (command_cv_.wait_for(lock, stop, 200ms, [&] {
            return stopped_.load(std::memory_order_relaxed) || !commands_.empty();
        }))
            return;
    }
}

AudioEngine::~AudioEngine()
{
    shutdown();
    if (spectrum_ready_)
        spectrum_buffer_.uninit();
    rb_.uninit();
}

void AudioEngine::shutdown()
{
    {
        std::lock_guard lock(command_mutex_);
        if (stopped_.exchange(true, std::memory_order_relaxed))
            return;
        for (auto &decoder : retired_)
            decoder->cancel();
        if (preparing_)
            preparing_->cancel();
        if (seeking_)
            seeking_->cancel();
        if (pending_next_)
            pending_next_->cancel();
        if (next_decoder_)
            next_decoder_->cancel();
        if (decoder_)
            decoder_->cancel();
    }
    command_cv_.notify_all();
    prepare_cv_.notify_all();
    if (worker_.joinable())
        worker_.join();
    if (prepare_.joinable())
        prepare_.join();
    drain_retired();
}

void AudioEngine::set_on_finished(std::function<void(std::uint64_t)> on_finished)
{
    std::lock_guard lock(command_mutex_);
    on_finished_ = std::move(on_finished);
}

void AudioEngine::set_on_advanced(std::function<void(std::uint64_t)> on_advanced)
{
    std::lock_guard lock(command_mutex_);
    on_advanced_ = std::move(on_advanced);
}

void AudioEngine::set_on_error(std::function<void(Error)> on_error)
{
    std::lock_guard lock(command_mutex_);
    on_error_ = std::move(on_error);
}

std::uint64_t AudioEngine::position_ms() const
{
    const std::uint64_t consumed = consumed_.load(std::memory_order_relaxed);
    const std::uint64_t start = active_start_.load(std::memory_order_relaxed);
    return consumed >= start ? (consumed - start) * 1000 / output_rate_ : 0;
}

void AudioEngine::load_next(std::unique_ptr<AudioDecoder> decoder, float gain_db)
{
    if (!decoder)
        return;
    {
        std::lock_guard lock(command_mutex_);
        advance_committed_ = false;
        next_gain_db_ = gain_db;
        if (pending_next_) {
            pending_next_->cancel();
            retired_.push_back(std::move(pending_next_));
        }
        if (!splicing_.load(std::memory_order_relaxed) && next_decoder_) {
            next_decoder_->cancel();
            retired_.push_back(std::move(next_decoder_));
            next_ready_ = false;
        }
        pending_next_ = std::move(decoder);
        pending_present_ = true;
        ++prepare_generation_;
    }
    prepare_cv_.notify_one();
}

void AudioEngine::load(std::unique_ptr<AudioDecoder> decoder, bool play, float gain_db,
                       std::function<void(std::uint64_t, unsigned, unsigned)> on_loaded,
                       std::function<void()> retry_lossless, std::uint64_t position_ms, bool use_processing)
{
    {
        std::lock_guard lock(command_mutex_);
        Command command{Command::Kind::load, std::move(decoder), play, position_ms, 0.0f, gain_db};
        command.use_processing = use_processing;
        command.on_loaded = std::move(on_loaded);
        command.retry_lossless = std::move(retry_lossless);
        play_requested_.store(play);
        commands_.push_back(std::move(command));
    }
    command_cv_.notify_one();
}

void AudioEngine::play()
{
    {
        std::lock_guard lock(command_mutex_);
        play_requested_.store(true);
        commands_.push_back(Command{Command::Kind::play, nullptr, false, 0});
    }
    command_cv_.notify_one();
}

void AudioEngine::pause()
{
    {
        std::lock_guard lock(command_mutex_);
        play_requested_.store(false);
        commands_.push_back(Command{Command::Kind::pause, nullptr, false, 0});
    }
    command_cv_.notify_one();
}

void AudioEngine::stop()
{
    {
        std::lock_guard lock(command_mutex_);
        play_requested_.store(false);
        commands_.push_back(Command{Command::Kind::stop, nullptr, false, 0});
    }
    command_cv_.notify_one();
}

void AudioEngine::seek_ms(std::uint64_t milliseconds)
{
    {
        std::lock_guard lock(command_mutex_);
        commands_.push_back(Command{Command::Kind::seek, nullptr, false, milliseconds});
    }
    command_cv_.notify_one();
}

void AudioEngine::suspend()
{
    std::shared_ptr<std::promise<void>> done;
    {
        std::lock_guard lock(command_mutex_);
        if (stopped_.load(std::memory_order_relaxed) || suspended_.exchange(true, std::memory_order_relaxed))
            return;
        done = std::make_shared<std::promise<void>>();
        commands_.push_back(
            Command{Command::Kind::suspend, nullptr, false, 0, {}, {}, done});
    }
    command_cv_.notify_all();
    done->get_future().get();
}

void AudioEngine::resume()
{
    if (suspended_.exchange(false, std::memory_order_relaxed))
        command_cv_.notify_all();
}

void AudioEngine::set_system_sleeping(bool sleeping)
{
    system_sleeping_.store(sleeping);
    if (sleeping) {
        std::lock_guard lock(command_mutex_);
        if (!stopped_)
            commands_.push_back(Command{Command::Kind::rebuild, nullptr, false, 0});
    }
    command_cv_.notify_one();
}

void AudioEngine::set_volume(float volume)
{
    const float clamped = std::clamp(volume, 0.0f, 1.0f);
    const auto previous = volume_.exchange(clamped);
    if (previous != clamped && direct_requested() && !direct_active())
        direct_armed_.store(clamped == 1.0f);
    {
        std::lock_guard lock(command_mutex_);
        commands_.push_back(Command{Command::Kind::set_volume, nullptr, false, 0, clamped});
    }
    command_cv_.notify_one();
}

void AudioEngine::set_gain_db(float gain_db)
{
    gain_linear_.store(std::pow(10.0f, gain_db / 20.0f), std::memory_order_relaxed);
    pending_gain_swap_.store(false, std::memory_order_relaxed);
}

void AudioEngine::set_spectrum_enabled(bool enabled)
{
    if (!spectrum_ready_)
        return;
    if (spectrum_enabled_.exchange(enabled, std::memory_order_relaxed) != enabled)
        spectrum_buffer_.flush();
}

std::size_t AudioEngine::read_spectrum(std::span<float> paired)
{
    if (!spectrum_ready_)
        return 0;
    spectrum_buffer_.check_flush();
    return spectrum_buffer_.read(paired.data(), paired.size() / 4);
}

void AudioEngine::set_peak_meter_enabled(bool enabled)
{
    peak_meter_enabled_.store(enabled, std::memory_order_relaxed);
}

std::array<float, 2> AudioEngine::take_output_peaks()
{
    return {output_peaks_[0].exchange(0, std::memory_order_relaxed),
            output_peaks_[1].exchange(0, std::memory_order_relaxed)};
}

void AudioEngine::render_trampoline(ma_device *device, void *output, const void *input,
                                    ma_uint32 frame_count)
{
    static_cast<AudioEngine *>(device->pUserData)->render(output, frame_count, device->playback.format);
}

void AudioEngine::render(void *buffer, ma_uint32 frame_count, ma_format format)
{
    auto *output = static_cast<float *>(buffer);
    const std::size_t channels = static_cast<std::size_t>(output_channels_);

    if (rb_.check_flush())
        equalizer_.reset();

    const std::uint64_t consumed_before = consumed_.load(std::memory_order_relaxed);
    std::size_t filled = 0;
    if (state_.load(std::memory_order_relaxed) == State::playing && play_requested_.load() && frame_count > 0) {
        render_sequence_.fetch_add(1);
        // Snapshot readable frames before checking for a newly published splice.
        auto read_limit = std::min(frame_count, rb_.available_read());
        const auto splice_frame = splice_boundary_frame_.load(std::memory_order_acquire);
        if (splice_frame != no_boundary) {
            const auto remaining = splice_frame > consumed_before ? splice_frame - consumed_before : 0;
            if (read_limit > remaining) {
                auto expected = SpliceState::pending;
                if (!splice_state_.compare_exchange_strong(expected, SpliceState::committed) &&
                    expected == SpliceState::cancelled)
                    read_limit = static_cast<ma_uint32>(remaining);
            }
        }
        if (format == ma_format_f32) {
            filled = rb_.read(output, read_limit);
        } else {
            std::array<std::int32_t, 512> samples;
            auto *destination = static_cast<std::byte *>(buffer);
            const auto frame_bytes = ma_get_bytes_per_frame(format, 2);
            while (filled < read_limit) {
                const auto count = rb_.read(samples.data(), std::min<std::size_t>(read_limit - filled, 256));
                if (!count)
                    break;
                if (direct_armed_.load() && volume_.load() != 0.0f)
                    ma_pcm_convert(destination + filled * frame_bytes, format, samples.data(),
                                   ma_format_s32, count * 2, ma_dither_mode_none);
                filled += count;
            }
        }
        const auto output_rate = output_rate_.load(std::memory_order_relaxed);
        const auto elapsed_ns = [output_rate](std::uint64_t frames) {
            return frames * std::uint64_t{1'000'000'000} / output_rate;
        };
        if (splice_frame != no_boundary && splice_state_.load() == SpliceState::committed &&
            splice_frame < consumed_before + filled) {
            auto expected = no_boundary;
            splice_boundary_ns_.compare_exchange_strong(expected, rendered_ns() +
                elapsed_ns(splice_frame > consumed_before ? splice_frame - consumed_before : 0));
        }
        if (filled > 0)
            rendered_ns_.fetch_add(elapsed_ns(filled), std::memory_order_relaxed);
        consumed_.fetch_add(filled, std::memory_order_relaxed);
        render_sequence_.fetch_add(1);
    }

    if (format != ma_format_f32)
        return;

    if (filled > 0) {
        float current = gain_linear_.load(std::memory_order_relaxed);
        float next = current;
        std::size_t split = filled;
        if (pending_gain_swap_.load(std::memory_order_relaxed)) {
            next = pending_gain_linear_.load(std::memory_order_relaxed);
            const std::uint64_t boundary = pending_gain_boundary_.load(std::memory_order_relaxed);
            if (boundary <= consumed_before) {
                split = 0;
            } else if (boundary < consumed_before + filled) {
                split = static_cast<std::size_t>(boundary - consumed_before);
            } else {
                next = current;
            }
            if (next != current || split < filled) {
                gain_linear_.store(next, std::memory_order_relaxed);
                pending_gain_swap_.store(false, std::memory_order_relaxed);
            }
        }
        if (current != 1.0f || next != 1.0f) {
            float *samples = output;
            for (std::size_t i = 0; i < filled * channels; ++i)
                samples[i] *= i < split * channels ? current : next;
        }
        if (!spectrum_enabled_.load(std::memory_order_relaxed)) {
            equalizer_.process(output, filled, channels);
        } else {
            // Process in-place and keep the matching input samples in a bounded stack buffer.
            std::array<float, 256 * 4> paired;
            for (std::size_t offset = 0; offset < filled; offset += 256) {
                const auto count = std::min<std::size_t>(256, filled - offset);
                auto *chunk = output + offset * channels;
                for (std::size_t i = 0; i < count; ++i) {
                    paired[4 * i] = chunk[2 * i];
                    paired[4 * i + 1] = chunk[2 * i + 1];
                }
                equalizer_.process(chunk, count, channels);
                for (std::size_t i = 0; i < count; ++i) {
                    paired[4 * i + 2] = chunk[2 * i];
                    paired[4 * i + 3] = chunk[2 * i + 1];
                }
                if (spectrum_buffer_.available_read() + count > 8192) {
                    spectrum_buffer_.flush();
                } else {
                    spectrum_buffer_.push(paired.data(), count);
                }
            }
        }
    }

    if (filled && peak_meter_enabled_.load(std::memory_order_relaxed)) {
        std::array<float, 2> peaks{};
        for (std::size_t i = 0; i < filled; ++i) {
            peaks[0] = std::max(peaks[0], std::abs(output[i * channels]));
            peaks[1] = std::max(peaks[1], std::abs(output[i * channels + 1]));
        }
        // Retain the loudest sample across audio callbacks until the UI takes it.
        for (std::size_t channel = 0; channel < peaks.size(); ++channel) {
            auto &pending = output_peaks_[channel];
            float previous = pending.load(std::memory_order_relaxed);
            while (peaks[channel] > previous &&
                   !pending.compare_exchange_weak(previous, peaks[channel], std::memory_order_relaxed)) {}
        }
    }
    if (filled < frame_count)
        std::fill(output + filled * channels, output + frame_count * channels, 0.0f);
}

void AudioEngine::flush_ring()
{
    rb_.flush();
    spectrum_buffer_.flush();
}

void AudioEngine::push_frames(const float *frames, std::size_t count)
{
    if (count == 0)
        return;
    rb_.push(frames, count);
}

bool AudioEngine::configure_converter(std::uint64_t input_rate, std::uint64_t input_channels)
{
    if (converter_active_) {
        ma_data_converter_uninit(&converter_, nullptr);
        converter_active_ = false;
    }

    constexpr std::size_t chunk = 2048;
    input_scratch_.resize(chunk * static_cast<std::size_t>(input_channels));
    output_scratch_.resize(chunk * static_cast<std::size_t>(output_rate_ / input_rate + 2) * static_cast<std::size_t>(output_channels_));

    ma_data_converter_config config =
        ma_data_converter_config_init(ma_format_f32, ma_format_f32,
                                      static_cast<ma_uint32>(input_channels),
                                      static_cast<ma_uint32>(output_channels_),
                                      static_cast<ma_uint32>(input_rate),
                                      static_cast<ma_uint32>(output_rate_));
    if (ma_data_converter_init(&config, nullptr, &converter_) != MA_SUCCESS)
        return false;
    converter_rate_ = input_rate;
    converter_channels_ = input_channels;
    converter_active_ = true;
    return true;
}

bool AudioEngine::decode_ready() const
{
    if (!decoder_ || rb_.observed_generation() != rb_.generation())
        return false;
    if (splicing_.load(std::memory_order_relaxed))
        return splice_state_.load() != SpliceState::cancelled &&
            state_.load(std::memory_order_relaxed) == State::playing;
    if (decode_done_)
        return false;
    if (prebuffering_)
        return true;
    return state_.load(std::memory_order_relaxed) == State::playing;
}

std::size_t AudioEngine::decode_capacity() const
{
    return (direct_track_bits_ ? integer_scratch_.size() : output_scratch_.size()) / output_channels_;
}

void AudioEngine::decode_chunk()
{
    if (!decode_ready())
        return;

    constexpr std::size_t k_chunk = 2048;

    AudioDecoder *active = nullptr;
    {
        std::lock_guard lock(command_mutex_);
        active = splicing_.load(std::memory_order_relaxed) ? next_decoder_.get()
                                                           : decoder_.get();
    }
    if (!active)
        return;

    const std::uint64_t active_rate = static_cast<std::uint64_t>(active->sample_rate());
    const std::uint64_t active_channels = static_cast<std::uint64_t>(active->channels());
    if (!direct_track_bits_ && (active_rate != converter_rate_ || active_channels != converter_channels_) &&
        !configure_converter(active_rate, active_channels)) {
        {
            std::lock_guard lock(command_mutex_);
            if (splice_state_.load() == SpliceState::cancelled)
                return;
            if (splicing_.load(std::memory_order_relaxed)) {
                next_decoder_.reset();
                next_ready_ = false;
                clear_splice();
            }
        }
        flush_ring();
        consumed_.store(0, std::memory_order_relaxed);
        active_start_.store(0, std::memory_order_relaxed);
        state_.store(State::stopped, std::memory_order_relaxed);
        failed_ = true;
        finished_posted_ = true;
        if (!stopped_.load(std::memory_order_relaxed)) {
            std::function<void(Error)> on_error;
            {
                std::lock_guard lock(command_mutex_);
                on_error = on_error_;
            }
            if (on_error && dispatch_)
                dispatch_([on_error] { on_error(Error::conversion_failed); });
        }
        return;
    }

    const auto out_capacity = decode_capacity();
    if (rb_.available_read() + out_capacity > ring_capacity_)
        return;

    const std::uint64_t read = direct_track_bits_
        ? active->read_s32(integer_scratch_.data(), k_chunk)
        : active->read_f32(input_scratch_.data(), k_chunk);
    if (splicing_.load(std::memory_order_relaxed) && splice_state_.load() == SpliceState::cancelled)
        return;
    if (read == 0) {
        const bool stream_failed = active->failed();
        {
            std::lock_guard lock(command_mutex_);
            if (splice_state_.load() == SpliceState::cancelled)
                return;
            if (splicing_.load(std::memory_order_relaxed)) {
                next_decoder_.reset();
                next_ready_ = false;
                clear_splice();
            }
        }
        if (stream_failed) {
            flush_ring();
            consumed_.store(0, std::memory_order_relaxed);
            active_start_.store(0, std::memory_order_relaxed);
            state_.store(State::stopped, std::memory_order_relaxed);
            failed_ = true;
            finished_posted_ = true;
            if (!stopped_.load(std::memory_order_relaxed)) {
                std::function<void(Error)> on_error;
                {
                    std::lock_guard lock(command_mutex_);
                    on_error = on_error_;
                }
                if (on_error && dispatch_)
                    dispatch_([on_error] { on_error(Error::stream_failed); });
            }
            return;
        }
        decode_done_ = true;
        return;
    }

    if (direct_track_bits_) {
        rb_.push(integer_scratch_.data(), static_cast<std::size_t>(read));
        return;
    }

    if (!converter_active_) {
        push_frames(input_scratch_.data(), static_cast<std::size_t>(read));
        return;
    }

    ma_uint64 in_frames = read;
    ma_uint64 out_frames = out_capacity;
    ma_data_converter_process_pcm_frames(&converter_, input_scratch_.data(), &in_frames,
                                         output_scratch_.data(), &out_frames);
    push_frames(output_scratch_.data(), static_cast<std::size_t>(out_frames));
}

void AudioEngine::execute(Command command, const std::function<void(Error)> &on_error)
{
    switch (command.kind) {
    case Command::Kind::load: {
        reset_next();
        use_processing_ = command.use_processing;
        gain_linear_.store(std::pow(10.0f, command.gain_db / 20.0f), std::memory_order_relaxed);
        pending_gain_swap_.store(false, std::memory_order_relaxed);
        AudioDecoder *raw = nullptr;
        {
            std::lock_guard lock(command_mutex_);
            if (decoder_) {
                decoder_->cancel();
                retired_.push_back(std::move(decoder_));
            }
            decoder_ = std::move(command.decoder);
            decode_done_ = false;
            failed_ = false;
            finished_posted_ = false;
            raw = decoder_.get();
        }
        active_start_.store(0, std::memory_order_relaxed);
        state_.store(State::paused, std::memory_order_relaxed);
        flush_ring();
        consumed_.store(0, std::memory_order_relaxed);
        duration_ms_.store(0, std::memory_order_relaxed);

        if (!raw || (!command.already_open && !raw->open())) {
            {
                std::lock_guard lock(command_mutex_);
                decoder_.reset();
            }
            duration_ms_.store(0, std::memory_order_relaxed);
            state_.store(State::stopped);
            if (on_error && dispatch_ && !stopped_.load(std::memory_order_relaxed))
                dispatch_([on_error] { on_error(Error::decode_failed); });
            return;
        }
        decoder_rate_ = static_cast<std::uint64_t>(raw->sample_rate());
        if (direct_track_bits_ || direct_output_enabled()) {
            close_device();
            rb_.check_flush();
        }
        direct_track_bits_ = 0;
        auto status = use_processing_ && direct_output_enabled() ? DirectStatus::incompatible : DirectStatus::idle;
        if (direct_output_enabled() && !use_processing_) {
            const auto bits = raw->pcm_bits();
            if (!direct_armed_.load() || volume_.load() == 0.0f) {
                status = DirectStatus::volume_changed;
            } else if (bits == 0 || bits > 32 || raw->channels() != 2) {
                status = DirectStatus::incompatible;
            } else if (suspended()) {
                status = DirectStatus::unavailable;
            } else if (init_direct_device(decoder_rate_, bits)) {
                direct_track_bits_ = bits;
                output_rate_.store(decoder_rate_);
                status = DirectStatus::active;
            } else {
                status = !direct_armed_.load() ? DirectStatus::volume_changed :
                    direct_format_rejected_ ? DirectStatus::incompatible : DirectStatus::unavailable;
            }
        }
        if (status == DirectStatus::incompatible && command.retry_lossless && dispatch_) {
            set_direct_status(status);
            {
                std::lock_guard lock(command_mutex_);
                decoder_.reset();
            }
            dispatch_(std::move(command.retry_lossless));
            return;
        }
        const bool selected_device_missing = direct_output_enabled() && !use_processing_ && !active_output_;
        const bool strict_failure = selected_device_missing ||
            (direct_output_enabled() && direct_strict_.load() && !direct_track_bits_ && !use_processing_);
        set_direct_status(status, direct_track_bits_);
        if (strict_failure || (!direct_track_bits_ &&
            (!select_output_rate(decoder_rate_) ||
             !configure_converter(decoder_rate_, static_cast<std::uint64_t>(raw->channels()))))) {
            {
                std::lock_guard lock(command_mutex_);
                decoder_.reset();
            }
            duration_ms_.store(0, std::memory_order_relaxed);
            state_.store(State::stopped);
            if (on_error && dispatch_ && !stopped_.load(std::memory_order_relaxed)) {
                const auto error = strict_failure
                    ? (status == DirectStatus::volume_changed ? Error::direct_volume_blocked :
                        status == DirectStatus::incompatible ? Error::direct_incompatible : Error::direct_unavailable)
                    : (device_rate() ? Error::conversion_failed : Error::no_output_device);
                dispatch_([on_error, error] { on_error(error); });
            }
            return;
        }
        {
            std::lock_guard lock(command_mutex_);
            device_error_.clear();
            device_error_reported_.store(false);
        }
        if (direct_output_enabled() && !direct_track_bits_)
            publish_outputs();
        const auto duration = raw->total_frames() * 1000 / decoder_rate_;
        duration_ms_.store(duration, std::memory_order_relaxed);
        const auto position = std::min(command.target_ms, duration);
        if (position) {
            {
                std::lock_guard lock(command_mutex_);
                seeking_ = raw;
            }
            const bool seek_ok = raw->seek_frame(position * decoder_rate_ / 1000);
            {
                std::lock_guard lock(command_mutex_);
                seeking_ = nullptr;
            }
            if (!seek_ok && on_error && dispatch_)
                dispatch_([on_error] { on_error(Error::seek_failed); });
            if (seek_ok)
                consumed_.store(position * output_rate_.load() / 1000, std::memory_order_relaxed);
        }
        if (command.play && play_requested_.load()) {
            const std::uint64_t target_gen = rb_.generation();
            while (rb_.observed_generation() < target_gen && play_requested_.load() && !stopped_.load() &&
                   !suspended() && ma_device_get_state(&device_) == ma_device_state_started)
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            const auto k_start_buffer_frames = std::min(ring_capacity_ / 2, output_rate_.load() / 5);
            prebuffering_ = true;
            while (decode_ready() && !failed_ && play_requested_.load() && !stopped_.load() &&
                   !suspended() && rb_.available_read() < k_start_buffer_frames)
                decode_chunk();
            prebuffering_ = false;
        }
        if (!failed_ && !stopped_.load()) {
            if (command.play && play_requested_.load())
                state_.store(State::playing, std::memory_order_relaxed);
            if (command.on_loaded && dispatch_)
                dispatch_([loaded = std::move(command.on_loaded), output = rendered_ns(),
                           bits = raw->pcm_bits(), rate = static_cast<unsigned>(decoder_rate_)] {
                    loaded(output, bits, rate);
                });
        }
        return;
    }
    case Command::Kind::play: {
        const bool can_play = !direct_output_enabled() || !direct_strict_.load() || use_processing_ || direct_track_bits_;
        if (!play_requested_.load() || !can_play || !decoder_ || failed_)
            return;

        if (finished_posted_ && decode_done_)
            execute(Command{Command::Kind::seek, nullptr, false, 0}, on_error);

        std::lock_guard lock(command_mutex_);
        if (play_requested_.load())
            state_.store(State::playing, std::memory_order_relaxed);
        return;
    }
    case Command::Kind::pause:
        if (state() == State::playing)
            state_.store(State::paused, std::memory_order_relaxed);
        return;
    case Command::Kind::stop: {
        reset_next();
        {
            std::lock_guard lock(command_mutex_);
            if (decoder_) {
                decoder_->cancel();
                retired_.push_back(std::move(decoder_));
            }
        }
        active_start_.store(0, std::memory_order_relaxed);
        state_.store(State::stopped, std::memory_order_relaxed);
        flush_ring();
        consumed_.store(0, std::memory_order_relaxed);
        if (direct_track_bits_)
            close_device();
        else if (device_rate())
            set_direct_status(DirectStatus::idle);
        direct_track_bits_ = 0;
        return;
    }
    case Command::Kind::suspend:
    case Command::Kind::rebuild: {
        close_device();
        if (command.done)
            command.done->set_value();
        return;
    }
    case Command::Kind::refresh_outputs:
        update_outputs(command.default_changed);
        return;
    case Command::Kind::select_output:
        switch_output(command.output_key);
        return;
    case Command::Kind::set_direct_output: {
        direct_strict_.store(command.direct_strict);
        if (command.direct_enabled && !direct_requested())
            direct_armed_.store(true);
        direct_requested_.store(command.direct_enabled);
        if (command.direct_enabled)
            return;

        if (direct_track_bits_) {
            close_device();
            if (rb_.check_flush())
                equalizer_.reset();
            std::array<float, 4096> shared_samples;
            auto remaining = rb_.available_read();
            while (remaining > 0) {
                const auto frames = rb_.read(integer_scratch_.data(),
                    std::min<std::size_t>(remaining, shared_samples.size() / output_channels_));
                ma_pcm_s32_to_f32(shared_samples.data(), integer_scratch_.data(),
                                  frames * output_channels_, ma_dither_mode_none);
                rb_.push(shared_samples.data(), frames);
                remaining -= static_cast<ma_uint32>(frames);
            }
            direct_track_bits_ = 0;
            converter_rate_ = 0;
            std::lock_guard lock(equalizer_mutex_);
            equalizer_.publish(design_equalizer(equalizer_settings_, output_rate()));
            equalizer_.reset();
        }
        set_direct_status(DirectStatus::idle);
        return;
    }
    case Command::Kind::set_volume: {
        std::lock_guard lock(command_mutex_);
        if (!direct_track_bits_ && ma_device_get_state(&device_) == ma_device_state_started)
            ma_device_set_master_volume(&device_, volume_.load(std::memory_order_relaxed));
        return;
    }
    case Command::Kind::seek: {
        AudioDecoder *raw = nullptr;
        std::uint64_t rate = 0;
        {
            std::lock_guard lock(command_mutex_);
            if (!decoder_ || duration_ms_.load(std::memory_order_relaxed) == 0)
                return;
            raw = decoder_.get();
            rate = decoder_rate_;
            seeking_ = raw;
        }
        const bool was_playing = state_.load(std::memory_order_relaxed) == State::playing;
        state_.store(State::paused, std::memory_order_relaxed);
        flush_ring();
        detach_splice();
        decode_done_ = false;
        finished_posted_ = false;
        const std::uint64_t target_ms =
            std::min<std::uint64_t>(command.target_ms, duration_ms_.load(std::memory_order_relaxed));
        const bool ok = raw->seek_frame(target_ms * rate / 1000);
        {
            std::lock_guard lock(command_mutex_);
            seeking_ = nullptr;
        }
        if (!ok) {
            if (on_error && dispatch_)
                dispatch_([on_error] { on_error(Error::seek_failed); });
        }
        consumed_.store(active_start_.load(std::memory_order_relaxed) + target_ms * output_rate_ / 1000,
                        std::memory_order_relaxed);
        state_.store(was_playing ? State::playing : State::paused, std::memory_order_relaxed);
        return;
    }
    }
}

void AudioEngine::abandon_next()
{
    std::lock_guard lock(command_mutex_);
    discard_next();
    if (splice_state_.load() != SpliceState::cancelled)
        clear_splice();
}

void AudioEngine::reset_next()
{
    std::lock_guard lock(command_mutex_);
    discard_next();
    clear_splice();
}

void AudioEngine::clear_splice()
{
    splicing_ = false;
    pending_boundary_ = 0;
    cancelled_splice_flush_.reset();
    splice_boundary_frame_.store(no_boundary, std::memory_order_release);
    pending_gain_swap_.store(false, std::memory_order_relaxed);
    splice_state_ = SpliceState::pending;
}

bool AudioEngine::cancel_uncommitted_next()
{
    std::lock_guard lock(command_mutex_);
    if (advance_committed_)
        return false;
    if (splicing_.load(std::memory_order_relaxed)) {
        auto expected = SpliceState::pending;
        if (!splice_state_.compare_exchange_strong(expected, SpliceState::cancelled) &&
            expected == SpliceState::committed)
            return false;
        pending_gain_swap_.store(false, std::memory_order_relaxed);
    }
    discard_next();
    command_cv_.notify_one();
    return true;
}

void AudioEngine::acknowledge_advance()
{
    std::lock_guard lock(command_mutex_);
    advance_committed_ = false;
}

void AudioEngine::discard_next()
{
    if (pending_next_) {
        pending_next_->cancel();
        retired_.push_back(std::move(pending_next_));
    }
    pending_present_ = false;
    if (next_decoder_) {
        next_decoder_->cancel();
        retired_.push_back(std::move(next_decoder_));
    }
    next_ready_ = false;
    if (preparing_)
        preparing_->cancel();
    ++prepare_generation_;
    prepare_cv_.notify_one();
}

void AudioEngine::drain_retired()
{
    std::vector<std::unique_ptr<AudioDecoder>> dead;
    {
        std::lock_guard lock(command_mutex_);
        dead.swap(retired_);
    }
    dead.clear();
}

void AudioEngine::detach_splice()
{
    std::unique_ptr<AudioDecoder> next;
    AudioDecoder *next_raw = nullptr;
    std::uint64_t rate = 0;
    int decoder_channels = 0;
    {
        std::lock_guard lock(command_mutex_);
        if (!splicing_.load(std::memory_order_relaxed))
            return;
        next = std::move(next_decoder_);
        next_raw = next.get();
        next_ready_ = false;
        clear_splice();
        rate = decoder_rate_;
        if (decoder_)
            decoder_channels = decoder_->channels();
        seeking_ = next_raw;
    }
    if (next_raw)
        next_raw->seek_frame(0);
    configure_converter(rate, static_cast<std::uint64_t>(decoder_channels));
    std::lock_guard lock(command_mutex_);
    seeking_ = nullptr;
    if (!stopped_.load(std::memory_order_relaxed) && !next_ready_.load(std::memory_order_relaxed)) {
        next_decoder_ = std::move(next);
        next_ready_ = true;
    }
}

void AudioEngine::begin_splice()
{
    std::lock_guard lock(command_mutex_);
    if (!decode_done_ || splicing_.load(std::memory_order_relaxed) || !next_ready_.load(std::memory_order_relaxed) || !next_decoder_ || !decoder_)
        return;
    if (state_.load(std::memory_order_relaxed) != State::playing)
        return;

    if (!can_splice())
        return;

    if (!configure_converter(static_cast<std::uint64_t>(next_decoder_->sample_rate()),
                             static_cast<std::uint64_t>(next_decoder_->channels()))) {
        configure_converter(decoder_rate_, decoder_->channels());
        return;
    }
    std::uint64_t render_sequence;
    do {
        render_sequence = render_sequence_.load();
        pending_boundary_ = rb_.available_read() + consumed_.load(std::memory_order_relaxed);
    } while ((render_sequence & 1) || render_sequence != render_sequence_.load());

    splice_state_ = SpliceState::pending;
    splice_boundary_ns_.store(no_boundary, std::memory_order_relaxed);
    pending_gain_boundary_.store(pending_boundary_, std::memory_order_relaxed);
    pending_gain_linear_.store(std::pow(10.0f, next_gain_db_ / 20.0f),
                               std::memory_order_relaxed);
    pending_gain_swap_.store(true, std::memory_order_relaxed);
    splice_boundary_frame_.store(pending_boundary_, std::memory_order_release);
    splicing_ = true;
}

void AudioEngine::finish_cancelled_splice()
{
    if (splice_state_.load() != SpliceState::cancelled)
        return;
    std::lock_guard lock(command_mutex_);
    if (consumed_.load(std::memory_order_relaxed) < pending_boundary_ && rb_.available_read() != 0)
        return;

    if (!cancelled_splice_flush_) {
        flush_ring();
        cancelled_splice_flush_ = rb_.generation();
    }
    if (rb_.observed_generation() < *cancelled_splice_flush_)
        return;

    clear_splice();
}

void AudioEngine::complete_splice()
{
    std::function<void(std::uint64_t)> on_advanced;
    std::uint64_t boundary_ns = 0;
    {
        std::lock_guard lock(command_mutex_);
        if (!splicing_.load(std::memory_order_relaxed) || !next_decoder_)
            return;
        boundary_ns = splice_boundary_ns_.load();
        if (boundary_ns == no_boundary || consumed_.load(std::memory_order_relaxed) < pending_boundary_)
            return;
        splice_boundary_frame_.store(no_boundary, std::memory_order_release);

        decoder_ = std::move(next_decoder_);
        advance_committed_ = true;
        next_ready_ = false;
        splicing_ = false;
        gain_linear_.store(std::pow(10.0f, next_gain_db_ / 20.0f), std::memory_order_relaxed);
        pending_gain_swap_.store(false, std::memory_order_relaxed);
        active_start_.store(pending_boundary_, std::memory_order_relaxed);
        pending_boundary_ = 0;
        decoder_rate_ = static_cast<std::uint64_t>(decoder_->sample_rate());
        duration_ms_.store(decoder_->total_frames() * 1000 / decoder_rate_,
                           std::memory_order_relaxed);
        decode_done_ = false;
        finished_posted_ = false;
        on_advanced = on_advanced_;
    }
    if (on_advanced && dispatch_)
        dispatch_([on_advanced, boundary_ns] { on_advanced(boundary_ns); });
}

void AudioEngine::prepare_loop(std::stop_token stop)
{
    for (;;) {
        std::unique_ptr<AudioDecoder> decoder;
        std::uint64_t generation = 0;
        {
            std::unique_lock lock(command_mutex_);
            prepare_cv_.wait(lock, stop, [&] {
                return stopped_.load(std::memory_order_relaxed) || pending_next_;
            });
            if (stopped_.load(std::memory_order_relaxed) || stop.stop_requested())
                return;
            decoder = std::move(pending_next_);
            pending_present_ = false;
            generation = prepare_generation_;
            preparing_ = decoder.get();
        }
        prepare_busy_ = true;

        const bool opened = decoder->open();
        prepare_busy_ = false;

        {
            std::lock_guard lock(command_mutex_);
            preparing_ = nullptr;
            if (opened && generation == prepare_generation_) {
                if (next_decoder_) {
                    next_decoder_->cancel();
                    retired_.push_back(std::move(next_decoder_));
                }
                next_decoder_ = std::move(decoder);
                next_ready_ = true;
            } else if (decoder) {
                decoder->cancel();
                retired_.push_back(std::move(decoder));
            }
        }
    }
}

void AudioEngine::advance_after_drain(const std::function<void(Error)> &on_error)
{
    Command command{Command::Kind::load, nullptr, true};
    std::function<void(std::uint64_t)> on_advanced;
    {
        std::lock_guard lock(command_mutex_);
        if (!commands_.empty() || !next_decoder_ || can_splice())
            return;

        command.decoder = std::move(next_decoder_);
        advance_committed_ = true;
        command.gain_db = next_gain_db_;
        command.already_open = true;
        next_ready_ = false;
        on_advanced = on_advanced_;
    }
    if (on_advanced)
        command.on_loaded = [advanced = std::move(on_advanced)](std::uint64_t output, unsigned, unsigned) {
            advanced(output);
        };
    execute(std::move(command), on_error);
}

void AudioEngine::run(std::stop_token stop)
{
    std::optional<std::chrono::steady_clock::time_point> reopen_after;
    for (;;) {
        ensure_device_running(stop);

        Command command;
        bool has_command = false;
        std::function<void(std::uint64_t)> on_finished;
        std::function<void(Error)> on_error;
        {
            std::unique_lock lock(command_mutex_);
            command_cv_.wait_for(lock, stop, 10ms, [&] {
                if (stopped_.load(std::memory_order_relaxed) || !commands_.empty())
                    return true;
                if (!decode_ready())
                    return false;
                return rb_.available_read() + decode_capacity() <= ring_capacity_;
            });
            if (stopped_.load(std::memory_order_relaxed) || stop.stop_requested()) {
                for (auto &queued : commands_)
                    if (queued.done)
                        queued.done->set_value();
                return;
            }
            if (!commands_.empty()) {
                command = std::move(commands_.front());
                commands_.pop_front();
                has_command = true;
            }
            on_finished = on_finished_;
            on_error = on_error_;
        }

        if (has_command)
            execute(std::move(command), on_error);

        complete_splice();
        decode_chunk();
        finish_cancelled_splice();
        begin_splice();
        drain_retired();

        bool compatible_next = false;
        bool prepared_next = false;
        {
            std::lock_guard lock(command_mutex_);
            compatible_next = can_splice();
            prepared_next = next_decoder_ != nullptr;
        }
        const bool drained = !finished_posted_ && decode_done_ && !splicing_.load(std::memory_order_relaxed) &&
            rb_.available_read() == 0 && !compatible_next && !pending_present_.load(std::memory_order_relaxed) &&
            !prepare_busy_.load(std::memory_order_relaxed) && state() == State::playing &&
            !suspended() && device_rate() != 0;
        if (!drained) {
            reopen_after.reset();
        } else if (prepared_next || direct_track_bits_) {
            // The final callback may have submitted audio still buffered by the backend.
            const auto now = std::chrono::steady_clock::now();
            if (!reopen_after) {
                const auto buffered = std::uint64_t(device_.playback.internalPeriodSizeInFrames) *
                    device_.playback.internalPeriods;
                const auto rate = std::max(1u, device_rate());
                reopen_after = now + std::chrono::milliseconds((buffered * 1000 + rate - 1) / rate);
            }
            if (now >= *reopen_after) {
                reopen_after.reset();
                if (prepared_next && !direct_output_enabled() && !direct_track_bits_) {
                    advance_after_drain(on_error);
                } else {
                    finished_posted_ = true;
                    state_.store(State::paused);
                    if (direct_track_bits_)
                        close_device();
                    if (on_finished && dispatch_)
                        dispatch_([on_finished, output_ns = rendered_ns()] { on_finished(output_ns); });
                }
            }
        } else {
            reopen_after.reset();
            finished_posted_ = true;
            state_.store(State::paused, std::memory_order_relaxed);
            if (on_finished && dispatch_)
                dispatch_([on_finished, output_ns = rendered_ns()] { on_finished(output_ns); });
        }
    }
}

} // namespace slidal::audio
