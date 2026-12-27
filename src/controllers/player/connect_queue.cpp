#include "connect_queue.h"
#include "controllers/song_rows.h"

namespace slidal
{
void ConnectQueue::update_shuffle(std::optional<bool> shuffled)
{
    if (!shuffled) {
        model_.setting_failed(connect::QueueSetting::shuffle);
        return;
    }
    if (remote_shuffled_ == *shuffled)
        return;
    cancel_(true);
    invalidate();
    remote_shuffled_ = *shuffled;
    model_.set_shuffle(*shuffled);
    model_.set_queue_status(QueueStatus::Loading);
}

void ConnectQueue::update_repeat(std::optional<connect::QueueRepeat> mode)
{
    if (!mode) {
        model_.setting_failed(connect::QueueSetting::repeat);
        return;
    }
    if (*mode == connect::QueueRepeat::one)
        cancel_(true);
    remote_repeat_mode_ = *mode == connect::QueueRepeat::all   ? RepeatMode::All
                          : *mode == connect::QueueRepeat::one ? RepeatMode::One
                                                               : RepeatMode::Off;
    model_.set_repeat(remote_repeat_mode_);
}

void ConnectQueue::update_queue(connect::QueueUpdate update)
{
    using connect::QueuePhase;
    switch (update.phase) {
    case QueuePhase::begin:
        if (update.revision <= latest_revision_)
            return;
        cancel_(true);
        invalidate();
        latest_revision_ = incoming_revision_ = update.revision;
        remote_queue_available_ = true;
        replace_queue_on_page_ = true;
        model_.set_queue_status(QueueStatus::Loading);
        return;
    case QueuePhase::empty:
    case QueuePhase::clear:
        cancel_(false);
        invalidate();
        remote_queue_available_ = false;
        remote_shuffled_ = false;
        remote_repeat_mode_ = RepeatMode::Off;
        clear_rows();
        model_.set_remote(true);
        return;
    default:
        break;
    }
    if (!incoming_revision_ || update.revision != incoming_revision_)
        return;
    if (update.phase == QueuePhase::failed) {
        incoming_revision_ = 0;
        replace_queue_on_page_ = false;
        model_.set_queue_status(QueueStatus::Failed);
        return;
    }
    if (std::exchange(replace_queue_on_page_, false))
        clear_rows();
    if (update.phase == QueuePhase::done) {
        incoming_revision_ = 0;
        model_.set_queue_status(QueueStatus::Ready);
        return;
    }
    auto first = rows_.size();
    for (const auto &item : update.tracks) {
        auto song = to_song(item);
        rows_.push_back({song.track, song.item_id});
        model_.append(std::move(song));
    }
    displayed_queue_revision_ = update.revision;
    model_.set_jump(!rows_.empty());
    loader_.enqueue(first, std::move(update.tracks));
}

void ConnectQueue::clear_rows()
{
    rows_.clear();
    model_.clear();
}

void ConnectQueue::invalidate()
{
    displayed_queue_revision_ = 0;
    incoming_revision_ = 0;
    replace_queue_on_page_ = false;
    loader_.reset();
    model_.set_jump(false);
}

void ConnectQueue::advance(const slint::SharedString &id)
{
    if (!rows_.empty() && rows_.front().item_id == id) {
        rows_.pop_front();
        model_.advance();
    }
    invalidate();
}

void ConnectQueue::enrich(std::size_t first, const std::vector<tidal::Track> &tracks)
{
    for (std::size_t offset = 0; offset < tracks.size() && first + offset < rows_.size(); ++offset) {
        auto index = first + offset;
        auto &row = rows_[index];
        const auto &catalog = tracks[offset];
        if (std::string_view(row.item_id) != catalog.item_id || row.track.id != catalog.id)
            continue;
        auto song = to_song(catalog);
        if (song.track.cover_url.empty()) {
            song.track.cover_url = row.track.cover_url;
            song.track.artwork = row.track.artwork;
        }
        row.track = song.track;
        model_.enrich(index, std::move(song));
        if (index == 0)
            enriched_(row, displayed_queue_revision_);
    }
}

}
