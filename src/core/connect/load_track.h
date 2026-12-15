#pragma once

#include <cstdint>
#include <functional>
#include <stop_token>
#include "core/tidal/models.h"

namespace slidal::connect
{

struct LoadTrack {
    int track_id{};
    std::uint64_t position_ms{};
    bool autoplay{true};
    std::stop_token stop;
    std::uint64_t session{};
    bool queue_step{};
    tidal::Track metadata;
};

enum class LoadResult {
    accepted,
    unavailable,
    invalid_track,
    track_lookup_failed,
    cancelled,
};

using LoadCompletion = std::function<void(LoadResult)>;
using LoadTrackSink = std::function<void(LoadTrack, LoadCompletion)>;

}
