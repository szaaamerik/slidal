#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace slidal::video
{

// MF's video processor drops to a ~2 ms scaler path beyond a 2x downscale.
constexpr double k_min_output_scale = 0.5;

[[nodiscard]] inline std::pair<std::uint32_t, std::uint32_t>
output_size(std::uint32_t source_width, std::uint32_t source_height,
            std::uint32_t display_width, std::uint32_t display_height)
{
    if (source_width == 0 || source_height == 0 || display_width == 0 || display_height == 0)
        return {source_width, source_height};

    const double scale = std::min({1.0, static_cast<double>(display_width) / source_width,
                                   static_cast<double>(display_height) / source_height});
    const double effective = std::max(scale, k_min_output_scale);
    return {std::max(1u, static_cast<std::uint32_t>(std::lround(source_width * effective))),
            std::max(1u, static_cast<std::uint32_t>(std::lround(source_height * effective)))};
}

class VideoEngine
{
  public:
    struct Frame {
        std::uint32_t width{0};
        std::uint32_t height{0};
        std::uint32_t source_width{0};
        std::uint32_t source_height{0};
        // Points to the first row. The owner keeps the pixels valid until the Frame is released.
        const unsigned char *rgba{nullptr};
        std::ptrdiff_t stride{0};
        std::shared_ptr<const void> owner;
    };

    enum class State { stopped,
                       paused,
                       playing };

    VideoEngine();
    ~VideoEngine();
    VideoEngine(const VideoEngine &) = delete;
    VideoEngine &operator=(const VideoEngine &) = delete;

    [[nodiscard]] bool load(const std::string &url, bool autoplay = true);
    void unload();
    void play();
    void pause();
    bool seek_ms(std::uint64_t milliseconds);
    void set_volume(float amplitude);
    void set_muted(bool muted);

    [[nodiscard]] std::uint64_t position_ms() const;
    [[nodiscard]] std::uint64_t duration_ms() const;
    [[nodiscard]] State state() const;
    [[nodiscard]] bool failed() const;
    [[nodiscard]] std::string error() const;
    // Adopts the display size for the internal render thread and returns the newest
    // frame since the previous call, if one is ready. The returned frame can retain
    // engine-owned pixels until the caller has copied them.
    [[nodiscard]] std::optional<Frame> render_frame(std::uint32_t display_width = 0,
                                                    std::uint32_t display_height = 0);
    void set_on_ended(std::function<void()> on_ended);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace slidal::video
