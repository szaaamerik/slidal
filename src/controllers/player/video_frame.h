#pragma once

#include "core/video/video_engine.h"
#include <slint.h>
#include <cstring>

namespace slidal
{
inline slint::Image video_frame_image(const video::VideoEngine::Frame &frame)
{
    const auto row_bytes = static_cast<std::size_t>(frame.width) * sizeof(slint::Rgba8Pixel);
    slint::SharedPixelBuffer<slint::Rgba8Pixel> buffer;
    if (frame.stride == static_cast<std::ptrdiff_t>(row_bytes)) {
        buffer = {frame.width, frame.height, reinterpret_cast<const slint::Rgba8Pixel *>(frame.rgba)};
    } else {
        buffer = {frame.width, frame.height};
        auto *destination = buffer.begin();
        for (std::uint32_t row = 0; row < frame.height; ++row) {
            std::memcpy(destination + static_cast<std::size_t>(row) * frame.width,
                        frame.rgba + static_cast<std::ptrdiff_t>(row) * frame.stride, row_bytes);
        }
    }
    return slint::Image(std::move(buffer));
}
}
