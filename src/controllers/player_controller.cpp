#include "player_controller.h"

#include "controllers/ui_error.h"

#include "controllers/song_rows.h"
#include "controllers/ui_dispatch.h"
#include "core/audio/dash_stream.h"
#include "core/audio/flac_decoder.h"
#include "core/audio/fmp4_decoder.h"
#include "core/audio/stream_source.h"
#include "core/tidal/json.h"
#include "core/tidal/json_api.h"
#include "core/tidal/playback.h"
#include "core/tidal/radio.h"
#include "core/tidal/routes.h"
#include "core/tidal/url_policy.h"
#include "core/video/video_engine.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <numeric>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace slidal
{

namespace
{

constexpr std::uint32_t k_pip_display_width = 160;
constexpr std::uint32_t k_pip_display_height = 90;
constexpr auto k_pip_frame_interval = std::chrono::milliseconds(80);

constexpr std::uint64_t k_restart_threshold_ms = 3000;
constexpr std::uint64_t k_prefetch_remaining_ms = 30000;
constexpr std::size_t k_history_limit = 50;
constexpr std::size_t k_queue_cover_hydrate_limit = 200;
constexpr int k_max_consecutive_failures = 3;

int video_numeric_id(std::string_view id)
{
    int value = 0;
    const auto result = std::from_chars(id.data(), id.data() + id.size(), value);
    return result.ec == std::errc{} ? value : 0;
}

std::optional<long> video_quality_target_for(VideoQualityTier quality)
{
    switch (quality) {
    case VideoQualityTier::medium:
        return 3125000L;
    case VideoQualityTier::data_saver:
        return 1565000L;
    case VideoQualityTier::best:
        break;
    }
    return std::nullopt;
}

std::unique_ptr<audio::AudioDecoder> make_decoder(const tidal::ResolvedTrack &resolved)
{
    if (resolved.is_dash()) {
        auto stream = std::make_shared<audio::DashStream>(resolved.dash_segments);
        return std::make_unique<audio::Fmp4Decoder>(stream, resolved.dash_segments,
                                                    resolved.dash_segment_starts_ms,
                                                    resolved.dash_duration_ms);
    }
    auto stream = std::make_shared<audio::HttpStream>(resolved.url, resolved.key, resolved.iv,
                                                      resolved.encrypted);
    return std::make_unique<audio::FlacDecoder>(std::move(stream));
}

slint::SharedString failure_reason(const slint::ComponentHandle<AppWindow> &window,
                                   const tidal::Error &error)
{
    const auto &messages = window->global<UiMessages>();
    if (error.status == 401)
        return messages.invoke_sign_in_expired();
    if (error.status == 403 || error.status == 404)
        return messages.invoke_track_unavailable_on_tidal();
    if (error.code == "parse")
        return messages.invoke_could_not_read_the_track_stream();
    return ui_error(window, error.message, messages.invoke_playback_failed());
}

RepeatMode next_repeat_mode(RepeatMode mode)
{
    switch (mode) {
    case RepeatMode::Off:
        return RepeatMode::All;
    case RepeatMode::All:
        return RepeatMode::One;
    case RepeatMode::One:
        return RepeatMode::Off;
    }
    return RepeatMode::Off;
}

std::string title_line(const Track &track)
{
    const std::string version{track.version};
    std::string title{track.title};
    if (!version.empty())
        title += " (" + version + ")";
    return title;
}

std::string artist_line(const Track &track)
{
    std::string result;
    for (int i = 0; i < static_cast<int>(track.artists->row_count()); ++i) {
        if (const auto artist = track.artists->row_data(static_cast<std::size_t>(i))) {
            if (!result.empty())
                result += ", ";
            result += std::string{artist->name};
        }
    }
    return result;
}

std::vector<std::byte> file_bytes(const std::string &path)
{
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const std::streamsize size = static_cast<std::streamsize>(file.tellg());
    if (size <= 0)
        return {};
    file.seekg(0, std::ios::beg);
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    file.read(reinterpret_cast<char *>(bytes.data()), size);
    if (!file)
        return {};
    return bytes;
}

Song queue_song(const CoverLoader &covers, const Track &track)
{
    Song song;
    song.track = track;
    song.cover = covers.get(track.cover_url);
    return song;
}

enum class ShuffleGrouping { artist,
                             album };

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

bool group_fits(const std::vector<Track> &order, std::size_t pos, int key,
                ShuffleGrouping grouping)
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

int try_interleave(const std::vector<Track> &tracks, ShuffleGrouping grouping, int gap,
                   std::mt19937 &random, std::vector<Track> &out,
                   std::optional<int> previous_group = std::nullopt)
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

int freshness_penalty(const std::vector<Track> &order,
                      const std::unordered_map<int, int> &recent_rank)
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

float perceptual_volume(int percent)
{
    if (percent <= 0)
        return 0.0f;
    return std::pow(10.0f, (std::min(percent, 100) - 100) * 0.03f);
}

constexpr float k_tidal_reference_lufs = -16.0f;

} // namespace

PlayerController::PlayerController(tidal::TidalClient &client, tidal::FavoritesService &favorites,
                                   CoverLoader &covers, Dispatcher dispatch,
                                   SettingsStore &settings,
                                   slint::ComponentHandle<AppWindow> window)
    : client_(client), favorites_(favorites), covers_(covers), settings_(settings),
      window_(std::move(window)),
      last_fm_([weak = slint::ComponentWeakHandle<AppWindow>(window_)] {
          slint::invoke_from_event_loop([weak] {
              if (auto window = weak.lock()) {
                  const auto &view = (*window)->global<SettingsView>();
                  const auto state = view.get_last_fm_state();
                  if (state == LastFmLinkState::Linked || state == LastFmLinkState::UnlinkFailed ||
                      state == LastFmLinkState::Working)
                      view.set_last_fm_state(LastFmLinkState::Expired);
              }
          });
      }),
      engine_(std::move(dispatch), settings_.get().audio_output),
      audio_output_(window_->global<AudioOutputView>(), engine_, settings_,
                    [this] { renegotiate_audio_output(); }),
      equalizer_(window_->global<EqualizerView>(), engine_, settings_)
{
    volume_ = settings_.get().volume;
    power_monitor_ =
        power::PowerMonitor::create([this](bool sleeping) { engine_.set_system_sleeping(sleeping); });
    default_device_monitor_ =
        audio::DefaultDeviceMonitor::create([this](bool default_changed) { engine_.refresh_outputs(default_changed); });

    auto &player = window_->global<Player>();
    player.set_volume(volume_);
    player.set_is_muted(muted_);

    player.set_queue(queue_model_);
    player.set_history(history_model_);
    player.on_queue_panel_opened([this] { hydrate_queue_covers(); });

    player.on_play_context(
        [this](std::shared_ptr<slint::Model<Song>> songs, int index, const PlayContext &context) { play_context(std::move(songs), index, false, context); });
    player.on_play_context_shuffled(
        [this](std::shared_ptr<slint::Model<Song>> songs, int index, const PlayContext &context) { play_context(std::move(songs), index, true, context); });
    player.on_toggle_play([this] { toggle_playback(); });
    window_->global<AudioOutputView>().on_recover_playback([this](bool use_processing) {
        recover_bit_perfect(use_processing);
    });
    player.on_next([this] { skip_forward(); });
    player.on_previous([this] { go_back(); });
    player.on_toggle_shuffle([this] { toggle_shuffle(); });
    player.on_cycle_repeat(
        [this] {
            repeat_mode_ = next_repeat_mode(repeat_mode_);
            if (repeat_mode_ == RepeatMode::One)
                invalidate_prefetch(true);
            window_->global<Player>().set_repeat_mode(repeat_mode_);
        });
    player.on_toggle_mute(
        [this] {
            muted_ = !muted_;
            if (video_active_)
                video_engine_.set_volume(muted_ ? 0.0f : perceptual_volume(volume_));
            engine_.set_volume(muted_ ? 0.0f : perceptual_volume(volume_));
            window_->global<Player>().set_is_muted(muted_);
            if (media_controls_)
                media_controls_->set_volume(muted_ ? 0.0 : volume_ / 100.0);
        });
    player.on_seek(
        [this](float position) {
            const float clamped = std::clamp(position, 0.0f, 1.0f);
            const auto duration = video_active_ ? video_engine_.duration_ms() : engine_.duration_ms();
            const auto target_ms = static_cast<std::uint64_t>(clamped * static_cast<float>(duration));
            if (video_active_)
                video_engine_.seek_ms(target_ms);
            else
                engine_.seek_ms(target_ms);
            window_->global<Player>().set_progress(clamped);
            tick();
            push_media_position();
            if (media_controls_)
                media_controls_->notify_seek(target_ms);
        });
    player.on_volume_changed(
        [this](int volume) {
            if (!video_active_ && engine_.direct_active()) {
                window_->global<Player>().set_volume(volume_);
                return;
            }
            volume_ = volume;
            if (video_active_)
                video_engine_.set_volume(muted_ ? 0.0f : perceptual_volume(volume));
            engine_.set_volume(muted_ ? 0.0f : perceptual_volume(volume));
            if (media_controls_)
                media_controls_->set_volume(muted_ ? 0.0 : volume_ / 100.0);
            settings_timer_.start(slint::TimerMode::SingleShot, std::chrono::milliseconds(400),
                                  [this] { settings_.set_volume(volume_); });
        });
    player.on_share_track(
        [this](int track_id, bool is_video) {
            if (track_id == 0)
                return;
            window_->global<LinkClipboard>().invoke_copy_with_toast(slint::SharedString{
                "https://tidal.com/" + std::string(is_video ? "video" : "track") + "/" + std::to_string(track_id) + "/u"});
        });
    player.on_play_next(
        [this](const Song &song) {
            invalidate_prefetch();
            queue_.insert(queue_.begin(), song.track);
            ++manual_count_;
            insert_queue_rows(0, 1);
        });
    player.on_add_to_queue(
        [this](const Song &song) {
            invalidate_prefetch();
            const auto index = static_cast<std::size_t>(manual_count_);
            queue_.insert(queue_.begin() + manual_count_, song.track);
            ++manual_count_;
            insert_queue_rows(index, 1);
        });
    player.on_add_songs_to_queue(
        [this](std::shared_ptr<slint::Model<Song>> songs) {
            if (!songs)
                return;
            const int count = static_cast<int>(songs->row_count());
            invalidate_prefetch();
            const auto index = static_cast<std::size_t>(manual_count_);
            std::size_t inserted = 0;
            queue_.reserve(queue_.size() + static_cast<std::size_t>(count));
            for (int i = 0; i < count; ++i)
                if (const auto song = songs->row_data(static_cast<std::size_t>(i))) {
                    queue_.insert(queue_.begin() + manual_count_, song->track);
                    ++inserted;
                }
            manual_count_ += static_cast<int>(inserted);
            insert_queue_rows(index, inserted);
            if (inserted > 0)
                window_->global<Notifier>().invoke_tracks_added_to_queue(static_cast<int>(inserted));
        });
    player.on_play_history([this](int position) { play_history(position); });
    player.on_queue_jump([this](int position) { play_queue_index(position); });
    player.on_queue_remove([this](int position) { queue_remove(position); });
    player.on_queue_clear([this] { queue_clear(); });
    player.on_history_remove(
        [this](int position) {
            if (position < 0 || static_cast<std::size_t>(position) >= history_.size())
                return;
            history_.erase(history_.begin() + position);
            sync_history_model();
        });

    engine_.set_volume(perceptual_volume(volume_));
    engine_.set_direct_output(settings_.get().bit_perfect, settings_.get().bit_perfect_strict);
    engine_.set_on_finished([this](std::uint64_t output_ns) { on_finished(output_ns); });
    engine_.set_on_advanced([this](std::uint64_t output_ns) { on_advanced(output_ns); });
    engine_.set_on_error(
        [this](audio::AudioEngine::Error error) { on_engine_error(error); });

    progress_timer_.start(slint::TimerMode::Repeated, std::chrono::milliseconds(250),
                          [this] { tick(); });
}

PlayerController::~PlayerController()
{
    default_device_monitor_.reset();
    engine_.shutdown();
    last_fm_.end(engine_.rendered_ns());
}

bool PlayerController::disconnect_last_fm()
{
    return last_fm_.disconnect();
}

void PlayerController::play_songs(std::shared_ptr<slint::Model<Song>> songs, bool shuffled,
                                  const PlayContext &context)
{
    play_context(std::move(songs), 0, shuffled, context);
}

void PlayerController::play_context(std::shared_ptr<slint::Model<Song>> songs, int index,
                                    bool shuffled_request, const PlayContext &context)
{
    if (!songs || index < 0 || index >= static_cast<int>(songs->row_count()))
        return;

    const auto clicked = songs->row_data(static_cast<std::size_t>(index));
    if (!clicked)
        return;

    auto &player = window_->global<Player>();
    if (!shuffled_request) {
        const Track current = player.get_current_track();
        const bool same_media = current.id == clicked->track.id && current.is_video == clicked->track.is_video;
        if (same_media && (clicked->track.is_video
                               ? video_engine_.state() != video::VideoEngine::State::stopped
                               : audio_loading_ || engine_.state() != audio::AudioEngine::State::stopped)) {
            toggle_playback();
            return;
        }
    }

    std::vector<Track> tracks;
    tracks.reserve(songs->row_count());
    int start_index = 0;
    for (int i = 0; i < static_cast<int>(songs->row_count()); ++i) {
        if (const auto song = songs->row_data(static_cast<std::size_t>(i))) {
            if (i < index)
                ++start_index;
            tracks.push_back(song->track);
        }
    }

    if (tracks.empty())
        return;

    if (shuffled_request) {
        std::uniform_int_distribution<int> pick(0, static_cast<int>(tracks.size()) - 1);
        start_index = pick(random_);
    }

    if (has_current())
        push_history(current_track());

    if (shuffled_request && !shuffled_) {
        shuffled_ = true;
        player.set_is_shuffled(true);
    }

    context_full_ = tracks;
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

    rebuild_queue_model();
    player.set_queue_context(context);
    start_track(tracks[start_index]);
    notify_video_page(tracks[start_index]);
}

void PlayerController::play_track(const tidal::Track &track)
{
    if (has_current())
        push_history(current_track());

    invalidate_prefetch();
    queue_.clear();
    preceding_.clear();
    const Track row = to_track(track);
    context_full_.assign(1, row);
    manual_count_ = 0;
    rebuild_queue_model();
    window_->global<Player>().set_queue_context(PlayContext{});
    start_track(row);
}

void PlayerController::extend_radio()
{
    if (radio_extend_in_flight_)
        return;
    const Track seed = current_track();
    if (seed.id == 0 || seed.is_video) {
        stop_after_queue_end();
        return;
    }
    const std::uint64_t generation = generation_;
    int fallback_artist_id = 0;
    if (seed.artists)
        if (const auto artist = seed.artists->row_data(0))
            fallback_artist_id = artist->id;
    radio_extend_in_flight_ = true;
    tidal::fetch_radio_tracks(client_, false, std::to_string(seed.id), fallback_artist_id, [this, generation](std::vector<tidal::Track> tracks) {
                                  radio_extend_in_flight_ = false;
                                  if (generation != generation_ || video_active_)
                                      return;

                                  std::unordered_set<int> queued;
                                  for (const Track &track : queue_)
                                      queued.insert(track.id);
                                  for (const Track &track : history_)
                                      queued.insert(track.id);
                                  std::vector<Track> fresh;
                                  for (auto &track : tracks)
                                      if (track.id != 0 && !queued.contains(track.id))
                                          fresh.push_back(to_track(track));
                                  if (fresh.empty()) {
                                      stop_after_queue_end();
                                      return;
                                  }

                                  const std::size_t index = queue_.size();
                                  for (auto &track : fresh)
                                      queue_.push_back(std::move(track));
                                  insert_queue_rows(index, fresh.size());
                                  begin_track_from_queue_front(); }, [this](const tidal::Error &) {
                                  radio_extend_in_flight_ = false;
                                  stop_after_queue_end(); });
}

void PlayerController::stop_after_queue_end()
{
    invalidate_prefetch();
    play_requested_ = false;
    window_->global<Player>().set_is_playing(false);
}

void PlayerController::play_queue_index(int position, bool open_video_page)
{
    if (position < 0 || static_cast<std::size_t>(position) >= queue_.size())
        return;

    invalidate_prefetch();
    const auto index = static_cast<std::size_t>(position);
    const Track track = queue_[index];
    const bool manual = manual_count_ > 0 && static_cast<std::size_t>(manual_count_) > index;
    const auto first = manual ? index : static_cast<std::size_t>(manual_count_);
    const auto count = index - first + 1;
    queue_.erase(queue_.begin() + first, queue_.begin() + index + 1);
    if (manual)
        --manual_count_;
    remove_queue_rows(first, count);
    if (has_current())
        push_history(current_track());
    start_track(track);
    if (open_video_page)
        notify_video_page(track);
}

void PlayerController::play_history(int position)
{
    if (position < 0 || static_cast<std::size_t>(position) >= history_.size())
        return;

    invalidate_prefetch();
    const auto index = static_cast<std::size_t>(position);
    const Track track = history_[index];
    history_.erase(history_.begin() + index);
    if (has_current() && current_track().id != track.id)
        push_history(current_track());
    start_track(track);
    notify_video_page(track);
}

void PlayerController::start_track(const Track &track)
{
    restore_position_ms_ = 0;
    use_processing_ = false;
    play_requested_ = true;
    if (track.is_video) {
        play_video(std::to_string(track.id), track);
        sync_history_model();
        return;
    }
    if (video_active_)
        end_video({});
    ++generation_;
    invalidate_prefetch();
    apply_track(track, generation_);
    resolve_current_audio();
    sync_history_model();
}

void PlayerController::resolve_current_audio()
{
    audio_loading_ = true;
    resolving_audio_ = true;
    retrying_lossless_ = false;
    fallback_to_processing_ = false;
    engine_.pause();
    resolve(current_track().id, settings_.get().streaming_quality, generation_);
}

void PlayerController::renegotiate_audio_output()
{
    invalidate_prefetch();
    if (has_current() && window_->global<AudioOutputView>().get_playback_blocked()) {
        recover_bit_perfect(false);
        return;
    }
    if (!has_current() || current_track().is_video || media_stopped_ ||
        (!audio_loading_ && engine_.state() == audio::AudioEngine::State::stopped))
        return;

    if (!audio_loading_)
        restore_position_ms_ = engine_.position_ms();
    ++generation_;
    window_->global<Player>().set_error(slint::SharedString{});
    resolve_current_audio();
}

void PlayerController::recover_bit_perfect(bool use_processing)
{
    if (!has_current() || window_->global<AudioOutputView>().get_switching() ||
        !window_->global<AudioOutputView>().get_playback_blocked())
        return;
    const auto &notifier = window_->global<Notifier>();
    if (notifier.get_audio_output_action())
        notifier.invoke_dismiss();
    if (current_track().is_video) {
        play_video(current_video_id_, current_track(), use_processing);
        return;
    }
    ++generation_;
    use_processing_ = use_processing;
    play_requested_ = true;
    media_stopped_ = false;
    window_->global<AudioOutputView>().set_playback_error(slint::SharedString{});
    window_->global<Player>().set_error(slint::SharedString{});
    resolve_current_audio();
}

void PlayerController::block_bit_perfect(slint::SharedString reason)
{
    media_stopped_ = true;
    window_->global<AudioOutputView>().set_playback_error(reason);
    handle_playback_failure(reason, false);
}

void PlayerController::begin_track_from_queue_front()
{
    const Track track = queue_.front();
    queue_.erase(queue_.begin());
    if (manual_count_ > 0)
        --manual_count_;
    remove_queue_rows(0, 1);
    if (has_current())
        push_history(current_track());
    start_track(track);
}

void PlayerController::smart_shuffle(std::vector<Track>::iterator first,
                                     std::vector<Track>::iterator last,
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
            artist_violations = try_interleave(tracks, ShuffleGrouping::artist, artist_gap,
                                               random_, artist_order,
                                               previous_track
                                                   ? std::optional{shuffle_group(*previous_track, ShuffleGrouping::artist)}
                                                   : std::nullopt);
            artist_album_violations =
                adjacent_group_violations(artist_order, ShuffleGrouping::album);
        }

        std::vector<Track> album_order;
        int album_artist_violations = std::numeric_limits<int>::max();
        int album_own_violations = std::numeric_limits<int>::max();
        if (artist_violations > 0) {
            const int album_gap =
                feasible_gap(count, max_group_count(tracks, ShuffleGrouping::album));
            if (album_gap < static_cast<int>(count)) {
                album_own_violations = try_interleave(
                    tracks, ShuffleGrouping::album, album_gap, random_, album_order,
                    previous_track
                        ? std::optional{shuffle_group(*previous_track, ShuffleGrouping::album)}
                        : std::nullopt);
                album_artist_violations =
                    adjacent_group_violations(album_order, ShuffleGrouping::artist);
            }
        }

        const int plain_artist_violations =
            adjacent_group_violations(tracks, ShuffleGrouping::artist);
        const int plain_album_violations =
            adjacent_group_violations(tracks, ShuffleGrouping::album);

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
            if (std::tie(candidate->artist_violations, candidate->album_violations) < std::tie(best->artist_violations, best->album_violations))
                best = candidate;

        const int penalty = freshness_penalty(*best->order, recent_rank);
        if (penalty < best_penalty) {
            best_penalty = penalty;
            winner = *best->order;
        }
    }

    std::move(winner.begin(), winner.end(), first);
}

void PlayerController::refill_context()
{
    queue_.insert(queue_.end(), context_full_.begin(), context_full_.end());
    if (shuffled_) {
        const Track previous = has_current() ? current_track() : Track{};
        smart_shuffle(queue_.begin() + manual_count_, queue_.end(),
                      has_current() ? &previous : nullptr);
    }
    rebuild_queue_model();
}

void PlayerController::remove_context_track(int track_id)
{
    const auto found = std::find_if(context_full_.begin(), context_full_.end(),
                                    [track_id](const Track &track) { return track.id == track_id; });
    if (found != context_full_.end())
        context_full_.erase(found);
}

void PlayerController::go_back()
{
    if (!has_current())
        return;

    const auto position = video_active_ ? video_engine_.position_ms() : engine_.position_ms();
    if (position > k_restart_threshold_ms) {
        if (video_active_)
            video_engine_.seek_ms(0);
        else
            engine_.seek_ms(0);
        if (media_controls_)
            media_controls_->notify_seek(0);
        return;
    }

    Track track;
    bool found = false;
    if (!history_.empty() && is_context_track(history_.back().id)) {
        track = history_.back();
        history_.pop_back();
        found = true;
    } else if (!preceding_.empty()) {
        track = preceding_.back();
        preceding_.pop_back();
        found = true;
    } else if (!history_.empty()) {
        track = history_.back();
        history_.pop_back();
        found = true;
    }
    if (!found)
        return;

    invalidate_prefetch();
    const auto index = static_cast<std::size_t>(manual_count_);
    queue_.insert(queue_.begin() + manual_count_, current_track());
    insert_queue_rows(index, 1);
    start_track(track);
}

bool PlayerController::is_context_track(int track_id) const
{
    return std::any_of(context_full_.begin(), context_full_.end(),
                       [track_id](const Track &track) { return track.id == track_id; });
}

void PlayerController::skip_forward()
{
    if (queue_.empty()) {
        if (repeat_mode_ == RepeatMode::All && !context_full_.empty())
            refill_context();
        else
            return;
    }
    play_queue_index(0, false);
}

void PlayerController::queue_remove(int position)
{
    if (position < 0 || static_cast<std::size_t>(position) >= queue_.size())
        return;

    invalidate_prefetch();
    const auto index = static_cast<std::size_t>(position);
    const Track track = queue_[index];
    queue_.erase(queue_.begin() + index);
    if (manual_count_ > 0 && static_cast<std::size_t>(manual_count_) > index)
        --manual_count_;
    else
        remove_context_track(track.id);
    remove_queue_rows(index, 1);
}

void PlayerController::queue_clear()
{
    if (queue_.empty())
        return;

    invalidate_prefetch();
    queue_.clear();
    manual_count_ = 0;
    context_full_.clear();
    preceding_.clear();
    queue_model_->clear();
    update_queue_runtime();
}

void PlayerController::toggle_shuffle()
{
    shuffled_ = !shuffled_;
    window_->global<Player>().set_is_shuffled(shuffled_);

    bool absorbed_preceding = false;
    if (shuffled_ && !preceding_.empty()) {
        invalidate_prefetch();
        queue_.insert(queue_.begin() + manual_count_, preceding_.begin(), preceding_.end());
        preceding_.clear();
        absorbed_preceding = true;
    }

    if (static_cast<std::size_t>(manual_count_) < queue_.size()) {
        invalidate_prefetch();
        const auto region_begin = queue_.begin() + manual_count_;
        if (shuffled_) {
            const auto region_size = std::distance(region_begin, queue_.end());
            const auto pinned = (!absorbed_preceding && region_size > 4) ? 3 : 0;
            const Track previous = pinned > 0 ? *(region_begin + pinned - 1)
                                              : (has_current() ? current_track() : Track{});
            const Track *previous_ptr = (pinned > 0 || has_current()) ? &previous : nullptr;
            smart_shuffle(region_begin + pinned, queue_.end(), previous_ptr);
        } else {
            std::unordered_map<int, std::size_t> order;
            order.reserve(context_full_.size());
            for (std::size_t i = 0; i < context_full_.size(); ++i)
                order.emplace(context_full_[i].id, i);
            const std::size_t unknown = context_full_.size();
            std::stable_sort(region_begin, queue_.end(),
                             [&order, unknown](const Track &a, const Track &b) {
                                 const auto ia = order.find(a.id);
                                 const auto ib = order.find(b.id);
                                 const std::size_t position_a =
                                     ia != order.end() ? ia->second : unknown;
                                 const std::size_t position_b =
                                     ib != order.end() ? ib->second : unknown;
                                 return position_a < position_b;
                             });
        }
    }
    rebuild_queue_model();
}

void PlayerController::rebuild_queue_model()
{
    std::vector<Song> rows;
    rows.reserve(queue_.size());
    for (const Track &track : queue_)
        rows.push_back(queue_song(covers_, track));
    queue_model_->set_vector(std::move(rows));
    update_queue_runtime();
}

void PlayerController::insert_queue_rows(std::size_t index, std::size_t count)
{
    for (std::size_t offset = 0; offset < count; ++offset)
        queue_model_->insert(index + offset, queue_song(covers_, queue_[index + offset]));
    const std::size_t hydrate = std::min(count, k_queue_cover_hydrate_limit);
    for (std::size_t offset = 0; offset < hydrate; ++offset) {
        const std::size_t row = index + offset;
        request_cover(queue_model_, queue_[row], row);
    }
    update_queue_runtime();
}

void PlayerController::remove_queue_rows(std::size_t index, std::size_t count)
{
    for (std::size_t offset = 0; offset < count; ++offset)
        queue_model_->erase(index);
    update_queue_runtime();
}

void PlayerController::update_queue_runtime()
{
    const std::uint64_t runtime =
        std::accumulate(queue_.begin(), queue_.end(), std::uint64_t{0},
                        [](std::uint64_t sum, const Track &track) { return sum + static_cast<std::uint64_t>(std::max(track.duration, 0)); });
    window_->global<Player>().set_queue_runtime_seconds(static_cast<int>(runtime));
}

void PlayerController::request_cover(std::shared_ptr<slint::VectorModel<Song>> model,
                                     const Track &track, std::size_t index)
{
    const std::string url{track.cover_url};
    if (url.empty())
        return;

    const auto song = model->row_data(index);
    if (!song || song->cover.size().width != 0)
        return;

    const int track_id = track.id;
    covers_.when_ready(url,
                       [model = std::move(model), index, track_id](slint::Image image) {
                           auto row = model->row_data(index);
                           if (!row || row->track.id != track_id || row->cover.size().width != 0)
                               return;
                           row->cover = image;
                           model->set_row_data(index, *row);
                       });
}

void PlayerController::hydrate_queue_covers()
{
    // ponytail: 200 rows per open, cursor rotates; per-visible hydration needs ListView.
    if (!queue_.empty()) {
        const std::size_t start = queue_cover_cursor_ % queue_.size();
        const std::size_t count = std::min(k_queue_cover_hydrate_limit, queue_.size() - start);
        for (std::size_t offset = 0; offset < count; ++offset) {
            const std::size_t index = start + offset;
            request_cover(queue_model_, queue_[index], index);
        }
        queue_cover_cursor_ = (start + count) % queue_.size();
    }

    for (std::size_t index = 0; index < history_.size(); ++index)
        request_cover(history_model_, history_[index], index);
}

void PlayerController::sync_history_model()
{
    std::vector<Song> rows;
    rows.reserve(history_.size());
    for (const Track &track : history_)
        rows.push_back(queue_song(covers_, track));
    history_model_->set_vector(std::move(rows));
    if (!history_.empty())
        request_cover(history_model_, history_.back(), history_.size() - 1);
}

void PlayerController::push_history(const Track &track)
{
    if (!history_.empty() && history_.back().id == track.id)
        return;
    history_.push_back(track);
    if (history_.size() > k_history_limit)
        history_.pop_front();
}

void PlayerController::invalidate_prefetch(bool only_uncommitted)
{
    if (!prefetched_index_ && !prefetch_in_flight_)
        return;
    if (only_uncommitted && !prefetch_in_flight_ && !engine_.cancel_uncommitted_next())
        return;
    ++prefetch_generation_;
    prefetched_index_.reset();
    prefetch_in_flight_ = false;
    prefetched_loudness_ = {};
    pending_quality_label_.clear();
    if (!only_uncommitted)
        engine_.abandon_next();
}

bool PlayerController::has_current() const
{
    return window_->global<Player>().get_has_track();
}

Track PlayerController::current_track() const
{
    return window_->global<Player>().get_current_track();
}

void PlayerController::resolve(int track_id, tidal::StreamingQuality quality,
                               std::uint64_t generation, bool next)
{
    const auto prefetch_generation = prefetch_generation_;
    client_.get_raw(
        tidal::routes::playback_info(std::to_string(track_id), tidal::quality_name(quality)),
        tidal::Params{{"audioquality", std::string{tidal::quality_name(quality)}},
                      {"playbackmode", "STREAM"},
                      {"assetpresentation", "FULL"}},
        [this, generation, track_id, quality, next, prefetch_generation](std::string body) mutable {
            if (generation_ == generation && (!next || prefetch_generation_ == prefetch_generation))
                on_playback_info(std::move(body), track_id, std::move(quality), generation, next);
        },
        [this, generation, track_id, quality, next, prefetch_generation](tidal::Error error) mutable {
            if (!next || prefetch_generation_ == prefetch_generation)
                fallback_or_stop(track_id, std::move(quality), generation, next, error);
        });
}

void PlayerController::on_playback_info(std::string body, int track_id,
                                        tidal::StreamingQuality quality,
                                        std::uint64_t generation, bool next)
{
    const auto resolved = tidal::parse_playback_info(body);
    if (!resolved) {
        fallback_or_stop(track_id, std::move(quality), generation, next,
                         tidal::Error{0, "parse", "Could not read the track stream"});
        return;
    }

    const std::string label = tidal::format_quality(resolved->bit_depth,
                                                    resolved->sample_rate, resolved->bitrate);
    Loudness loudness{resolved->track_gain_db, resolved->album_gain_db, resolved->track_peak,
                      resolved->album_peak};
    auto decoder = make_decoder(*resolved);
    if (next) {
        if (!prefetch_in_flight_)
            return;
        prefetch_in_flight_ = false;
        prefetched_loudness_ = loudness;
        pending_quality_label_ = label;
        engine_.load_next(std::move(decoder),
                          normalization_gain_db(loudness, settings_.get().normalization_target));
        return;
    }
    current_loudness_ = loudness;
    playing_generation_ = generation;
    pending_quality_label_.clear();
    if (!engine_.ready()) {
        handle_playback_failure(window_->global<UiMessages>().invoke_no_audio_output_device_available(), false);
        return;
    }
    resolving_audio_ = false;
    engine_.resume();
    engine_.load(std::move(decoder), play_requested_,
                 normalization_gain_db(loudness, settings_.get().normalization_target),
                 [this, generation, label, track = current_track()](std::uint64_t output_ns, unsigned bits, unsigned rate) {
                     if (generation == generation_ && !video_active_ && !media_stopped_) {
                         audio_loading_ = false;
                         last_fm_.end(output_ns);
                         begin_last_fm_track(track, output_ns);
                         const auto format = bits && rate ? tidal::format_quality(bits, rate, 0) : label;
                         window_->global<Player>().set_quality_label(slint::SharedString{format});
                         push_media_position();
                     }
                 },
                 quality == tidal::StreamingQuality::hi_res_lossless && !use_processing_ && !fallback_to_processing_
                     ? std::function<void()>{[this, generation, track_id] {
                           if (generation == generation_ && !video_active_ && !media_stopped_) {
                               resolving_audio_ = true;
                               retrying_lossless_ = true;
                               resolve(track_id, tidal::StreamingQuality::lossless, generation, false);
                           }
                       }}
                     : std::function<void()>{}, restore_position_ms_, use_processing_ || fallback_to_processing_);
}

void PlayerController::fallback_or_stop(int track_id, tidal::StreamingQuality quality,
                                        std::uint64_t generation, bool next,
                                        const tidal::Error &error)
{
    if (generation_ != generation)
        return;

    if (!next && retrying_lossless_) {
        retrying_lossless_ = false;
        if (!settings_.get().audio_output.empty() && settings_.get().bit_perfect && settings_.get().bit_perfect_strict) {
            block_bit_perfect(window_->global<UiMessages>().invoke_bit_perfect_incompatible());
            return;
        }
        fallback_to_processing_ = true;
        resolve(track_id, settings_.get().streaming_quality, generation, false);
        return;
    }
    if (error.status != 401) {
        if (const auto fallback = tidal::next_quality(quality)) {
            resolve(track_id, *fallback, generation, next);
            return;
        }
    }
    if (next) {
        prefetch_in_flight_ = false;
        prefetched_index_.reset();
        return;
    }
    handle_playback_failure(failure_reason(window_, error),
                            error.status != 401);
}

void PlayerController::on_engine_error(audio::AudioEngine::Error error)
{
    if (generation_ != playing_generation_)
        return;

    const auto &messages = window_->global<UiMessages>();
    const auto message = [&] {
        switch (error) {
            case audio::AudioEngine::Error::no_output_device:
                return messages.invoke_no_audio_output_device_available();
            case audio::AudioEngine::Error::direct_volume_blocked:
                return messages.invoke_bit_perfect_volume_blocked();
            case audio::AudioEngine::Error::direct_incompatible:
                return messages.invoke_bit_perfect_incompatible();
            case audio::AudioEngine::Error::direct_unavailable:
                return messages.invoke_bit_perfect_output_unavailable();
            case audio::AudioEngine::Error::conversion_failed:
                return messages.invoke_audio_conversion_failed();
            case audio::AudioEngine::Error::stream_failed:
                return messages.invoke_audio_stream_failed();
            case audio::AudioEngine::Error::decode_failed:
                return messages.invoke_audio_decode_failed();
            case audio::AudioEngine::Error::seek_failed:
                return messages.invoke_audio_seek_failed();
        }
        return messages.invoke_playback_failed();
    }();
    if (error == audio::AudioEngine::Error::direct_unavailable ||
        error == audio::AudioEngine::Error::direct_incompatible ||
        error == audio::AudioEngine::Error::direct_volume_blocked) {
        if (engine_.duration_ms() != 0)
            restore_position_ms_ = engine_.position_ms();
        block_bit_perfect(message);
        return;
    }
    const bool fatal = engine_.state() == audio::AudioEngine::State::stopped || engine_.duration_ms() == 0;
    if (!fatal) {
        window_->global<Player>().set_error(message);
        return;
    }
    handle_playback_failure(message, true);
}

void PlayerController::handle_playback_failure(slint::SharedString reason, bool skip)
{
    audio_loading_ = false;
    resolving_audio_ = false;
    if (skip && ++consecutive_failures_ >= k_max_consecutive_failures) {
        reason = window_->global<UiMessages>().invoke_consecutive_playback_failures(k_max_consecutive_failures);
        skip = false;
    }

    bool advance = skip;
    if (advance) {
        if (queue_.empty() && repeat_mode_ == RepeatMode::All && !context_full_.empty())
            refill_context();
        advance = !queue_.empty();
    }

    const auto message = window_->global<UiMessages>().invoke_track_playback_failed(slint::SharedString{title_line(current_track())}, reason);
    if (!advance) {
        last_fm_.end(engine_.rendered_ns());
        engine_.stop();
        auto &player = window_->global<Player>();
        player.set_is_playing(false);
        player.set_progress(0);
        player.set_quality_label(slint::SharedString{});
        player.set_error(message);
    }
    const auto &notifier = window_->global<Notifier>();
    if (window_->global<AudioOutputView>().get_playback_blocked())
        notifier.invoke_show_audio_output_error(message);
    else
        notifier.invoke_show(message, NotificationSeverity::Error);

    if (advance)
        begin_track_from_queue_front();
}

void PlayerController::apply_track(const Track &track, std::uint64_t generation)
{
    media_stopped_ = false;
    window_->global<AudioOutputView>().set_playback_error(slint::SharedString{});
    const auto &notifier = window_->global<Notifier>();
    if (notifier.get_audio_output_action())
        notifier.invoke_dismiss();
    if (track_sink_)
        track_sink_(track.id);

    auto &player = window_->global<Player>();
    player.set_current_track(track);
    player.set_title_line(slint::SharedString{title_line(track)});
    const tidal::fav_kind fav = track.is_video ? tidal::fav_kind::video : tidal::fav_kind::track;
    player.set_is_favorite(favorites_.is_favorite(fav, std::to_string(track.id)));
    player.set_error(slint::SharedString{});
    player.set_quality_label(slint::SharedString{});
    player.set_progress(0);
    pending_quality_label_.clear();
    update_media_metadata(track);

    const std::string url{track.cover_url};
    if (url.empty()) {
        if (!video_active_)
            player.set_cover(slint::Image());
        return;
    }

    player.set_cover(covers_.get(url));
    covers_.when_ready(url,
                       [this, generation](slint::Image image) {
                           if (generation_ == generation)
                               window_->global<Player>().set_cover(image);
                       });
    covers_.when_path_ready(url,
                            [this, generation](const std::string &path) {
                                if (generation_ == generation)
                                    push_media_metadata(file_bytes(path));
                            });
}

void PlayerController::toggle_playback()
{
    if (window_->global<AudioOutputView>().get_playback_blocked()) {
        recover_bit_perfect(false);
        return;
    }
    if (media_stopped_) {
        media_stopped_ = false;
        if (has_current())
            start_track(current_track());
        return;
    }
    if (video_active_) {
        if (video_engine_.state() == video::VideoEngine::State::playing)
            video_engine_.pause();
        else
            video_engine_.play();
        return;
    }
    set_audio_playing(audio_loading_ ? !play_requested_ : engine_.state() != audio::AudioEngine::State::playing);
}

void PlayerController::set_audio_playing(bool play)
{
    play_requested_ = play;
    if (!play)
        engine_.pause();
    else if (!resolving_audio_)
        engine_.play();
}

void PlayerController::ensure_media_controls()
{
    if (media_controls_)
        return;
#ifdef _WIN32
    if (!window_->window().win32_hwnd())
        return;
#endif

    media::MediaControlsSink sink;
    sink.play = [this] {
        dispatch_to_ui(
            [this] {
                if (media_stopped_) {
                    toggle_playback();
                    return;
                }
                if (video_active_) {
                    if (video_engine_.state() != video::VideoEngine::State::playing)
                        video_engine_.play();
                    return;
                }
                if (engine_.state() != audio::AudioEngine::State::playing)
                    set_audio_playing(true);
            });
    };
    sink.pause = [this] {
        dispatch_to_ui(
            [this] {
                if (video_active_) {
                    if (video_engine_.state() == video::VideoEngine::State::playing)
                        video_engine_.pause();
                    return;
                }
                set_audio_playing(false);
            });
    };
    sink.toggle = [this] { dispatch_to_ui([this] { toggle_playback(); }); };
    sink.next = [this] { dispatch_to_ui([this] { skip_forward(); }); };
    sink.previous = [this] { dispatch_to_ui([this] { go_back(); }); };
    sink.seek_ms = [this](std::int64_t position, std::uint64_t track_token) {
        dispatch_to_ui(
            [this, position, track_token] {
                if (position < 0 || (track_token && track_token != generation_))
                    return;
                if (video_active_)
                    video_engine_.seek_ms(static_cast<std::uint64_t>(position));
                else
                    engine_.seek_ms(static_cast<std::uint64_t>(position));
                tick();
                push_media_position();
                if (media_controls_)
                    media_controls_->notify_seek(static_cast<std::uint64_t>(position));
            });
    };

#ifdef _WIN32
    media_controls_ = media::MediaControls::create(window_->window().win32_hwnd(), sink);
#elif defined(__linux__)
    sink.stop = [this] {
        dispatch_to_ui([this] {
            if (!has_current() || media_stopped_)
                return;
            ++generation_;
            invalidate_prefetch();
            media_stopped_ = true;
            audio_loading_ = false;
            resolving_audio_ = false;
            play_requested_ = false;
            if (video_active_)
                end_video({});
            last_fm_.end(engine_.rendered_ns());
            engine_.stop();
            media_status_ = media::PlaybackStatus::stopped;
            media_controls_->set_status(*media_status_);
            media_controls_->set_position(0, 0);
        });
    };
    sink.volume = [this](double level) {
        dispatch_to_ui([this, level] {
            if (!video_active_ && engine_.direct_active())
                return;
            auto &player = window_->global<Player>();
            muted_ = false;
            player.set_is_muted(false);
            const int volume = static_cast<int>(std::lround(level * 100.0));
            player.set_volume(volume);
            player.invoke_volume_changed(volume);
        });
    };
    media_controls_ = media::MediaControls::create(nullptr, sink);
    if (media_controls_)
        media_controls_->set_volume(muted_ ? 0.0 : volume_ / 100.0);
#endif
}

void PlayerController::update_media_metadata(const Track &track)
{
    ensure_media_controls();
    media_metadata_.title = title_line(track);
    media_metadata_.artist = artist_line(track);
    media_metadata_.album = std::string{track.album};
    media_metadata_.duration_ms = static_cast<std::uint64_t>(track.duration) * 1000;
    media_metadata_.track_token = track.id ? generation_ : 0;
    media_metadata_.art_url = std::string{track.cover_url};
    media_metadata_.thumbnail.clear();
    if (media_controls_)
        media_controls_->set_metadata(media_metadata_);
    media_status_.reset();
    update_media_status();
}

void PlayerController::push_media_metadata(std::vector<std::byte> thumbnail)
{
    if (!media_controls_)
        return;
    media_metadata_.thumbnail = std::move(thumbnail);
    media_controls_->set_metadata(media_metadata_);
}

void PlayerController::push_media_position()
{
    if (!media_controls_ || media_stopped_ || audio_loading_)
        return;
#ifdef __linux__
    if (generation_ != playing_generation_)
        return;
#endif
    const std::uint64_t duration =
        video_active_ ? video_engine_.duration_ms() : engine_.duration_ms();
    const std::uint64_t position =
        video_active_ ? video_engine_.position_ms() : engine_.position_ms();
    media_controls_->set_position(position, duration);
}

void PlayerController::update_media_status()
{
    if (!media_controls_ || media_stopped_)
        return;
    const media::PlaybackStatus status =
        video_active_ ? (video_engine_.state() == video::VideoEngine::State::playing
                             ? media::PlaybackStatus::playing
                             : media::PlaybackStatus::paused)
                      : audio_loading_ ? (play_requested_ ? media::PlaybackStatus::playing : media::PlaybackStatus::paused)
                      : (engine_.state() == audio::AudioEngine::State::playing
                             ? media::PlaybackStatus::playing
                         : engine_.state() == audio::AudioEngine::State::stopped
                             ? media::PlaybackStatus::stopped
                             : media::PlaybackStatus::paused);
    if (media_status_ == status)
        return;
    media_status_ = status;
    media_controls_->set_status(status);
    push_media_position();
}

void PlayerController::on_finished(std::uint64_t output_ns)
{
    last_fm_.end(output_ns);
    if (video_active_ || media_stopped_ || playing_generation_ != generation_)
        return;
    if (repeat_mode_ == RepeatMode::One) {
        begin_last_fm_track(current_track(), output_ns);
        engine_.seek_ms(0);
        engine_.play();
        if (media_controls_)
            media_controls_->notify_seek(0);
        return;
    }
    if (queue_.empty() && repeat_mode_ == RepeatMode::All && !context_full_.empty())
        refill_context();
    if (queue_.empty()) {
        if (settings_.get().autoplay)
            extend_radio();
        else
            stop_after_queue_end();
        return;
    }
    begin_track_from_queue_front();
}

void PlayerController::on_advanced(std::uint64_t output_ns)
{
    engine_.acknowledge_advance();
    last_fm_.end(output_ns);
    if (video_active_ || media_stopped_ || !prefetched_index_ || queue_.empty())
        return;
    ++generation_;
    playing_generation_ = generation_;
    prefetched_index_.reset();
    prefetch_in_flight_ = false;
    current_loudness_ = prefetched_loudness_;
    prefetched_loudness_ = {};

    const Track track = queue_.front();
    queue_.erase(queue_.begin());
    if (manual_count_ > 0)
        --manual_count_;
    remove_queue_rows(0, 1);
    if (has_current())
        push_history(current_track());
    const auto quality_label = std::exchange(pending_quality_label_, {});
    apply_track(track, generation_);
    begin_last_fm_track(track, output_ns);
    window_->global<Player>().set_quality_label(slint::SharedString{quality_label});
    sync_history_model();
}

void PlayerController::begin_last_fm_track(const Track &track, std::uint64_t output_ns)
{
    const auto state = window_->global<SettingsView>().get_last_fm_state();
    if ((state != LastFmLinkState::Linked && state != LastFmLinkState::UnlinkFailed) || !track.artists)
        return;

    const auto artist = track.artists->row_data(0);
    if (!artist || artist->name.empty() || track.title.empty())
        return;

    last_fm_.begin({std::string{artist->name}, title_line(track), std::string{track.album},
                    track.duration, track.track_number}, output_ns);
}

std::optional<std::size_t> PlayerController::next_index() const
{
    if (queue_.empty() || repeat_mode_ == RepeatMode::One)
        return std::nullopt;
    return std::size_t{0};
}

void PlayerController::tick()
{
    auto &player = window_->global<Player>();
#ifdef __linux__
    if (media_controls_) {
        const bool can_advance = !queue_.empty() || (repeat_mode_ == RepeatMode::All && !context_full_.empty());
        const bool can_go_back = !history_.empty() || !preceding_.empty() ||
                                 (video_active_ ? video_engine_.position_ms() : engine_.position_ms()) >
                                     k_restart_threshold_ms;
        media_controls_->set_navigation(can_advance, has_current() && can_go_back);
        push_media_position();
    }
#endif
    if (video_active_) {
        if (video_engine_.failed()) {
            video_frame_timer_.stop();
            video_error_shown_ = true;
            fail_video(ui_error(window_, video_engine_.error(),
                               window_->global<UiMessages>().invoke_couldnt_load_this_video()));
            return;
        }
        const std::uint64_t video_duration = video_engine_.duration_ms();
        const std::uint64_t video_position = video_engine_.position_ms();
        player.set_progress(video_duration > 0
                                ? std::clamp(static_cast<float>(video_position) / static_cast<float>(video_duration),
                                             0.0f, 1.0f)
                                : 0.0f);
        player.set_is_playing(video_engine_.state() == video::VideoEngine::State::playing);
        update_media_status();
        return;
    }
    if (audio_loading_) {
        player.set_is_playing(play_requested_);
        update_media_status();
        return;
    }
    if (engine_.state() == audio::AudioEngine::State::playing && generation_ == playing_generation_)
        consecutive_failures_ = 0;
    last_fm_.sample(engine_.rendered_ns());
    const std::uint64_t duration = engine_.duration_ms();
    const std::uint64_t position = engine_.position_ms();
    player.set_progress(duration > 0
                            ? std::clamp(static_cast<float>(position) / static_cast<float>(duration),
                                         0.0f, 1.0f)
                            : 0.0f);
    player.set_is_playing(engine_.state() == audio::AudioEngine::State::playing);
    update_media_status();

    if (position_sink_)
        position_sink_(static_cast<std::int64_t>(position));

    if ((!settings_.get().audio_output.empty() && settings_.get().bit_perfect) || prefetch_in_flight_ || prefetched_index_ || duration == 0 ||
        engine_.state() != audio::AudioEngine::State::playing)
        return;
    if (position >= duration || duration - position > k_prefetch_remaining_ms)
        return;

    const auto next = next_index();
    if (!next || queue_[*next].is_video)
        return;
    prefetched_index_ = *next;
    prefetch_in_flight_ = true;
    ++prefetch_generation_;
    resolve(queue_[*next].id, settings_.get().streaming_quality, generation_, true);
}

void PlayerController::set_position_sink(std::function<void(std::int64_t)> sink)
{
    position_sink_ = std::move(sink);
}

void PlayerController::set_track_sink(std::function<void(int)> sink)
{
    track_sink_ = std::move(sink);
}

void PlayerController::set_video_page_sink(std::function<void(const std::string &)> sink)
{
    video_page_sink_ = std::move(sink);
}

void PlayerController::notify_video_page(const Track &track)
{
    if (track.is_video && video_page_sink_)
        video_page_sink_(std::to_string(track.id));
}

void PlayerController::set_track_favorite(int track_id, bool favorite, bool is_video)
{
    const auto &current = window_->global<Player>().get_current_track();
    if (current.id == track_id && current.is_video == is_video)
        window_->global<Player>().set_is_favorite(favorite);
}

void PlayerController::apply_quality_change()
{
    invalidate_prefetch();
}

float PlayerController::normalization_gain_db(const Loudness &loudness, float target_lufs) const
{
    const auto &settings = settings_.get();
    std::optional<float> gain;
    float peak = 1.0f;
    switch (settings.normalization_mode) {
    case LoudnessMode::off:
        return 0.0f;
    case LoudnessMode::track:
        gain = loudness.track_gain_db;
        peak = loudness.track_peak;
        break;
    case LoudnessMode::album:
        if (loudness.album_gain_db) {
            gain = loudness.album_gain_db;
            peak = loudness.album_peak;
        } else {
            gain = loudness.track_gain_db;
            peak = loudness.track_peak;
        }
        break;
    }
    if (!gain)
        return 0.0f;
    float total = *gain + (target_lufs - k_tidal_reference_lufs);
    if (peak > 0.0f)
        total = std::min(total, -20.0f * std::log10(peak));
    return total;
}

void PlayerController::apply_normalization_change(float target_lufs)
{
    if (video_active_)
        return;
    engine_.set_gain_db(normalization_gain_db(current_loudness_, target_lufs));
}

void PlayerController::play_video_solo(std::string video_id)
{
    if (has_current())
        push_history(current_track());

    invalidate_prefetch();
    queue_.clear();
    preceding_.clear();
    Track stub;
    stub.id = video_numeric_id(video_id);
    stub.is_video = true;
    context_full_.assign(1, stub);
    manual_count_ = 0;
    rebuild_queue_model();
    window_->global<Player>().set_queue_context(PlayContext{});
    play_video(std::move(video_id), stub);
    sync_history_model();
}

void PlayerController::play_video(std::string video_id, const Track &track, bool use_processing)
{
    audio_loading_ = false;
    resolving_audio_ = false;
    last_fm_.end(engine_.rendered_ns());
    media_stopped_ = false;
    const std::uint64_t generation = ++generation_;
    playing_generation_ = generation_;
    invalidate_prefetch();
    engine_.stop();
    engine_.suspend();
    video_frame_timer_.stop();
    video_engine_.unload();
    video_engine_.set_on_ended(
        [this, generation] {
            dispatch_to_ui(
                [this, generation] {
                    if (video_active_ && generation_ == generation)
                        finish_video();
                });
        });

    last_pip_frame_ = {};
    video_active_ = true;
    video_error_shown_ = false;
    current_video_id_ = video_id;

    auto &player = window_->global<Player>();
    player.set_is_video(true);
    player.set_video_chrome_hidden(false);
    player.set_video_frame(slint::Image());
    player.set_video_error(slint::SharedString{});
    player.set_quality_label(slint::SharedString{});
    player.set_is_playing(false);
    apply_track(track, generation);
    if (!settings_.get().audio_output.empty() && settings_.get().bit_perfect && settings_.get().bit_perfect_strict && !use_processing) {
        end_video({});
        block_bit_perfect(window_->global<UiMessages>().invoke_bit_perfect_video_blocked());
        return;
    }

    client_.get_raw(
        tidal::routes::video_manifest(video_id),
        tidal::Params{{"uriScheme", "HTTPS"}, {"usage", "PLAYBACK"}},
        [this, generation, video_id](std::string body) { on_video_manifest(video_id, std::move(body), generation); },
        [this, generation](tidal::Error) {
            if (generation_ == generation)
                fail_video(window_->global<UiMessages>().invoke_couldnt_reach_the_video_stream());
        });

    fetch_video_info(video_id, generation_, true);
}

void PlayerController::show_video_page(const std::string &video_id)
{
    if (video_active_ && video_id == current_video_id_) {
        window_->global<Navigation>().set_page(NavPage::Video);
        return;
    }
    if (!video_active_) {
        current_video_id_ = video_id;
        fetch_video_info(video_id, generation_, false);
    }
}

void PlayerController::fetch_video_info(const std::string &video_id, std::uint64_t generation,
                                        bool autoplay)
{
    client_.get_raw(
        tidal::routes::video(video_id), {{"include", "artists, thumbnailArt"}},
        [this, generation, video_id, autoplay](std::string body) {
            if (generation_ != generation || video_id != current_video_id_)
                return;
            simdjson::dom::parser parser;
            simdjson::dom::element root;
            if (parser.parse(body).get(root) != simdjson::SUCCESS) {
                if (autoplay)
                    fail_video(window_->global<UiMessages>().invoke_couldnt_load_this_video());
                return;
            }
            const auto included = tidal::build_included_map(root);
            tidal::Track track;
            track.is_video = true;
            const auto data = tidal::json::field(root, "data");
            if (!data) {
                if (autoplay)
                    fail_video(window_->global<UiMessages>().invoke_couldnt_load_this_video());
                return;
            }
            track.id = video_numeric_id(video_id);
            if (const auto attributes = tidal::json::field(*data, "attributes")) {
                track.title = tidal::json::str(*attributes, "title");
                track.duration = tidal::iso_duration_seconds(tidal::json::str(*attributes, "duration"));
            }
            track.cover = tidal::artwork_files(*data, "thumbnailArt", included);
            if (const auto artist_refs = tidal::json::field(*data, "relationships")) {
                if (const auto entries = tidal::json::field(*artist_refs, "artists")) {
                    if (const auto refs = tidal::json::array(*entries, "data")) {
                        for (auto ref : *refs) {
                            const auto artist =
                                tidal::resolve(included, tidal::json::str(ref, "type"),
                                               tidal::json::str(ref, "id"));
                            if (!artist)
                                continue;
                            if (const auto artist_attributes =
                                    tidal::json::field(*artist, "attributes")) {
                                tidal::TrackArtist artist_entry;
                                artist_entry.id =
                                    video_numeric_id(tidal::json::str(*artist, "id"));
                                artist_entry.name = tidal::json::str(*artist_attributes, "name");
                                if (!artist_entry.name.empty())
                                    track.artists.push_back(std::move(artist_entry));
                            }
                        }
                    }
                }
            }
            apply_track(to_track(track), generation);
        },
        [this, generation, autoplay](tidal::Error) {
            if (generation_ == generation && autoplay)
                fail_video(window_->global<UiMessages>().invoke_couldnt_load_this_video());
        });

    const tidal::Route thumbnail_route{tidal::routes::openapi_base,
                                       "videos/" + video_id + "/relationships/thumbnailArt",
                                       tidal::routes::jsonapi_accept, true};
    client_.get_raw(
        thumbnail_route, {{"include", "thumbnailArt"}},
        [this, generation, video_id](std::string body) {
            if (generation_ != generation || video_id != current_video_id_)
                return;
            simdjson::dom::parser parser;
            simdjson::dom::element root;
            if (parser.parse(body).get(root) != simdjson::SUCCESS)
                return;
            std::vector<tidal::ArtworkFile> files;
            const auto data = tidal::json::array(root, "data");
            if (!data || data->size() == 0)
                return;
            if (const auto attributes = tidal::json::field((*data).at(0), "attributes")) {
                if (const auto entries = tidal::json::array(*attributes, "files")) {
                    for (auto entry : *entries) {
                        tidal::ArtworkFile file;
                        file.href = tidal::json::str(entry, "href");
                        if (file.href.empty())
                            continue;
                        if (const auto meta = tidal::json::field(entry, "meta"))
                            file.width = static_cast<int>(tidal::json::integer(*meta, "width"));
                        files.push_back(std::move(file));
                    }
                }
            }
            const std::string thumb = tidal::cover_url(files, 640);
            if (thumb.empty())
                return;
            window_->global<Player>().set_cover(covers_.get(thumb));
            covers_.when_ready(thumb,
                               [this, generation](slint::Image image) {
                                   if (generation_ == generation)
                                       window_->global<Player>().set_cover(image);
                               });
            covers_.when_path_ready(thumb,
                                    [this, generation](const std::string &path) {
                                        if (generation_ == generation)
                                            push_media_metadata(file_bytes(path));
                                    });
        },
        [](tidal::Error) {});
}

void PlayerController::on_video_manifest(const std::string &video_id, std::string body,
                                         std::uint64_t generation)
{
    if (generation_ != generation || video_id != current_video_id_ || !video_active_)
        return;

    const auto manifest = tidal::parse_video_manifest(body);
    if (!manifest) {
        fail_video(window_->global<UiMessages>().invoke_video_unavailable());
        return;
    }
    if (manifest->encrypted) {
        fail_video(window_->global<UiMessages>().invoke_video_protected());
        return;
    }

    const std::string master_url = manifest->url;
    client_.get_raw(
        tidal::Route{"", master_url, "*/*", false}, {},
        [this, generation, video_id, master_url](std::string master) {
            if (generation_ != generation || video_id != current_video_id_ || !video_active_)
                return;
            const auto variant = tidal::pick_hls_variant(master, video_quality_target_for(settings_.get().video_quality));
            std::string stream_url = master_url;
            if (variant) {
                stream_url = variant->starts_with("https://") || variant->starts_with("http://")
                                 ? *variant
                                 : tidal::resolve_media_url(master_url, *variant)
                                       .value_or(*variant);
            }
            if (!video_engine_.load(stream_url)) {
                fail_video(ui_error(window_, video_engine_.error(),
                               window_->global<UiMessages>().invoke_couldnt_load_this_video()));
                return;
            }
            video_engine_.set_volume(muted_ ? 0.0f : perceptual_volume(volume_));
            video_frame_timer_.start(slint::TimerMode::Repeated, std::chrono::milliseconds(33),
                                     [this] { apply_video_frame(); });
        },
        [this, generation](tidal::Error) {
            if (generation_ == generation)
                fail_video(window_->global<UiMessages>().invoke_couldnt_reach_the_video_stream());
        });
}

void PlayerController::apply_video_frame()
{
    if (!video_active_)
        return;

    const bool on_video_page = window_->global<Navigation>().get_page() == NavPage::Video;
    if (!on_video_page) {
        const auto now = std::chrono::steady_clock::now();
        if (now - last_pip_frame_ < k_pip_frame_interval)
            return;
        last_pip_frame_ = now;
    }

    std::uint32_t display_width = k_pip_display_width;
    std::uint32_t display_height = k_pip_display_height;
    if (on_video_page) {
        const auto &player = window_->global<Player>();
        const float scale = window_->window().scale_factor();
        const auto area_width =
            static_cast<std::uint32_t>(std::lround(player.get_video_area_width() * scale));
        const auto area_height =
            static_cast<std::uint32_t>(std::lround(player.get_video_area_height() * scale));
        if (area_width > 0 && area_height > 0) {
            display_width = area_width;
            display_height = area_height;
        } else {
            const auto window_size = window_->window().size();
            display_width = window_size.width;
            display_height = window_size.height;
        }
    }

    auto frame = video_engine_.render_frame(display_width, display_height);
    if (!frame || !frame->rgba || frame->width == 0 || frame->height == 0)
        return;

    auto &player = window_->global<Player>();
    const auto row_bytes = static_cast<std::size_t>(frame->width) * sizeof(slint::Rgba8Pixel);
    slint::SharedPixelBuffer<slint::Rgba8Pixel> buffer;
    if (frame->stride == static_cast<std::ptrdiff_t>(row_bytes)) {
        buffer = {frame->width, frame->height,
                  reinterpret_cast<const slint::Rgba8Pixel *>(frame->rgba)};
    } else {
        buffer = {frame->width, frame->height};
        auto *destination = buffer.begin();
        for (std::uint32_t row = 0; row < frame->height; ++row) {
            std::memcpy(destination + static_cast<std::size_t>(row) * frame->width,
                        frame->rgba + static_cast<std::ptrdiff_t>(row) * frame->stride, row_bytes);
        }
    }
    player.set_video_frame(slint::Image(std::move(buffer)));
    if (player.get_quality_label().empty())
        player.set_quality_label(
            slint::SharedString{video_quality_label(frame->source_height)});
}

std::string PlayerController::video_quality_label(std::uint32_t height) const
{
    if (height >= 2160)
        return "4K";
    if (height >= 1440)
        return "1440p";
    if (height >= 1080)
        return "1080p";
    if (height >= 720)
        return "720p";
    return std::to_string(height) + "p";
}

void PlayerController::end_video(std::string_view error_message)
{
    const bool was_active = video_active_;
    video_active_ = false;
    video_frame_timer_.stop();
    video_engine_.unload();
    auto &player = window_->global<Player>();
    player.set_is_video(false);
    player.set_video_chrome_hidden(false);
    player.set_video_frame(slint::Image());
    player.set_is_playing(false);
    player.set_progress(0);
    player.set_quality_label(slint::SharedString{});
    if (!error_message.empty()) {
        player.set_video_error(slint::SharedString{error_message});
        window_->global<Notifier>().invoke_show(slint::SharedString{error_message}, NotificationSeverity::Error);
    } else if (was_active) {
        auto &navigation = window_->global<Navigation>();
        if (navigation.get_page() == NavPage::Video && navigation.get_can_go_back())
            navigation.invoke_back();
    }
}

void PlayerController::fail_video(std::string_view error_message)
{
    end_video(error_message);
    if (!queue_.empty())
        begin_track_from_queue_front();
}

void PlayerController::finish_video()
{
    if (repeat_mode_ == RepeatMode::One) {
        video_engine_.seek_ms(0);
        video_engine_.play();
        if (media_controls_)
            media_controls_->notify_seek(0);
        return;
    }
    end_video({});
    if (queue_.empty() && repeat_mode_ == RepeatMode::All && !context_full_.empty())
        refill_context();
    if (queue_.empty())
        return;
    begin_track_from_queue_front();
}

void PlayerController::sign_out_reset()
{
    last_fm_.end(engine_.rendered_ns());
    media_stopped_ = false;
    audio_loading_ = false;
    resolving_audio_ = false;
    play_requested_ = false;
    window_->global<AudioOutputView>().set_playback_error(slint::SharedString{});
    ++generation_;
    engine_.stop();
    end_video({});
    window_->global<Player>().set_video_error(slint::SharedString{});
    current_video_id_.clear();
    history_.clear();
    sync_history_model();
    queue_clear();

    auto &player = window_->global<Player>();
    player.set_current_track(Track{});
    player.set_title_line(slint::SharedString{});
    player.set_cover(slint::Image());
    player.set_is_playing(false);
    player.set_is_favorite(false);
    player.set_progress(0);
    player.set_error(slint::SharedString{});

    if (media_controls_) {
        media_controls_->set_status(media::PlaybackStatus::stopped);
        media_metadata_ = {};
        media_controls_->set_metadata(media_metadata_);
    }
    media_status_.reset();
}

void PlayerController::refresh_favorite()
{
    const Track current = window_->global<Player>().get_current_track();
    if (current.id == 0)
        return;
    const tidal::fav_kind fav = current.is_video ? tidal::fav_kind::video : tidal::fav_kind::track;
    set_track_favorite(current.id, favorites_.is_favorite(fav, std::to_string(current.id)),
                       current.is_video);
}

} // namespace slidal
