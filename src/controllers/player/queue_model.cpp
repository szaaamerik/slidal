#include "queue_model.h"
#include <numeric>

namespace slidal
{
namespace
{
constexpr std::size_t k_queue_cover_hydrate_limit = 200;
Song queue_song(const CoverLoader &covers, const Track &track)
{
    Song song;
    song.track = track;
    song.cover = covers.get(track.cover_url);
    return song;
}

}

void QueueModel::set_remote(bool remote)
{
    window_->global<Player>().set_queue_editable(!remote);
    set_shuffle(!remote && local_.shuffled());
    set_repeat(remote ? RepeatMode::Off : local_.repeat());
    set_jump(!remote);
    set_queue_status(QueueStatus::Ready);
    if (remote)
        clear();
    else
        rebuild_queue_model();
}

void QueueModel::setting_failed(connect::QueueSetting setting)
{
    auto &messages = window_->global<UiMessages>();
    window_->global<Notifier>().invoke_show(setting == connect::QueueSetting::shuffle
                                                ? messages.invoke_could_not_change_connect_shuffle()
                                                : messages.invoke_could_not_change_connect_repeat(),
                                            NotificationSeverity::Error);
}

void QueueModel::rebuild_queue_model()
{
    std::vector<Song> rows;
    rows.reserve(local_.upcoming().size());
    for (const Track &track : local_.upcoming())
        rows.push_back(queue_song(covers_, track));
    queue_model_->set_vector(std::move(rows));
    update_queue_runtime();
}

void QueueModel::move_queue_row(std::size_t from, std::size_t to)
{
    const auto moved = queue_model_->row_data(from);
    if (!moved || to >= queue_model_->row_count())
        return;
    for (std::size_t index = from; index < to; ++index)
        queue_model_->set_row_data(index, *queue_model_->row_data(index + 1));
    for (std::size_t index = from; index > to; --index)
        queue_model_->set_row_data(index, *queue_model_->row_data(index - 1));
    queue_model_->set_row_data(to, *moved);
    for (std::size_t index = std::min(from, to); index <= std::max(from, to); ++index)
        request_cover(queue_model_, index);
}

bool QueueModel::rebuild_is_cheaper(PlaybackQueue::Range range) const
{
    if (range.count <= 1)
        return false;
    const auto shifted_rows = queue_model_->row_count() - range.first;
    return shifted_rows > local_.upcoming().size() / range.count;
}

void QueueModel::insert_queue_rows(PlaybackQueue::Range range)
{
    const auto [index, count] = range;
    if (rebuild_is_cheaper(range)) {
        rebuild_queue_model();
    } else {
        for (std::size_t offset = 0; offset < count; ++offset)
            queue_model_->insert(index + offset, queue_song(covers_, local_.upcoming()[index + offset]));
        update_queue_runtime();
    }
    for (std::size_t offset = 0; offset < std::min(count, k_queue_cover_hydrate_limit); ++offset)
        request_cover(queue_model_, index + offset);
}

void QueueModel::remove_queue_rows(PlaybackQueue::Range range)
{
    const auto [index, count] = range;
    if (rebuild_is_cheaper(range)) {
        rebuild_queue_model();
        return;
    }
    for (std::size_t offset = 0; offset < count; ++offset)
        queue_model_->erase(index);
    update_queue_runtime();
}

void QueueModel::update_queue_runtime()
{
    const std::uint64_t runtime =
        std::accumulate(local_.upcoming().begin(), local_.upcoming().end(), std::uint64_t{0},
                        [](std::uint64_t sum, const Track &track) {
                            return sum + static_cast<std::uint64_t>(std::max(track.duration, 0));
                        });
    auto &player = window_->global<Player>();
    player.set_queue_runtime_seconds(static_cast<int>(runtime));
    player.set_queue_can_undo_clear(false);
}

void QueueModel::request_cover(const std::shared_ptr<slint::VectorModel<Song>> &model, std::size_t index)
{
    const auto song = model->row_data(index);
    if (!song || song->track.cover_url.empty() || song->cover.size().width != 0)
        return;

    covers_.when_ready(
        std::string{song->track.cover_url}, [model, index, url = song->track.cover_url](slint::Image image) {
            auto row = model->row_data(index);
            if (!row || std::string_view(row->track.cover_url) != std::string_view(url) || row->cover.size().width != 0)
                return;
            row->cover = std::move(image);
            model->set_row_data(index, *row);
        });
}

void QueueModel::hydrate_queue_covers()
{
    if (const auto size = queue_model_->row_count(); size != 0) {
        const auto start = queue_cover_cursor_ % size;
        const auto count = std::min(k_queue_cover_hydrate_limit, size - start);
        for (std::size_t offset = 0; offset < count; ++offset)
            request_cover(queue_model_, start + offset);
        queue_cover_cursor_ = (start + count) % size;
    }

    for (std::size_t index = 0; index < history_model_->row_count(); ++index)
        request_cover(history_model_, index);
}

void QueueModel::sync_history_model()
{
    std::vector<Song> rows;
    rows.reserve(local_.history().size());
    for (const Track &track : local_.history())
        rows.push_back(queue_song(covers_, track));
    history_model_->set_vector(std::move(rows));
    if (!local_.history().empty())
        request_cover(history_model_, local_.history().size() - 1);
}

void QueueModel::append(Song song)
{
    song.cover = covers_.get(song.track.cover_url);
    queue_model_->push_back(std::move(song));
    request_cover(queue_model_, queue_model_->row_count() - 1);
}

void QueueModel::enrich(std::size_t index, Song enriched)
{
    const auto song = queue_model_->row_data(index);
    if (!song)
        return;
    if (enriched.track.cover_url.empty()) {
        enriched.track.cover_url = song->track.cover_url;
        enriched.track.artwork = song->track.artwork;
    }
    const bool cover_changed = std::string_view(enriched.track.cover_url) != std::string_view(song->track.cover_url);
    enriched.cover = cover_changed ? covers_.get(enriched.track.cover_url) : song->cover;
    queue_model_->set_row_data(index, enriched);
    if (cover_changed)
        request_cover(queue_model_, index);
}

}
