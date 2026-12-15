#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>
#include "core/tidal/models.h"

namespace slidal::connect
{

enum class QueuePhase : std::uint8_t { begin, page, done, failed, clear, empty };
enum class QueueAction : std::uint8_t { next = 1, previous, select, shuffle_off, shuffle_on, repeat_off, repeat_one, repeat_all, advanced };
enum class QueueRepeat : std::uint8_t { off, one, all };
enum class QueueSetting : std::uint8_t { shuffle, repeat };

struct QueueCommand {
    QueueAction action;
    std::uint64_t revision{};
    std::string item_id;
};

struct QueueUpdate {
    std::uint64_t session{};
    std::uint64_t revision{};
    QueuePhase phase{};
    std::vector<tidal::Track> tracks;
};

using QueueSink = std::function<void(QueueUpdate)>;
using QueueSettingSink = std::function<void(std::uint64_t, QueueSetting, std::uint8_t)>;

}
