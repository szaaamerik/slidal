#pragma once
#include <cstdint>

namespace slidal::playback
{
enum class PlaybackState : std::uint8_t { idle, buffering, paused, playing, ended, failed };
enum class PlaybackFailure : std::uint8_t { none, unavailable, temporary, authentication, permanent };

struct PlaybackStatus {
    std::uint64_t position_ms{};
    std::uint64_t duration_ms{};
    PlaybackState state{PlaybackState::idle};
    std::uint8_t volume{};
    bool muted{};
    PlaybackFailure failure{PlaybackFailure::none};
    bool requested{};
};

}
