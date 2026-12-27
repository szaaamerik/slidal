#pragma once

#include <slint.h>
#include <algorithm>
#include <array>
#include <cmath>

namespace slidal
{
template <typename Pixel>
slint::Image render_cover_wave(const slint::SharedPixelBuffer<Pixel> &from,
                               const slint::SharedPixelBuffer<Pixel> &to, float progress)
{
    constexpr int size = 384;
    const float time = progress * 3;
    const float front = 1.4f * progress * progress * (3 - 2 * progress) - 0.2f;
    struct Ripple {
        float offset;
        float gain;
        float light;
        float mix;
    };
    constexpr int resolution = 1024;
    std::array<Ripple, resolution + 1> profile;
    for (int i = 0; i <= resolution; ++i) {
        const float gap = float(i) / resolution - 0.5f;
        const float distance = std::abs(gap);
        const float bulge = std::exp(-distance * 9);
        const float ripple = std::sin(gap * 70 - time * 5) * std::exp(-distance * 7);
        const float shine = std::exp(-distance * 45) * 1.4f + std::exp(-distance * 8) * 0.25f;
        const float mix = std::clamp(0.5f - gap * 50, 0.f, 1.f);
        profile[i] = {bulge * 0.07f + ripple * 0.018f, 1 + ripple * 0.18f,
                      shine * 70, mix * mix * (3 - 2 * mix)};
    }

    auto sample = [](const auto &pixels, float u, float v) {
        const auto x = std::clamp(int(u * pixels.width()), 0, int(pixels.width()) - 1);
        const auto y = std::clamp(int(v * pixels.height()), 0, int(pixels.height()) - 1);
        return pixels.cbegin()[y * pixels.width() + x];
    };

    slint::SharedPixelBuffer<slint::Rgb8Pixel> frame(size, size);
    auto *output = frame.begin();
    for (int y = 0; y < size; ++y) {
        const float v = (y + 0.5f) / size;
        const float edge = v * 0.26f - front + 0.045f * std::sin(v * 7 + time * 1.7f) + 0.018f * std::sin(v * 19 - time * 3) + 0.006f * std::sin(v * 53 + time * 4);
        for (int x = 0; x < size; ++x) {
            const float u = (x + 0.5f) / size;
            const float gap = u * 0.74f + edge;
            if (std::abs(gap) >= 0.5f) {
                const auto pixel = sample(gap < 0 ? to : from, u, v);
                *output++ = {pixel.r, pixel.g, pixel.b};
                continue;
            }
            const auto &wave = profile[int((gap + 0.5f) * resolution)];
            const float dx = wave.offset * 0.74f;
            const float dy = wave.offset * 0.26f;
            const auto a = sample(from, u + dx, v + dy);
            const auto b = sample(to, u - dx, v - dy);
            auto channel = [&](float old_value, float new_value) {
                const float value = (old_value + (new_value - old_value) * wave.mix) * wave.gain;
                return static_cast<std::uint8_t>(std::min(255.f, value + wave.light * (1 - value * 0.0025f)));
            };
            *output++ = {channel(a.r, b.r), channel(a.g, b.g), channel(a.b, b.b)};
        }
    }
    return slint::Image(std::move(frame));
}

inline slint::Image cover_wave(const slint::Image &previous, const slint::Image &next, float progress)
{
    if (progress <= 0)
        return previous;
    if (progress >= 1 || !previous.size().width || !previous.size().height || !next.size().width || !next.size().height)
        return next;

    const auto from = previous.to_rgb8();
    const auto to = next.to_rgb8();
    if (from && to)
        return render_cover_wave(*from, *to, progress);

    const auto from_rgba = previous.to_rgba8();
    const auto to_rgba = next.to_rgba8();
    if (!from_rgba || !to_rgba)
        return next;
    return render_cover_wave(*from_rgba, *to_rgba, progress);
}
}
