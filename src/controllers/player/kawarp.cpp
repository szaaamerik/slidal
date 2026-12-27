#include "kawarp.h"
#include "cover_wave.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <type_traits>

namespace slidal
{
namespace
{
using ImageData = slint::cbindgen_private::types::Image;
static_assert(std::is_standard_layout_v<slint::Image> && sizeof(slint::Image) == sizeof(ImageData));
struct Frame {
    float progress, elapsed, clock;
    std::uint32_t width, height, cover_size;
};

extern "C" {
struct SharedRenderer;
SharedRenderer *slidal_kawarp_new(const slint::cbindgen_private::WindowAdapterRcOpaque *);
void slidal_kawarp_drop(SharedRenderer *);
void slidal_kawarp_reset(SharedRenderer *);
bool slidal_kawarp_render(SharedRenderer *, const slint::Image *, const slint::Image *,
                          const slint::Image *, const slint::Image *, const Frame *, ImageData *, ImageData *);
}

constexpr int blur_size = 128;
constexpr int frame_size = 384;
constexpr int grid_size = 64;
constexpr int cell_size = frame_size / grid_size;
static_assert(frame_size % grid_size == 0);

struct Color {
    float r, g, b;
    Color operator+(Color c) const { return {r + c.r, g + c.g, b + c.b}; }
    Color operator*(float s) const { return {r * s, g * s, b * s}; }
};

struct Point {
    float x, y;
    Point operator+(Point p) const { return {x + p.x, y + p.y}; }
    Point operator*(float s) const { return {x * s, y * s}; }
};

using Texture = std::array<Color, blur_size * blur_size>;

template <class T>
T mix(T a, T b, float t)
{
    return a * (1 - t) + b * t;
}

float smooth(float x)
{
    x = std::clamp(x, 0.f, 1.f);
    return x * x * (3 - 2 * x);
}

template <class Read>
Color sample(float x, float y, int width, int height, Read read)
{
    x = std::clamp(x, 0.f, float(width - 1));
    y = std::clamp(y, 0.f, float(height - 1));
    const int left = int(x), top = int(y);
    const int right = std::min(left + 1, width - 1), bottom = std::min(top + 1, height - 1);
    return mix(mix(read(left, top), read(right, top), x - left),
               mix(read(left, bottom), read(right, bottom), x - left), y - top);
}

Color sample(const Texture &texture, float x, float y)
{
    return sample(x, y, blur_size, blur_size, [&](int i, int j) { return texture[j * blur_size + i]; });
}

struct Album {
    slint::Image image;
    Texture blurred;
    float brightness = 1;

    bool prepare(const slint::Image &source, Texture &scratch)
    {
        if (image == source)
            return true;
        const auto pixels = source.to_rgba8();
        if (!pixels || !pixels->width() || !pixels->height())
            return false;
        const int width = pixels->width(), height = pixels->height();
        const auto read = [&](int x, int y) {
            const auto &p = pixels->cbegin()[y * width + x];
            return Color{p.r / 255.f, p.g / 255.f, p.b / 255.f};
        };
        float sum = 0;
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 16; ++x) {
                const auto c = read((2 * x + 1) * width / 32, (2 * y + 1) * height / 32);
                sum += c.r * 0.2126f + c.g * 0.7152f + c.b * 0.0722f;
            }
        }
        brightness = 0.3f / std::max(0.3f, sum * 0.75f / 256);
        for (int y = 0; y < blur_size; ++y) {
            for (int x = 0; x < blur_size; ++x) {
                const auto c = sample((x + 0.5f) * width / blur_size - 0.5f, (y + 0.5f) * height / blur_size - 0.5f,
                                      width, height, read);
                const float dark = 1 - smooth(2 * (c.r * 0.299f + c.g * 0.587f + c.b * 0.114f));
                blurred[y * blur_size + x] = mix(c, {0.157f, 0.157f, 0.235f}, dark * 0.15f);
            }
        }
        for (int pass = 0; pass < 6; ++pass) {
            const auto &input = pass % 2 ? scratch : blurred;
            auto &output = pass % 2 ? blurred : scratch;
            const float d = pass + 0.5f;
            for (int y = 0; y < blur_size; ++y) {
                for (int x = 0; x < blur_size; ++x) {
                    output[y * blur_size + x] = (sample(input, x - d, y - d) + sample(input, x + d, y - d) + sample(input, x - d, y + d) + sample(input, x + d, y + d)) * 0.25f;
                }
            }
        }
        image = source;
        return true;
    }
};

float fraction(float x)
{
    return x - std::floor(x);
}

int permute(int x)
{
    return ((x * 34 + 1) * x) % 289;
}

float simplex(float x, float y)
{
    constexpr float unskew = 0.211324865405187f;
    const float skew = (x + y) * 0.366025403784439f;
    const int i = int(std::floor(x + skew)), j = int(std::floor(y + skew));
    const float u = x - i + (i + j) * unskew, v = y - j + (i + j) * unskew;
    const int ix = (i % 289 + 289) % 289, iy = (j % 289 + 289) % 289;
    const auto corner = [&](int dx, int dy) {
        const float a = u - dx + (dx + dy) * unskew, b = v - dy + (dx + dy) * unskew;
        const float m = std::max(0.f, 0.5f - a * a - b * b);
        const int p = permute(permute(iy + dy) + ix + dx);
        const float k = 2 * fraction(p * (1.f / 41)) - 1;
        const float h = std::abs(k) - 0.5f, g = k - std::floor(k + 0.5f);
        return (m * m) * (m * m) * (1.7928429f - 0.8537347f * (g * g + h * h)) * (g * a + h * b);
    };
    return 130 * (corner(0, 0) + corner(u > v, u <= v) + corner(1, 1));
}

Point warp(float u, float v, float t)
{
    const float x = u - 0.5f, y = v - 0.5f;
    const float weight = 1 - smooth(std::sqrt(x * x + y * y) / 0.7f);
    const float dx = mix(simplex(u * 0.35f + t, v * 0.35f + t * 0.7f),
                         simplex(u * 0.9f + t * 1.2f + 100, v * 0.9f - t), 0.35f);
    const float dy = mix(simplex(u * 0.35f - t * 0.8f + 50, v * 0.35f + t * 0.5f + 50),
                         simplex(u * 0.9f - t, v * 0.9f + t * 1.1f + 100), 0.35f);
    return {(u + dx * weight) * blur_size - 0.5f, (v + dy * weight) * blur_size - 0.5f};
}

float lattice(float x, float y)
{
    x = fraction(x * 123.34f);
    y = fraction(y * 456.21f);
    const float d = x * (x + 45.32f) + y * (y + 45.32f);
    return fraction((x + d) * (y + d));
}

std::array<float, blur_size> wave_noise_row(float v, float time)
{
    std::array<float, blur_size> noise{};
    float y = v * 3 + time * 0.08f;
    float scale = 3, offset = 0;
    for (float amplitude : {0.5f, 0.25f, 0.125f, 0.0625f}) {
        const float j = std::floor(y), t = smooth(y - j);
        const auto column = [&](float i) { return mix(lattice(i, j), lattice(i, j + 1), t); };
        int cell = int(offset);
        float left = column(cell), right = column(cell + 1);
        for (int x = 0; x < blur_size; ++x) {
            const float u = (x + 0.5f) * scale / blur_size + offset;
            if (int(u) != cell) {
                cell = int(u);
                left = right;
                right = column(cell + 1);
            }
            noise[x] += amplitude * mix(left, right, smooth(u - cell));
        }
        y = y * 2.03f + 17.1f;
        scale *= 2.03f;
        offset = offset * 2.03f + 17.1f;
    }
    return noise;
}

void wave(const Texture &from, const Texture &to, Texture &result, float progress, float time)
{
    const float eased = smooth(progress);
    if (eased < 0.002f || eased > 0.998f) {
        result = eased < 0.5f ? from : to;
        return;
    }
    for (int y = 0; y < blur_size; ++y) {
        const float v = (y + 0.5f) / blur_size;
        const auto noise = wave_noise_row(v, time);
        const float edge = v * 0.26f + std::sin(v * 7 + time * 1.7f) * 0.045f + 0.2f - 1.4f * eased;
        for (int x = 0; x < blur_size; ++x) {
            const float u = (x + 0.5f) / blur_size;
            const float gap = u * 0.74f + edge + (noise[x] - 0.47f) * 0.16f;
            const float distance = std::abs(gap);
            const float ripple = std::sin(gap * 70 - time * 5) * std::exp(-distance * 7);
            const float shift = (std::exp(-distance * 9) * 0.07f + ripple * 0.018f) * blur_size;
            const float dx = 0.74f * shift, dy = 0.26f * shift;
            const float glow = std::exp(-distance * 30) * 0.12f;
            result[y * blur_size + x] = mix(sample(to, x - dx, y - dy), sample(from, x + dx, y + dy),
                                            smooth(gap / 0.06f + 0.5f)) *
                                            (1 + ripple * 0.18f) +
                                        Color{glow, glow, glow};
        }
    }
}

float filter_ease(float elapsed)
{
    const float x = std::clamp(elapsed / 0.8f, 0.f, 1.f);
    float t = x;
    for (int i = 0; i < 5; ++i)
        t -= (t * (0.75f + t * (t - 0.75f)) - x) / (0.75f + t * (3 * t - 1.5f));
    return t * (0.3f + t * (2.4f - 1.7f * t));
}

slint::Image draw(const Texture &texture, float clock, float brightness)
{
    slint::SharedPixelBuffer<slint::Rgba8Pixel> pixels(frame_size, frame_size);
    auto *output = pixels.begin();
    std::array<Point, grid_size + 1> top, bottom;
    const auto row = [&](auto &points, int y) {
        for (int x = 0; x <= grid_size; ++x)
            points[x] = warp(float(x) / grid_size, 1 - float(y) / grid_size, clock * 0.05f);
    };
    row(top, 0);
    std::uint32_t seed = std::uint32_t(clock * 60) + 1;
    for (int j = 0; j < grid_size; ++j) {
        row(bottom, j + 1);
        for (int line = 0; line < cell_size; ++line) {
            const int y = j * cell_size + line;
            const float v = (y + 0.5f) / frame_size - 0.5f;
            const float t = (line + 0.5f) / cell_size;
            Point left = mix(top[0], bottom[0], t);
            for (int i = 0; i < grid_size; ++i) {
                const Point right = mix(top[i + 1], bottom[i + 1], t);
                for (int k = 0; k < cell_size; ++k) {
                    const float u = (i * cell_size + k + 0.5f) / frame_size - 0.5f;
                    const auto p = mix(left, right, (k + 0.5f) / cell_size);
                    const auto color = sample(texture, p.x, p.y) * (1 - 0.3f * (u * u + v * v));
                    const float gray = color.r * 0.299f + color.g * 0.587f + color.b * 0.114f;
                    seed = seed * 1664525u + 1013904223u;
                    const float grain = (float(seed >> 16) / 65536 - 0.5f) * 0.015f;
                    const auto channel = [&](float c) {
                        const float value = (c * 1.25f - gray * 0.25f + grain) * 1.25f - 0.125f;
                        return std::uint8_t(std::clamp(value, 0.f, 1.f) * (brightness * 0.75f * 255) + 0.5f);
                    };
                    *output++ = {channel(color.r), channel(color.g), channel(color.b), 255};
                }
                left = right;
            }
        }
        top = bottom;
    }
    return slint::Image(std::move(pixels));
}
}

struct Kawarp::Cache {
    Album previous, current;
    Texture scratch;
};

struct Kawarp::GpuContext {
    std::unique_ptr<SharedRenderer, decltype(&slidal_kawarp_drop)> renderer;

    explicit GpuContext(const slint::Window &window)
        : renderer(slidal_kawarp_new(&window.window_handle().handle()), slidal_kawarp_drop)
    {
    }
};

Kawarp::Kawarp(const slint::Window &window, bool hardware_acceleration)
    : window_(window), gpu_(hardware_acceleration ? std::make_unique<GpuContext>(window) : nullptr)
{
}

Kawarp::~Kawarp() = default;

void Kawarp::reset()
{
    if (gpu_ && gpu_->renderer)
        slidal_kawarp_reset(gpu_->renderer.get());
    cache_.reset();
}

ArtworkFrame Kawarp::render(const slint::Image &previous, const slint::Image &current,
                            const slint::Image &outgoing, const slint::Image &shown,
                            float progress, float elapsed, float clock, int cover_size)
{
    ArtworkFrame result;
    if (gpu_ && gpu_->renderer && current.size().width) {
        const auto size = window_.size();
        const auto side = progress > 0 && progress < 1 && cover_size > 0 ? std::uint32_t(cover_size) : 0u;
        const Frame frame{progress, elapsed, clock, size.width, size.height, side};
        auto background = ImageData::ImageInner_None();
        auto cover = ImageData::ImageInner_None();
        if (slidal_kawarp_render(gpu_->renderer.get(), &previous, &current, &outgoing, &shown,
                                 &frame, &background, &cover)) {
            result.backdrop = slint::Image(background);
            result.cover = slint::Image(cover);
            cache_.reset();
        }
    }
    if (!result.backdrop.size().width && current.size().width)
        result.backdrop = render_cpu(previous, current, progress, elapsed, clock);
    if (cover_size > 0 && !result.cover.size().width)
        result.cover = cover_wave(outgoing, shown, progress);
    return result;
}

slint::Image Kawarp::render_cpu(const slint::Image &previous, const slint::Image &current,
                                float progress, float elapsed, float clock)
{
    if (!cache_)
        cache_ = std::make_unique<Cache>();
    auto &[from, to, scratch] = *cache_;
    const bool changing = progress < 1 && previous.size().width > 0;
    if (changing && to.image == previous && to.image != current)
        std::swap(from, to);
    if (!to.prepare(current, scratch))
        return {};
    if (!changing || !from.prepare(previous, scratch)) {
        from.image = {};
        return draw(to.blurred, clock, to.brightness);
    }
    wave(from.blurred, to.blurred, scratch, progress, elapsed);
    return draw(scratch, clock, mix(from.brightness, to.brightness, filter_ease(elapsed)));
}
}
