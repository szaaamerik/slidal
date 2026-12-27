#pragma once

#include <algorithm>
#include <cmath>

namespace slidal::audio
{

enum class VolumeCurve { perceptual,
                         linear };

inline constexpr double k_perceptual_range_db = 60.0;

[[nodiscard]] inline double gain_from_volume(double percent, VolumeCurve curve)
{
    if (percent <= 0.0)
        return 0.0;
    const double level = std::min(percent, 100.0) / 100.0;
    if (curve == VolumeCurve::linear)
        return level;
    return std::pow(10.0, (level - 1.0) * k_perceptual_range_db / 20.0);
}

[[nodiscard]] inline double volume_from_gain(double gain, VolumeCurve curve)
{
    if (gain <= 0.0)
        return 0.0;
    const double level = curve == VolumeCurve::linear ? gain : 1.0 + 20.0 * std::log10(gain) / k_perceptual_range_db;
    return std::clamp(level * 100.0, 0.0, 100.0);
}

[[nodiscard]] inline int displayed_volume(double percent)
{
    if (percent <= 0.0)
        return 0;
    if (percent >= 100.0)
        return 100;
    // 0% must mean silent and 100% must mean unity gain, which bit-perfect output requires.
    return std::clamp(static_cast<int>(std::lround(percent)), 1, 99);
}

} // namespace slidal::audio
