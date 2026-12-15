#pragma once

#include "core/connect/mirror.h"
#include <optional>

namespace slidal
{

class PlayerController;
class ConnectMirror
{
  public:
    void clear()
    {
        published_.reset();
        entries_.reset();
    }
    std::optional<connect::MirrorSnapshot> snapshot(const PlayerController &player);
    bool select(PlayerController &player, std::uint64_t selection) const;

  private:
    struct Source {
        std::uint64_t track, queue;
        connect::QueueRepeat repeat;
        bool previous;
        bool operator==(const Source &) const = default;
    };
    static Source source(const PlayerController &player);
    std::optional<Source> published_;
    std::shared_ptr<const std::vector<connect::MirrorEntry>> entries_;
    std::uint32_t revision_{};
};

}
