#pragma once

#include "app-window.h"
#include <deque>
#include <optional>
#include <random>
#include <vector>

namespace slidal
{

class PlaybackQueue
{
  public:
    struct Range {
        std::size_t first, count;
    };
    struct Selection {
        Track track;
        Range rows;
    };
    std::optional<Track> replace(std::vector<Track> tracks, std::size_t start_index, bool shuffled_request);
    struct Upcoming {
        std::vector<Track> queue, context_full, preceding;
        std::size_t manual_count;
    };
    Upcoming upcoming_snapshot() const { return {queue_, context_full_, preceding_, manual_count_}; }
    bool restore_upcoming(const Upcoming &snapshot, std::uint64_t cleared_revision);
    void reset(const Track *single = nullptr);
    void toggle_shuffle(const Track &current);
    void refill_context(const Track &current);
    std::optional<Selection> previous(const Track &current);
    std::optional<Selection> select(std::size_t index);
    std::optional<Range> remove(std::size_t index);
    bool move(std::size_t from, std::size_t to, std::uint64_t revision);
    Range insert_manual(const Track &track, bool next);
    Range insert_manual(std::vector<Track> tracks);
    Range append(std::vector<Track> tracks);
    std::uint64_t revision() const { return revision_; }
    std::size_t manual_count() const { return manual_count_; }
    void push_history(const Track &track);
    std::optional<Track> take_history(std::size_t index);
    void clear_history() { history_.clear(); }
    const std::vector<Track> &upcoming() const { return queue_; }
    const std::deque<Track> &history() const { return history_; }
    bool can_go_back() const { return !history_.empty() || !preceding_.empty(); }
    bool can_refill() const { return repeat_mode_ == RepeatMode::All && !context_full_.empty(); }
    bool shuffled() const { return shuffled_; }
    RepeatMode repeat() const { return repeat_mode_; }
    void set_repeat(RepeatMode mode) { repeat_mode_ = mode; }

  private:
    void smart_shuffle(std::vector<Track>::iterator first, std::vector<Track>::iterator last,
                       const Track *previous_track);
    void remove_context_track(int occurrence);
    void assign_occurrence(Track &track);
    bool is_context_track(int track_id) const;
    std::vector<Track> queue_, context_full_, preceding_;
    std::deque<Track> history_;
    std::size_t manual_count_{};
    std::uint64_t revision_{};
    int next_occurrence_{1};
    bool shuffled_{};
    RepeatMode repeat_mode_{RepeatMode::Off};
    std::mt19937 random_{std::random_device{}()};
};

}
