#include "core/video/video_engine.h"

#ifdef SLIDAL_HAVE_GSTREAMER
#include <gst/app/gstappsink.h>
#include <gst/video/video.h>

#ifdef __GLIBC__
#include <malloc.h>
#endif

#include <limits>
#include <mutex>
#include <thread>
#endif

namespace slidal::video
{

#ifdef SLIDAL_HAVE_GSTREAMER
namespace
{

using Sample = std::unique_ptr<GstSample, decltype(&gst_sample_unref)>;

struct MappedFrame {
    GstVideoFrame frame{};
    bool mapped{false};

    ~MappedFrame()
    {
        if (mapped)
            gst_video_frame_unmap(&frame);
    }
};

} // namespace
#endif

struct VideoEngine::Impl {
    std::string error;
#ifdef SLIDAL_HAVE_GSTREAMER
    GstElement *pipeline{nullptr};
    GstElement *sink{nullptr};
    GstElement *scaling_filter{nullptr};
    GstPad *scaling_input{nullptr};
    std::pair<std::uint32_t, std::uint32_t> scaled_size{};
    std::mutex control_mutex;
    State state{State::stopped};
    bool buffering{false};
    std::function<void()> on_ended;

    std::mutex frame_mutex;
    Sample latest_sample{nullptr, gst_sample_unref};
    std::jthread worker;

    bool update_pipeline_state()
    {
        const auto target = state == State::playing && !buffering ? GST_STATE_PLAYING
                                                                  : GST_STATE_PAUSED;
        if (gst_element_set_state(pipeline, target) != GST_STATE_CHANGE_FAILURE)
            return true;

        error = "Could not start or resume the video pipeline";
        state = State::stopped;
        return false;
    }

    void run(std::stop_token stop)
    {
        GstBus *bus = gst_element_get_bus(pipeline);
        constexpr auto messages = static_cast<GstMessageType>(
            GST_MESSAGE_ERROR | GST_MESSAGE_EOS | GST_MESSAGE_BUFFERING);

        while (!stop.stop_requested()) {
            if (GstMessage *message = gst_bus_timed_pop_filtered(bus, 10 * GST_MSECOND, messages)) {
                handle_message(message);
                gst_message_unref(message);
            }

            Sample sample{gst_app_sink_try_pull_sample(GST_APP_SINK(sink), 0), gst_sample_unref};
            if (!sample)
                sample.reset(gst_app_sink_try_pull_preroll(GST_APP_SINK(sink), 0));
            if (sample) {
                std::lock_guard lock(frame_mutex);
                latest_sample.swap(sample);
            }
        }
        gst_object_unref(bus);
    }

    void handle_message(GstMessage *message)
    {
        std::function<void()> ended;
        {
            std::lock_guard lock(control_mutex);
            switch (GST_MESSAGE_TYPE(message)) {
            case GST_MESSAGE_ERROR: {
                GError *cause = nullptr;
                gst_message_parse_error(message, &cause, nullptr);
                error = g_error_matches(cause, GST_CORE_ERROR, GST_CORE_ERROR_MISSING_PLUGIN) ||
                        g_error_matches(cause, GST_STREAM_ERROR, GST_STREAM_ERROR_CODEC_NOT_FOUND)
                    ? "A GStreamer plugin required for this video is missing"
                    : "GStreamer could not play this video";
                g_clear_error(&cause);
                state = State::stopped;
                gst_element_set_state(pipeline, GST_STATE_PAUSED);
                break;
            }
            case GST_MESSAGE_BUFFERING: {
                gint percent = 0;
                gst_message_parse_buffering(message, &percent);
                const bool needs_buffering = percent < 100;
                if (buffering != needs_buffering) {
                    buffering = needs_buffering;
                    if (state == State::playing)
                        update_pipeline_state();
                }
                break;
            }
            case GST_MESSAGE_EOS:
                if (error.empty() && state != State::stopped) {
                    state = State::stopped;
                    ended = on_ended;
                }
                break;
            default:
                break;
            }
        }
        if (ended)
            ended();
    }
#endif
};

VideoEngine::VideoEngine() : impl_(std::make_unique<Impl>()) {}

VideoEngine::~VideoEngine()
{
    unload();
}

bool VideoEngine::load(const std::string &url, bool autoplay)
{
    unload();
#ifdef SLIDAL_HAVE_GSTREAMER
    impl_->error.clear();
    if (!gst_init_check(nullptr, nullptr, nullptr)) {
        impl_->error = "GStreamer initialization failed";
        return false;
    }

    // The HLS demuxer in GStreamer's Good plug-ins requires a streams-aware pipeline.
    impl_->pipeline = gst_element_factory_make("playbin3", nullptr);
    impl_->sink = gst_element_factory_make("appsink", nullptr);
    if (impl_->pipeline)
        gst_object_ref_sink(impl_->pipeline);
    if (impl_->sink)
        gst_object_ref_sink(impl_->sink);
    if (!impl_->pipeline || !impl_->sink) {
        impl_->error = "GStreamer playback or appsink plugin is missing";
        unload();
        return false;
    }

    GstCaps *caps = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, "RGBA", nullptr);
    g_object_set(impl_->sink, "caps", caps, "max-buffers", 1u, "drop", TRUE,
                 "wait-on-eos", FALSE, nullptr);
    gst_caps_unref(caps);
    g_object_set(impl_->pipeline, "uri", url.c_str(), "video-sink", impl_->sink, nullptr);

    if (auto *filter = gst_parse_bin_from_description_full(
            "videoscale ! capsfilter name=output caps-change-mode=delayed",
            TRUE, nullptr, GST_PARSE_FLAG_FATAL_ERRORS, nullptr)) {
        gst_object_ref_sink(filter);
        impl_->scaling_filter = gst_bin_get_by_name(GST_BIN(filter), "output");
        impl_->scaling_input = gst_element_get_static_pad(filter, "sink");
        if (impl_->scaling_filter && impl_->scaling_input)
            g_object_set(impl_->pipeline, "video-filter", filter, nullptr);
        gst_object_unref(filter);
    }

    impl_->state = autoplay ? State::playing : State::paused;
    if (!impl_->update_pipeline_state()) {
        unload();
        return false;
    }
    impl_->worker = std::jthread([impl = impl_.get()](std::stop_token stop) { impl->run(stop); });
    return true;
#else
    (void)url;
    (void)autoplay;
    impl_->error = "Video playback requires a Slidal build with GStreamer support";
    return false;
#endif
}

void VideoEngine::unload()
{
#ifdef SLIDAL_HAVE_GSTREAMER
    if (impl_->worker.joinable()) {
        impl_->worker.request_stop();
        impl_->worker.join();
    }
    impl_->latest_sample.reset();
    const bool had_pipeline = impl_->pipeline != nullptr;
    if (had_pipeline) {
        gst_element_set_state(impl_->pipeline, GST_STATE_NULL);
        gst_object_unref(std::exchange(impl_->pipeline, nullptr));
    }
    if (impl_->sink)
        gst_object_unref(std::exchange(impl_->sink, nullptr));
    gst_clear_object(&impl_->scaling_filter);
    gst_clear_object(&impl_->scaling_input);
    impl_->scaled_size = {};
    impl_->state = State::stopped;
    impl_->buffering = false;
#ifdef __GLIBC__
    // Decoder buffers can leave large free regions resident in glibc's thread arenas.
    if (had_pipeline)
        malloc_trim(0);
#endif
#endif
}

void VideoEngine::play()
{
#ifdef SLIDAL_HAVE_GSTREAMER
    std::lock_guard lock(impl_->control_mutex);
    if (impl_->pipeline && impl_->error.empty() && impl_->state != State::playing) {
        impl_->state = State::playing;
        impl_->update_pipeline_state();
    }
#endif
}

void VideoEngine::pause()
{
#ifdef SLIDAL_HAVE_GSTREAMER
    std::lock_guard lock(impl_->control_mutex);
    if (impl_->pipeline && impl_->state == State::playing) {
        impl_->state = State::paused;
        impl_->update_pipeline_state();
    }
#endif
}

bool VideoEngine::seek_ms([[maybe_unused]] std::uint64_t milliseconds)
{
#ifdef SLIDAL_HAVE_GSTREAMER
    if (impl_->pipeline && milliseconds <= std::numeric_limits<gint64>::max() / GST_MSECOND) {
        constexpr auto flags = static_cast<GstSeekFlags>(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE);
        return gst_element_seek_simple(impl_->pipeline, GST_FORMAT_TIME, flags,
                                       static_cast<gint64>(milliseconds * GST_MSECOND));
    }
#endif
    return false;
}

void VideoEngine::set_volume([[maybe_unused]] float amplitude)
{
#ifdef SLIDAL_HAVE_GSTREAMER
    if (impl_->pipeline)
        g_object_set(impl_->pipeline, "volume", static_cast<double>(std::clamp(amplitude, 0.0f, 1.0f)), nullptr);
#endif
}

void VideoEngine::set_muted([[maybe_unused]] bool muted)
{
#ifdef SLIDAL_HAVE_GSTREAMER
    if (impl_->pipeline)
        g_object_set(impl_->pipeline, "mute", static_cast<gboolean>(muted), nullptr);
#endif
}

std::uint64_t VideoEngine::position_ms() const
{
#ifdef SLIDAL_HAVE_GSTREAMER
    gint64 time = 0;
    if (impl_->pipeline && gst_element_query_position(impl_->pipeline, GST_FORMAT_TIME, &time) && time > 0)
        return static_cast<std::uint64_t>(time) / GST_MSECOND;
#endif
    return 0;
}

std::uint64_t VideoEngine::duration_ms() const
{
#ifdef SLIDAL_HAVE_GSTREAMER
    gint64 time = 0;
    if (impl_->pipeline && gst_element_query_duration(impl_->pipeline, GST_FORMAT_TIME, &time) && time > 0)
        return static_cast<std::uint64_t>(time) / GST_MSECOND;
#endif
    return 0;
}

VideoEngine::State VideoEngine::state() const
{
#ifdef SLIDAL_HAVE_GSTREAMER
    std::lock_guard lock(impl_->control_mutex);
    return impl_->state;
#else
    return State::stopped;
#endif
}

bool VideoEngine::failed() const
{
#ifdef SLIDAL_HAVE_GSTREAMER
    std::lock_guard lock(impl_->control_mutex);
#endif
    return !impl_->error.empty();
}

std::string VideoEngine::error() const
{
#ifdef SLIDAL_HAVE_GSTREAMER
    std::lock_guard lock(impl_->control_mutex);
#endif
    return impl_->error;
}

std::optional<VideoEngine::Frame>
VideoEngine::render_frame([[maybe_unused]] std::uint32_t display_width,
                          [[maybe_unused]] std::uint32_t display_height)
{
#ifdef SLIDAL_HAVE_GSTREAMER
    Sample sample{nullptr, gst_sample_unref};
    {
        std::lock_guard lock(impl_->frame_mutex);
        sample.swap(impl_->latest_sample);
    }
    if (sample) {
        GstVideoInfo info;
        if (!gst_video_info_from_caps(&info, gst_sample_get_caps(sample.get())) ||
            GST_VIDEO_INFO_FORMAT(&info) != GST_VIDEO_FORMAT_RGBA)
            return std::nullopt;

        auto source_width = static_cast<std::uint32_t>(GST_VIDEO_INFO_WIDTH(&info));
        auto source_height = static_cast<std::uint32_t>(GST_VIDEO_INFO_HEIGHT(&info));
        if (impl_->scaling_filter && impl_->scaling_input) {
            if (auto *caps = gst_pad_get_current_caps(impl_->scaling_input)) {
                GstVideoInfo source;
                const bool have_source = gst_video_info_from_caps(&source, caps);
                gst_caps_unref(caps);
                if (have_source && GST_VIDEO_INFO_WIDTH(&source) > 0 &&
                    GST_VIDEO_INFO_HEIGHT(&source) > 0) {
                    source_width = GST_VIDEO_INFO_WIDTH(&source);
                    source_height = GST_VIDEO_INFO_HEIGHT(&source);
                    const double scale = std::min(static_cast<double>(display_width) / source_width,
                                                  static_cast<double>(display_height) / source_height);
                    std::pair<std::uint32_t, std::uint32_t> size{};
                    if (scale > 0.0 && scale < 1.0) {
                        size = {std::max(1u, static_cast<std::uint32_t>(source_width * scale)),
                                std::max(1u, static_cast<std::uint32_t>(source_height * scale))};
                    }
                    if (size != impl_->scaled_size) {
                        auto *target = size.first
                            ? gst_caps_new_simple("video/x-raw", "width", G_TYPE_INT,
                                                  static_cast<int>(size.first), "height",
                                                  G_TYPE_INT, static_cast<int>(size.second), nullptr)
                            : gst_caps_new_any();
                        g_object_set(impl_->scaling_filter, "caps", target, nullptr);
                        gst_caps_unref(target);
                        impl_->scaled_size = size;
                    }
                }
            }
        }

        auto mapped = std::make_shared<MappedFrame>();
        auto &frame = mapped->frame;
        mapped->mapped =
            gst_video_frame_map(&frame, &info, gst_sample_get_buffer(sample.get()), GST_MAP_READ);
        if (!mapped->mapped)
            return std::nullopt;

        const auto width = static_cast<std::uint32_t>(GST_VIDEO_FRAME_WIDTH(&frame));
        const auto height = static_cast<std::uint32_t>(GST_VIDEO_FRAME_HEIGHT(&frame));
        return Frame{width, height, source_width, source_height,
                     static_cast<const unsigned char *>(GST_VIDEO_FRAME_PLANE_DATA(&frame, 0)),
                     GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 0), std::move(mapped)};
    }
#endif
    return std::nullopt;
}

void VideoEngine::set_on_ended([[maybe_unused]] std::function<void()> on_ended)
{
#ifdef SLIDAL_HAVE_GSTREAMER
    std::lock_guard lock(impl_->control_mutex);
    impl_->on_ended = std::move(on_ended);
#endif
}

} // namespace slidal::video
