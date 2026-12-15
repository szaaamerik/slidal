#pragma once
#include "app-window.h"
#include "core/playback_status.h"

namespace slidal
{
struct PlaybackStart {
    std::uint64_t position_ms{};
    bool autoplay{true};
    bool use_processing{};
};
struct UpcomingTrack {
    Track track;
    slint::SharedString item_id;
};

}
