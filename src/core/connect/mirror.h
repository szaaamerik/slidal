#pragma once

#include "core/connect/queue.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace slidal::connect
{

struct MirrorEntry {
    std::uint64_t media_id{};
    std::uint32_t queue_index{};
    std::uint8_t media_type{};
};

struct MirrorSnapshot {
    std::uint32_t revision{};
    std::string title;
    std::string artist;
    std::string album;
    std::shared_ptr<const std::vector<MirrorEntry>> entries;
    bool can_previous{};
    bool shuffled{};
    QueueRepeat repeat{QueueRepeat::off};
};

}
