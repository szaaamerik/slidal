#pragma once

#include "queue_model.h"
#include "queue_metadata_loader.h"
#include "playback_start.h"
#include "core/connect/queue.h"

namespace slidal
{

class ConnectQueue
{
  public:
    using Invalidate = std::function<void(bool)>;
    using Enriched = std::function<void(const UpcomingTrack &, std::uint64_t)>;
    ConnectQueue(QueueModel &model, tidal::TidalClient &client, Invalidate cancel, Enriched enriched)
        : model_(model), cancel_(std::move(cancel)), enriched_(std::move(enriched)),
          loader_(client, [this](std::size_t first, const auto &tracks) { enrich(first, tracks); })
    {
        model_.set_remote(true);
    }
    ConnectQueue(const ConnectQueue &) = delete;
    ConnectQueue &operator=(const ConnectQueue &) = delete;
    void update_shuffle(std::optional<bool> shuffled);
    void update_repeat(std::optional<connect::QueueRepeat> mode);
    void update_queue(connect::QueueUpdate update);
    void advance(const slint::SharedString &id);
    void invalidate();
    bool available() const { return remote_queue_available_; }
    bool shuffled() const { return remote_shuffled_; }
    RepeatMode repeat() const { return remote_repeat_mode_; }
    std::uint64_t revision() const { return displayed_queue_revision_; }
    const UpcomingTrack *at(std::size_t index) const { return index < rows_.size() ? &rows_[index] : nullptr; }

  private:
    void clear_rows();
    QueueModel &model_;
    void enrich(std::size_t first, const std::vector<tidal::Track> &tracks);
    Invalidate cancel_;
    Enriched enriched_;
    QueueMetadataLoader loader_;
    std::uint64_t latest_revision_{};
    std::uint64_t incoming_revision_{};
    std::deque<UpcomingTrack> rows_;
    bool replace_queue_on_page_{};
    bool remote_queue_available_{};
    bool remote_shuffled_{};
    RepeatMode remote_repeat_mode_{RepeatMode::Off};
    std::uint64_t displayed_queue_revision_{};
};

}
