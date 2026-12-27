#pragma once

#include "app-window.h"
#include "playback_queue.h"
#include "controllers/cover_loader.h"
#include "core/connect/queue.h"

namespace slidal
{

class QueueModel
{
  public:
    QueueModel(const PlaybackQueue &local, CoverLoader &covers, slint::ComponentHandle<AppWindow> window)
        : local_(local), covers_(covers), window_(std::move(window))
    {
        auto &player = window_->global<Player>();
        player.set_queue(queue_model_);
        player.set_history(history_model_);
        player.on_queue_panel_opened([this] { hydrate_queue_covers(); });
    }
    void set_remote(bool remote);
    void set_jump(bool enabled) { window_->global<Player>().set_queue_can_jump(enabled); }
    void set_queue_status(QueueStatus status) { window_->global<Player>().set_queue_status(status); }
    void set_shuffle(bool shuffled) { window_->global<Player>().set_is_shuffled(shuffled); }
    void set_repeat(RepeatMode mode) { window_->global<Player>().set_repeat_mode(mode); }
    void setting_failed(connect::QueueSetting setting);
    void rebuild_queue_model();
    void move_queue_row(std::size_t from, std::size_t to);
    void insert_queue_rows(PlaybackQueue::Range range);
    void remove_queue_rows(PlaybackQueue::Range range);
    void sync_history_model();
    void clear()
    {
        queue_model_->clear();
        window_->global<Player>().set_queue_runtime_seconds(0);
    }
    void append(Song song);
    void enrich(std::size_t index, Song song);
    void advance() { queue_model_->erase(0); }

  private:
    bool rebuild_is_cheaper(PlaybackQueue::Range range) const;
    void hydrate_queue_covers();
    void request_cover(const std::shared_ptr<slint::VectorModel<Song>> &model, std::size_t index);
    void update_queue_runtime();
    const PlaybackQueue &local_;
    CoverLoader &covers_;
    slint::ComponentHandle<AppWindow> window_;
    std::shared_ptr<slint::VectorModel<Song>> queue_model_ = std::make_shared<slint::VectorModel<Song>>();
    std::shared_ptr<slint::VectorModel<Song>> history_model_ = std::make_shared<slint::VectorModel<Song>>();
    std::size_t queue_cover_cursor_{0};
};

}
