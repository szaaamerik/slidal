#pragma once

#include "audio_decoder.h"
#include "equalizer.h"
#include "audio_ring_buffer.h"
#include "core/dispatch.h"

#include <miniaudio.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

namespace slidal::audio
{

class AudioEngine
{
  public:
    enum class State { stopped,
                       paused,
                       playing };

    enum class Error { no_output_device, conversion_failed, direct_unavailable, direct_incompatible, direct_volume_blocked, stream_failed, decode_failed, seek_failed };

    struct OutputDevice {
        std::string key;
        std::string name;
        bool is_default;
        bool operator==(const OutputDevice &) const = default;
    };

    enum class DirectStatus { idle, active, incompatible, unavailable, volume_changed };

    struct Outputs {
        DirectStatus direct_status{DirectStatus::idle};
        unsigned direct_bits{0};
        unsigned direct_rate{0};
        bool processed_fallback{false};
        std::vector<OutputDevice> devices;
        std::string preferred_key;
        std::string active_key;
        bool enumeration_failed{false};
        bool selection_failed{false};
        bool selection_finished{false};
        bool renegotiate{false};
    };

    explicit AudioEngine(Dispatcher dispatch, std::string preferred_output = {});
    ~AudioEngine();
    void shutdown();

    [[nodiscard]] bool ready() const { return init_ok_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::string device_error();

    void load(std::unique_ptr<AudioDecoder> decoder, bool play, float gain_db = 0.0f,
              std::function<void(std::uint64_t, unsigned, unsigned)> on_loaded = {},
              std::function<void()> retry_lossless = {},
              std::uint64_t position_ms = 0, bool use_processing = false);
    void load_next(std::unique_ptr<AudioDecoder> decoder, float gain_db = 0.0f);
    void abandon_next();
    bool cancel_uncommitted_next();
    void acknowledge_advance();
    void play();
    void pause();
    void stop();
    void seek_ms(std::uint64_t milliseconds);
    void set_equalizer(const EqSettings &settings);
    // Each spectrum frame contains pre-L, pre-R, post-L, post-R.
    void set_spectrum_enabled(bool enabled);
    std::size_t read_spectrum(std::span<float> paired);
    double output_rate() const { return static_cast<double>(output_rate_.load()); }
    unsigned device_rate() const { return device_rate_.load(); }
    void set_peak_meter_enabled(bool enabled);
    std::array<float, 2> take_output_peaks();
    std::uint64_t playback_generation() const { return rb_.generation(); }
    std::uint64_t spectrum_generation() const { return spectrum_buffer_.generation(); }
    void set_volume(float volume);
    void set_gain_db(float gain_db);
    void suspend();
    void resume();
    void set_system_sleeping(bool sleeping);
    void refresh_outputs(bool default_changed = false);
    void select_output(std::string key);
    void set_direct_output(bool enabled, bool strict);
    [[nodiscard]] bool direct_active() const { return direct_active_.load(); }
    [[nodiscard]] bool direct_requested() const { return direct_requested_.load(); }
    void set_on_outputs_changed(std::function<void(Outputs)> callback);

    [[nodiscard]] std::uint64_t position_ms() const;
    [[nodiscard]] std::uint64_t rendered_ns() const
    {
        return rendered_ns_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t duration_ms() const
    {
        return duration_ms_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] State state() const { return state_.load(std::memory_order_relaxed); }

    void set_on_finished(std::function<void(std::uint64_t)> on_finished);
    void set_on_advanced(std::function<void(std::uint64_t)> on_advanced);
    void set_on_error(std::function<void(Error)> on_error);

  private:
    struct Command {
        enum class Kind { load,
                          play,
                          pause,
                          stop,
                          seek,
                          suspend,
                          set_volume,
                          set_direct_output,
                          rebuild,
                          refresh_outputs,
                          select_output } kind;
        std::unique_ptr<AudioDecoder> decoder;
        bool play{false};
        std::uint64_t target_ms{0};
        float volume{0};
        float gain_db{0};
        std::shared_ptr<std::promise<void>> done;
        bool already_open{false};
        std::function<void(std::uint64_t, unsigned, unsigned)> on_loaded;
        std::function<void()> retry_lossless;
        std::string output_key;
        bool default_changed{false};
        bool direct_enabled{false};
        bool direct_strict{false};
        bool use_processing{false};
    };

    struct OutputEndpoint {
        OutputDevice device;
        ma_device_id id;
    };

    static void render_trampoline(ma_device *device, void *output, const void *input,
                                  ma_uint32 frame_count);
    void render(void *output, ma_uint32 frame_count, ma_format format);
    [[nodiscard]] bool direct_output_enabled() const { return direct_requested() && !preferred_output_.empty(); }
    bool init_direct_device(std::uint64_t rate, unsigned bits);
    void set_direct_status(DirectStatus status, unsigned bits = 0);
    void run(std::stop_token stop);
    bool ensure_audio_context();
    bool init_device(std::uint64_t rate, bool start = true);
    void close_device();
    bool enumerate_outputs();
    void update_outputs(bool default_changed);
    void switch_output(const std::string &key);
    void publish_outputs(bool selection_finished = false, bool selection_failed = false, bool renegotiate = false);
    bool select_output_rate(std::uint64_t rate);
    bool can_splice() const;
    void advance_after_drain(const std::function<void(Error)> &on_error);
    void ensure_device_running(std::stop_token stop);
    [[nodiscard]] bool suspended() const { return suspended_.load() || system_sleeping_.load(); }
    void execute(Command command, const std::function<void(Error)> &on_error);
    void decode_chunk();
    bool decode_ready() const;
    std::size_t decode_capacity() const;
    bool configure_converter(std::uint64_t input_rate, std::uint64_t input_channels);
    std::uint64_t converter_rate_{0};
    std::uint64_t converter_channels_{0};
    void flush_ring();
    void push_frames(const float *frames, std::size_t count);
    void prepare_loop(std::stop_token stop);
    void begin_splice();
    void complete_splice();
    void finish_cancelled_splice();
    void detach_splice();
    void discard_next();
    void reset_next();
    void clear_splice();
    void drain_retired();

    Dispatcher dispatch_;
    std::function<void(std::uint64_t)> on_finished_;
    std::function<void(std::uint64_t)> on_advanced_;
    std::atomic<std::uint64_t> rendered_ns_{0};
    std::function<void(Error)> on_error_;

    ma_device device_;
    ma_context audio_context_{};
    ma_context alsa_context_{};
    bool alsa_context_ready_{false};
    ma_context *context_for_output();
    std::atomic<bool> direct_requested_{false};
    std::atomic<bool> direct_strict_{false};
    std::atomic<bool> direct_armed_{true};
    std::atomic<bool> direct_active_{false};
    bool use_processing_{false};
    DirectStatus direct_status_{DirectStatus::idle};
    unsigned direct_bits_{0};
    bool direct_format_rejected_{false};
    unsigned direct_track_bits_{0};
    std::array<std::int32_t, 4096> integer_scratch_{};
    bool audio_context_ready_{false};
    std::vector<OutputEndpoint> output_endpoints_;
    std::string preferred_output_;
    std::optional<ma_device_id> active_output_;
    std::optional<ma_device_id> opened_output_;
    ma_backend opened_backend_{};
    bool resolve_preferred_output_{true};
    bool output_enumeration_failed_{false};
    std::function<void(Outputs)> on_outputs_changed_;
    ma_data_converter converter_;
    bool converter_active_{false};
    std::vector<float> input_scratch_;
    std::vector<float> output_scratch_;
    std::atomic<unsigned> device_rate_{0};
    std::atomic<std::uint64_t> output_rate_{48000};
    std::uint64_t output_channels_{2};
    std::uint64_t ring_capacity_{192000};
    AudioRingBuffer rb_;
    Equalizer equalizer_{static_cast<std::size_t>(output_channels_)};

    std::mutex equalizer_mutex_;
    EqSettings equalizer_settings_;

    std::array<float, 8192 * 4> spectrum_storage_{};
    AudioRingBuffer spectrum_buffer_{};
    bool spectrum_ready_{false};
    std::atomic<bool> spectrum_enabled_{false};

    std::atomic<bool> peak_meter_enabled_{false};
    std::array<std::atomic<float>, 2> output_peaks_{};

    bool prebuffering_{false};

    std::mutex command_mutex_;
    std::condition_variable_any command_cv_;
    std::deque<Command> commands_;
    std::atomic<bool> stopped_{false};
    std::atomic<bool> suspended_{false};
    std::atomic<bool> system_sleeping_{false};

    std::unique_ptr<AudioDecoder> decoder_;
    std::unique_ptr<AudioDecoder> pending_next_;
    std::atomic<bool> pending_present_{false};
    std::unique_ptr<AudioDecoder> next_decoder_;
    std::atomic<bool> next_ready_{false};
    std::atomic<bool> prepare_busy_{false};
    std::uint64_t prepare_generation_{0};
    std::condition_variable_any prepare_cv_;
    std::jthread prepare_;
    AudioDecoder *preparing_{nullptr};
    AudioDecoder *seeking_{nullptr};
    std::vector<std::unique_ptr<AudioDecoder>> retired_;

    std::atomic<bool> splicing_{false};
    enum class SpliceState { pending, committed, cancelled };
    std::atomic<SpliceState> splice_state_{SpliceState::pending};
    bool advance_committed_{false};
    std::optional<std::uint64_t> cancelled_splice_flush_;
    static constexpr auto no_boundary = std::uint64_t(-1);
    std::uint64_t pending_boundary_{0};
    std::atomic<std::uint64_t> splice_boundary_frame_{no_boundary};
    std::atomic<std::uint64_t> splice_boundary_ns_{no_boundary};
    std::atomic<std::uint64_t> render_sequence_{0};
    std::atomic<std::uint64_t> active_start_{0};

    std::uint64_t decoder_rate_{0};
    bool decode_done_{false};
    bool failed_{false};
    bool finished_posted_{false};
    std::atomic<std::uint64_t> consumed_{0};
    std::atomic<std::uint64_t> duration_ms_{0};
    std::atomic<bool> play_requested_{false};
    std::atomic<float> volume_{1.0f};
    std::atomic<float> gain_linear_{1.0f};
    std::atomic<float> pending_gain_linear_{1.0f};
    std::atomic<std::uint64_t> pending_gain_boundary_{0};
    std::atomic<bool> pending_gain_swap_{false};
    float next_gain_db_{0};
    std::atomic<bool> init_ok_{false};
    std::atomic<bool> device_error_reported_{false};
    std::string device_error_;
    std::atomic<State> state_{State::stopped};
    std::jthread worker_;
};

} // namespace slidal::audio
