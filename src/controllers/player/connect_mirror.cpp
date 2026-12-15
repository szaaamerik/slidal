#include "connect_mirror.h"
#include "controllers/player_controller.h"
#include <limits>

namespace slidal
{
ConnectMirror::Source ConnectMirror::source(const PlayerController &player)
{
    const auto &queue = player.queue();
    const auto repeat = queue.repeat() == RepeatMode::All   ? connect::QueueRepeat::all
                        : queue.repeat() == RepeatMode::One ? connect::QueueRepeat::one
                                                            : connect::QueueRepeat::off;
    return {player.track_revision(), queue.revision(), repeat, queue.can_go_back()};
}

std::optional<connect::MirrorSnapshot> ConnectMirror::snapshot(const PlayerController &player)
{
    const auto next = source(player);
    if (published_ == next)
        return std::nullopt;
    const auto track = player.current_track();
    const auto &queue = player.queue();
    if (track.id <= 0 || track.is_uploaded) {
        published_ = next;
        entries_.reset();
        return connect::MirrorSnapshot{};
    }
    if (!published_ || !entries_ || next.track != published_->track || next.queue != published_->queue) {
        auto entries = std::make_shared<std::vector<connect::MirrorEntry>>();
        entries->reserve(queue.upcoming().size() + 1);
        entries->push_back({static_cast<std::uint64_t>(track.id), std::numeric_limits<std::uint32_t>::max(),
                            static_cast<std::uint8_t>(track.is_video)});
        for (std::size_t index = 0; index < queue.upcoming().size(); ++index) {
            const auto &entry = queue.upcoming()[index];
            if (entry.id > 0 && !entry.is_uploaded)
                entries->push_back({static_cast<std::uint64_t>(entry.id), static_cast<std::uint32_t>(index),
                                    static_cast<std::uint8_t>(entry.is_video)});
        }

        entries_ = std::move(entries);
    }
    published_ = next;
    connect::MirrorSnapshot snapshot;
    if (++revision_ == 0)
        ++revision_;
    snapshot.revision = revision_;
    snapshot.title = track.title;
    if (track.artists && track.artists->row_count() != 0) {
        if (const auto artist = track.artists->row_data(0))
            snapshot.artist = artist->name;
    }
    snapshot.album = track.album;
    snapshot.can_previous = next.previous;
    snapshot.shuffled = queue.shuffled();
    snapshot.repeat = next.repeat;
    snapshot.entries = entries_;
    return snapshot;
}

bool ConnectMirror::select(PlayerController &player, std::uint64_t selection) const
{
    const auto index = static_cast<std::uint32_t>(selection);
    if (!entries_ || (selection >> 32) != revision_ || published_ != source(player))
        return false;
    if (index == std::numeric_limits<std::uint32_t>::max())
        return true;
    if (index >= player.queue().upcoming().size())
        return false;
    player.play_queue_index(static_cast<int>(index));
    return true;
}

}
