#include "playback_queue.h"
#include <algorithm>
#include <limits>
#include <unordered_map>

namespace slidal
{
namespace
{
constexpr std::size_t k_history_limit = 50;
enum class ShuffleGrouping { artist, album };

int shuffle_group(const Track &track, ShuffleGrouping grouping)
{
    switch (grouping) {
    case ShuffleGrouping::artist:
        if (!track.artists)
            return 0;
        if (const auto artist = track.artists->row_data(0))
            return artist->id;
        return 0;
    case ShuffleGrouping::album:
        return track.album_id;
    }
    return 0;
}

int max_group_count(const std::vector<Track> &tracks, ShuffleGrouping grouping)
{
    std::unordered_map<int, int> counts;
    for (const Track &track : tracks)
        ++counts[shuffle_group(track, grouping)];
    int largest = 1;
    for (const auto &[group, count] : counts)
        largest = std::max(largest, count);
    return largest;
}

int feasible_gap(std::size_t total, std::size_t largest_group)
{
    if (largest_group <= 1)
        return static_cast<int>(total);
    return std::max(1, static_cast<int>((total - largest_group) / (largest_group - 1)));
}

bool group_fits(const std::vector<Track> &order, std::size_t pos, int key, ShuffleGrouping grouping)
{
    if (pos > 0 && shuffle_group(order[pos - 1], grouping) == key)
        return false;
    if (pos + 1 < order.size() && shuffle_group(order[pos + 1], grouping) == key)
        return false;
    return true;
}

void repair_adjacent(std::vector<Track> &order, ShuffleGrouping grouping)
{
    for (std::size_t i = 1; i < order.size(); ++i) {
        const int key = shuffle_group(order[i], grouping);
        if (shuffle_group(order[i - 1], grouping) != key)
            continue;
        bool repaired = false;
        for (std::size_t j = i + 2; j < order.size() && !repaired; ++j) {
            const int other = shuffle_group(order[j], grouping);
            if (other == key || !group_fits(order, j, key, grouping) || !group_fits(order, i, other, grouping))
                continue;
            std::swap(order[i], order[j]);
            repaired = true;
        }
        for (std::size_t j = 0; j + 1 < i && !repaired; ++j) {
            const int other = shuffle_group(order[j], grouping);
            if (other == key || !group_fits(order, j, key, grouping) || !group_fits(order, i, other, grouping))
                continue;
            std::swap(order[i], order[j]);
            repaired = true;
        }
    }
}

int adjacent_group_violations(const std::vector<Track> &order, ShuffleGrouping grouping)
{
    int violations = 0;
    for (std::size_t i = 1; i < order.size(); ++i)
        if (shuffle_group(order[i - 1], grouping) == shuffle_group(order[i], grouping))
            ++violations;
    return violations;
}

int try_interleave(const std::vector<Track> &tracks, ShuffleGrouping grouping, int gap, std::mt19937 &random,
                   std::vector<Track> &out, std::optional<int> previous_group = std::nullopt)
{
    out.clear();
    out.reserve(tracks.size());

    std::unordered_map<int, std::vector<Track>> pools;
    for (const Track &track : tracks)
        pools[shuffle_group(track, grouping)].push_back(track);

    const std::size_t total = tracks.size();
    std::unordered_map<int, int> blocked;
    if (previous_group)
        blocked[*previous_group] = gap;
    while (out.size() < total) {
        const int slots_left = static_cast<int>(total - out.size());
        int urgent_total = 0;
        int open_total = 0;
        std::vector<int> urgent;
        std::vector<int> open;
        for (const auto &[group, pool] : pools) {
            if (pool.empty() || blocked.contains(group))
                continue;
            const int count = static_cast<int>(pool.size());
            if (count * (gap + 1) - gap > slots_left) {
                urgent_total += count;
                urgent.push_back(group);
            } else {
                open_total += count;
                open.push_back(group);
            }
        }

        int chosen = 0;
        if (!urgent.empty()) {
            std::uniform_int_distribution<int> pick(0, urgent_total - 1);
            int roll = pick(random);
            chosen = urgent.back();
            for (int group : urgent) {
                roll -= static_cast<int>(pools[group].size());
                if (roll < 0) {
                    chosen = group;
                    break;
                }
            }
        } else if (!open.empty()) {
            std::uniform_int_distribution<int> pick(0, open_total - 1);
            int roll = pick(random);
            chosen = open.back();
            for (int group : open) {
                roll -= static_cast<int>(pools[group].size());
                if (roll < 0) {
                    chosen = group;
                    break;
                }
            }
        } else {
            std::size_t largest = 0;
            for (const auto &[group, pool] : pools)
                if (pool.size() > largest) {
                    largest = pool.size();
                    chosen = group;
                }
        }

        out.push_back(std::move(pools[chosen].back()));
        pools[chosen].pop_back();
        blocked[chosen] = gap;
        for (auto it = blocked.begin(); it != blocked.end();) {
            if (it->first == chosen || --it->second > 0)
                ++it;
            else
                it = blocked.erase(it);
        }
    }
    repair_adjacent(out, grouping);
    return adjacent_group_violations(out, grouping);
}

int freshness_penalty(const std::vector<Track> &order, const std::unordered_map<int, int> &recent_rank)
{
    if (recent_rank.empty())
        return 0;
    const int window = std::min<int>(static_cast<int>(order.size()), 10);
    int penalty = 0;
    for (int i = 0; i < window; ++i) {
        const auto rank = recent_rank.find(order[static_cast<std::size_t>(i)].id);
        if (rank != recent_rank.end())
            penalty += (window - i) * (rank->second + 1);
    }
    return penalty;
}

}

void PlaybackQueue::smart_shuffle(std::vector<Track>::iterator first, std::vector<Track>::iterator last,
                                  const Track *previous_track)
{
    const auto count = static_cast<std::size_t>(std::distance(first, last));
    if (count < 2)
        return;

    std::unordered_map<int, int> recent_rank;
    int rank = 0;
    for (const Track &track : history_)
        recent_rank[track.id] = ++rank;

    std::vector<Track> tracks(first, last);
    std::vector<Track> winner;
    int best_penalty = std::numeric_limits<int>::max();

    for (int candidate = 0; candidate < 3; ++candidate) {
        std::shuffle(tracks.begin(), tracks.end(), random_);

        std::vector<Track> artist_order;
        const int artist_gap = feasible_gap(count, max_group_count(tracks, ShuffleGrouping::artist));
        int artist_violations = std::numeric_limits<int>::max();
        int artist_album_violations = std::numeric_limits<int>::max();
        if (artist_gap < static_cast<int>(count)) {
            artist_violations = try_interleave(
                tracks, ShuffleGrouping::artist, artist_gap, random_, artist_order,
                previous_track ? std::optional{shuffle_group(*previous_track, ShuffleGrouping::artist)} : std::nullopt);
            artist_album_violations = adjacent_group_violations(artist_order, ShuffleGrouping::album);
        }

        std::vector<Track> album_order;
        int album_artist_violations = std::numeric_limits<int>::max();
        int album_own_violations = std::numeric_limits<int>::max();
        if (artist_violations > 0) {
            const int album_gap = feasible_gap(count, max_group_count(tracks, ShuffleGrouping::album));
            if (album_gap < static_cast<int>(count)) {
                album_own_violations = try_interleave(
                    tracks, ShuffleGrouping::album, album_gap, random_, album_order,
                    previous_track ? std::optional{shuffle_group(*previous_track, ShuffleGrouping::album)}
                                   : std::nullopt);
                album_artist_violations = adjacent_group_violations(album_order, ShuffleGrouping::artist);
            }
        }

        const int plain_artist_violations = adjacent_group_violations(tracks, ShuffleGrouping::artist);
        const int plain_album_violations = adjacent_group_violations(tracks, ShuffleGrouping::album);

        struct Candidate {
            const std::vector<Track> *order;
            int artist_violations;
            int album_violations;
        };
        const Candidate candidates[] = {
            {&tracks, plain_artist_violations, plain_album_violations},
            {&artist_order, artist_violations, artist_album_violations},
            {&album_order, album_artist_violations, album_own_violations},
        };
        const Candidate *best = &candidates[0];
        for (const Candidate *candidate = candidates + 1; candidate != candidates + 3; ++candidate)
            if (std::tie(candidate->artist_violations, candidate->album_violations) <
                std::tie(best->artist_violations, best->album_violations))
                best = candidate;

        const int penalty = freshness_penalty(*best->order, recent_rank);
        if (penalty < best_penalty) {
            best_penalty = penalty;
            winner = *best->order;
        }
    }

    std::move(winner.begin(), winner.end(), first);
}

void PlaybackQueue::refill_context(const Track &current)
{
    ++revision_;
    queue_.insert(queue_.end(), context_full_.begin(), context_full_.end());
    if (shuffled_) {
        smart_shuffle(queue_.begin() + manual_count_, queue_.end(), current.id ? &current : nullptr);
    }
}

void PlaybackQueue::assign_occurrence(Track &track)
{
    if (next_occurrence_ == std::numeric_limits<int>::max())
        next_occurrence_ = 1;
    track.queue_occurrence = next_occurrence_++;
}

void PlaybackQueue::remove_context_track(int occurrence)
{
    const auto found = std::find_if(context_full_.begin(), context_full_.end(),
                                    [occurrence](const Track &track) { return track.queue_occurrence == occurrence; });
    if (found != context_full_.end())
        context_full_.erase(found);
}

bool PlaybackQueue::is_context_track(int track_id) const
{
    return std::any_of(context_full_.begin(), context_full_.end(),
                       [track_id](const Track &track) { return track.id == track_id; });
}

void PlaybackQueue::push_history(const Track &track)
{
    if (!history_.empty() && history_.back().id == track.id)
        return;
    history_.push_back(track);
    if (history_.size() > k_history_limit)
        history_.pop_front();
}

std::optional<Track> PlaybackQueue::replace(std::vector<Track> tracks, std::size_t start_index, bool shuffled_request)
{
    if (start_index >= tracks.size())
        return std::nullopt;
    for (auto &track : tracks)
        assign_occurrence(track);
    ++revision_;
    if (shuffled_request) {
        std::uniform_int_distribution<std::size_t> pick(0, tracks.size() - 1);
        start_index = pick(random_);
    }

    shuffled_ |= shuffled_request;

    if (shuffled_request) {
        queue_.assign(tracks.begin(), tracks.end());
        queue_.erase(queue_.begin() + start_index);
        preceding_.clear();
    } else {
        preceding_.assign(tracks.begin(), tracks.begin() + start_index);
        queue_.assign(tracks.begin() + start_index + 1, tracks.end());
    }
    manual_count_ = 0;
    if (shuffled_)
        smart_shuffle(queue_.begin(), queue_.end(), &tracks[start_index]);

    context_full_ = std::move(tracks);
    return context_full_[start_index];
}

void PlaybackQueue::toggle_shuffle(const Track &current)
{
    ++revision_;
    shuffled_ = !shuffled_;

    bool absorbed_preceding = false;
    if (shuffled_ && !preceding_.empty()) {
        queue_.insert(queue_.begin() + manual_count_, preceding_.begin(), preceding_.end());
        preceding_.clear();
        absorbed_preceding = true;
    }

    if (manual_count_ < queue_.size()) {
        const auto region_begin = queue_.begin() + manual_count_;
        if (shuffled_) {
            const auto region_size = std::distance(region_begin, queue_.end());
            const auto pinned = (!absorbed_preceding && region_size > 4) ? 3 : 0;
            const Track previous = pinned > 0 ? *(region_begin + pinned - 1) : (current);
            const Track *previous_ptr = (pinned > 0 || current.id != 0) ? &previous : nullptr;
            smart_shuffle(region_begin + pinned, queue_.end(), previous_ptr);
        } else {
            std::unordered_map<int, std::size_t> order;
            order.reserve(context_full_.size());
            for (std::size_t i = 0; i < context_full_.size(); ++i)
                order.emplace(context_full_[i].queue_occurrence, i);
            const std::size_t unknown = context_full_.size();
            std::stable_sort(region_begin, queue_.end(), [&order, unknown](const Track &a, const Track &b) {
                const auto ia = order.find(a.queue_occurrence);
                const auto ib = order.find(b.queue_occurrence);
                const std::size_t position_a = ia != order.end() ? ia->second : unknown;
                const std::size_t position_b = ib != order.end() ? ib->second : unknown;
                return position_a < position_b;
            });
        }
    }
}

std::optional<PlaybackQueue::Selection> PlaybackQueue::previous(const Track &current)
{
    if (!can_go_back())
        return std::nullopt;
    const bool use_history = preceding_.empty() || (!history_.empty() && is_context_track(history_.back().id));
    Track track;
    if (use_history) {
        track = std::move(history_.back());
        history_.pop_back();
    } else {
        track = std::move(preceding_.back());
        preceding_.pop_back();
    }
    queue_.insert(queue_.begin() + manual_count_, current);
    ++revision_;
    return Selection{std::move(track), {manual_count_, 1}};
}

std::optional<PlaybackQueue::Selection> PlaybackQueue::select(std::size_t index)
{
    if (index >= queue_.size())
        return std::nullopt;
    const bool manual = index < manual_count_;
    const auto first = manual ? index : manual_count_;
    Selection result{std::move(queue_[index]), {first, index - first + 1}};
    queue_.erase(queue_.begin() + first, queue_.begin() + index + 1);
    if (manual)
        --manual_count_;
    ++revision_;
    return result;
}

std::optional<PlaybackQueue::Range> PlaybackQueue::remove(std::size_t index)
{
    if (index >= queue_.size())
        return std::nullopt;
    if (index < manual_count_)
        --manual_count_;
    else
        remove_context_track(queue_[index].queue_occurrence);
    queue_.erase(queue_.begin() + index);
    ++revision_;
    return Range{index, 1};
}

bool PlaybackQueue::move(std::size_t from, std::size_t to, std::uint64_t revision)
{
    if (revision != revision_ || from >= queue_.size() || to >= queue_.size() || from == to ||
        (from < manual_count_) != (to < manual_count_))
        return false;

    std::vector<std::size_t> context_positions;
    std::vector<bool> contextual(queue_.size(), false);
    if (!shuffled_ && from >= manual_count_) {
        auto cursor = context_full_.size();
        for (auto index = queue_.size(); index > manual_count_ && cursor > 0;) {
            --index;
            auto candidate = cursor;
            while (candidate > 0 && context_full_[candidate - 1].queue_occurrence != queue_[index].queue_occurrence)
                --candidate;
            if (candidate > 0) {
                context_positions.push_back(candidate - 1);
                contextual[index] = true;
                cursor = candidate - 1;
            }
        }
        std::reverse(context_positions.begin(), context_positions.end());
    }

    if (from < to) {
        std::rotate(queue_.begin() + from, queue_.begin() + from + 1, queue_.begin() + to + 1);
        std::rotate(contextual.begin() + from, contextual.begin() + from + 1, contextual.begin() + to + 1);
    } else {
        std::rotate(queue_.begin() + to, queue_.begin() + from, queue_.begin() + from + 1);
        std::rotate(contextual.begin() + to, contextual.begin() + from, contextual.begin() + from + 1);
    }

    if (!context_positions.empty()) {
        std::size_t position = 0;
        for (std::size_t index = manual_count_; index < queue_.size() && position < context_positions.size(); ++index) {
            if (contextual[index])
                context_full_[context_positions[position++]] = queue_[index];
        }
    }
    ++revision_;
    return true;
}

void PlaybackQueue::reset(const Track *single)
{
    ++revision_;
    queue_.clear();
    preceding_.clear();
    context_full_.clear();
    if (single)
        context_full_.push_back(*single);
    manual_count_ = 0;
}

bool PlaybackQueue::restore_upcoming(const Upcoming &snapshot, std::uint64_t cleared_revision)
{
    if (revision_ != cleared_revision)
        return false;
    ++revision_;
    queue_ = snapshot.queue;
    context_full_ = snapshot.context_full;
    preceding_ = snapshot.preceding;
    manual_count_ = snapshot.manual_count;
    return true;
}

PlaybackQueue::Range PlaybackQueue::insert_manual(const Track &track, bool next)
{
    const auto index = next ? 0 : manual_count_;
    auto occurrence = track;
    assign_occurrence(occurrence);
    queue_.insert(queue_.begin() + index, std::move(occurrence));
    ++manual_count_;
    ++revision_;
    return {index, 1};
}

PlaybackQueue::Range PlaybackQueue::insert_manual(std::vector<Track> tracks)
{
    for (auto &track : tracks)
        assign_occurrence(track);
    Range range{manual_count_, tracks.size()};
    queue_.insert(queue_.begin() + manual_count_, std::make_move_iterator(tracks.begin()),
                  std::make_move_iterator(tracks.end()));
    manual_count_ += tracks.size();
    ++revision_;
    return range;
}

PlaybackQueue::Range PlaybackQueue::append(std::vector<Track> tracks)
{
    for (auto &track : tracks)
        assign_occurrence(track);
    Range range{queue_.size(), tracks.size()};
    queue_.insert(queue_.end(), std::make_move_iterator(tracks.begin()), std::make_move_iterator(tracks.end()));
    ++revision_;
    return range;
}

std::optional<Track> PlaybackQueue::take_history(std::size_t index)
{
    if (index >= history_.size())
        return std::nullopt;
    auto track = std::move(history_[index]);
    history_.erase(history_.begin() + index);
    return track;
}

}
