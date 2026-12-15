#pragma once

#include "core/connect/load_track.h"
#include "core/playback_status.h"

namespace slidal::connect
{

enum class PlaybackAction : std::uint8_t {
    play = 1,
    pause,
    seek,
    stop,
    set_volume,
    set_mute,
    retry,
    next,
    previous,
    select,
    set_shuffle,
    set_repeat
};
using playback::PlaybackFailure;
using playback::PlaybackState;
struct PlaybackStatus : playback::PlaybackStatus {
    std::uint64_t failure_id{};
    bool autoplay{};
    bool desktop{};
};

using PlaybackControlSink =
    std::function<void(std::uint64_t, PlaybackAction, std::uint64_t, bool, std::stop_token, LoadCompletion)>;

}
