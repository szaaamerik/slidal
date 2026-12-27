#include "player_controller.h"

#include "controllers/song_rows.h"
#include "core/tidal/radio.h"
#include "core/tidal/routes.h"
#include "core/tidal/json.h"
#include "player/video_frame.h"
#include "player/kawarp.h"
#include <algorithm>
#include <chrono>
#include <unordered_set>

namespace slidal
{
namespace
{
constexpr std::uint64_t k_restart_threshold_ms = 3000;
constexpr std::uint64_t k_prefetch_remaining_ms = 30000;
constexpr int k_max_consecutive_failures = 3;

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

} // namespace

PlayerController::PlayerController(tidal::TidalClient &client, tidal::FavoritesService &favorites, CoverLoader &covers,
                                   Dispatcher dispatch, SettingsStore &settings,
                                   slint::ComponentHandle<AppWindow> window)
    : client_(client), favorites_(favorites), covers_(covers), settings_(settings), window_(std::move(window)),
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
      audio_output_(window_->global<AudioOutputView>(), engine_, settings_, [this] { renegotiate_audio_output(); }),
      equalizer_(window_->global<EqualizerView>(), engine_, settings_),
      audio_(engine_, client_, settings_, window_,
             {.loaded = [this](std::uint64_t output) { on_audio_loaded(current_track(), output); },
              .finished = [this](std::uint64_t output) { on_finished(output); },
              .advanced = [this](const UpcomingTrack &track, std::uint64_t revision,
                                 std::uint64_t output) { on_advanced(track, revision, output); },
              .failed = [this](slint::SharedString reason, bool skip,
                               playback::PlaybackFailure failure) { handle_playback_failure(reason, skip, failure); },
              .blocked = [this](slint::SharedString reason) { block_bit_perfect(reason); },
              .preview_required = [this] {
                  handle_playback_failure(window_->global<UiMessages>().invoke_full_track_playback_unavailable(),
                                          false, playback::PlaybackFailure::unavailable);
              },
              .preview_started = [this] { window_->global<Player>().set_is_preview(true); }}),
      video_(client_, covers_, settings_, window_,
             {.metadata = [this](const Track &track) { apply_track(track, generation_); },
              .thumbnail = [this](const std::string &path) { media_.thumbnail(path); },
              .finished = [this] { finish_video(); },
              .failed = [this](std::string_view reason,
                               playback::PlaybackFailure failure) { fail_video(reason, failure); },
              .blocked = [this](slint::SharedString reason) { block_bit_perfect(reason); }})
{
    volume_ = settings_.get().volume;
    power_monitor_ = power::PowerMonitor::create([this](bool sleeping) { engine_.set_system_sleeping(sleeping); });
    default_device_monitor_ =
        audio::DefaultDeviceMonitor::create([this](bool default_changed) { engine_.refresh_outputs(default_changed); });

    auto &player = window_->global<Player>();
    player.set_volume(audio::displayed_volume(volume_));
    player.set_is_muted(muted_);

    player.on_play_context([this](std::shared_ptr<slint::Model<Song>> songs, int index, const PlayContext &context) {
        play_context(std::move(songs), index, false, context);
    });
    player.on_play_context_shuffled(
        [this](std::shared_ptr<slint::Model<Song>> songs, int index, const PlayContext &context) {
            play_context(std::move(songs), index, true, context);
        });
    auto backdrop = std::make_shared<Kawarp>(window_->window(), settings_.get().hardware_acceleration);
    player.on_artwork_time([] {
        using namespace std::chrono;
        return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    });
    player.on_render_artwork([backdrop](const slint::Image &previous, const slint::Image &current,
                                        const slint::Image &outgoing, const slint::Image &shown,
                                        float progress, float elapsed, float clock, int size) {
        return backdrop->render(previous, current, outgoing, shown, progress, elapsed, clock, size);
    });
    player.on_release_backdrop([backdrop] { backdrop->reset(); });
    window_->on_artwork_suspension_changed([this] { sync_motion_timer(); });
    player.on_request_motion_cover([this](int album_id) { request_motion_cover(album_id); });
    player.on_request_now_playing_cover([this](int size) {
        now_playing_cover_size_ = size;
        update_now_playing_cover(window_->global<Player>().get_current_track());
    });
    player.on_refresh_pointer([this](float x, float y) {
        window_->window().dispatch_pointer_move_event(slint::LogicalPosition({x, y}));
    });
    player.on_toggle_play([this] { toggle_playback(); });
    player.on_play_video_preview([this] {
        play_video_solo(std::to_string(window_->global<Player>().get_video_preview_id()));
    });
    window_->global<AudioOutputView>().on_recover_playback(
        [this](bool use_processing) { recover_bit_perfect(use_processing); });
    player.on_next([this] { skip_forward(); });
    player.on_previous([this] { go_back(); });
    player.on_toggle_shuffle([this] { toggle_shuffle(); });
    player.on_cycle_repeat([this] {
        if (remote_) {
            if (!remote_->available() || !connect_queue_command_sink_)
                return;
            const auto mode = next_repeat_mode(remote_->repeat());
            const auto action = mode == RepeatMode::All   ? connect::QueueAction::repeat_all
                                : mode == RepeatMode::One ? connect::QueueAction::repeat_one
                                                          : connect::QueueAction::repeat_off;
            connect_queue_command_sink_({action});
            return;
        }
        set_local_repeat_mode(next_repeat_mode(queue_.repeat()));
    });
    player.on_toggle_mute([this] { set_player_muted(!muted_); });
    player.on_seek([this](float position) {
        const float clamped = std::clamp(position, 0.0f, 1.0f);
        const auto duration = status().duration_ms;
        const auto target_ms = static_cast<std::uint64_t>(clamped * static_cast<float>(duration));
        window_->global<Player>().set_progress(clamped);
        seek_playback(target_ms);
    });
    player.on_volume_changed([this](int volume) {
        if (!set_player_volume(volume))
            window_->global<Player>().set_volume(audio::displayed_volume(volume_));
    });
    player.on_share_track([this](int track_id, bool is_video) {
        if (track_id == 0)
            return;
        window_->global<LinkClipboard>().invoke_copy_with_toast(slint::SharedString{
            "https://tidal.com/" + std::string(is_video ? "video" : "track") + "/" + std::to_string(track_id) + "/u"});
    });
    auto enqueue = [this](const Song &song, bool next) {
        if (remote_)
            return;
        audio_.invalidate_prefetch();
        model_.insert_queue_rows(queue_.insert_manual(song.track, next));
    };
    player.on_play_next([enqueue](const Song &song) { enqueue(song, true); });
    player.on_add_to_queue([enqueue](const Song &song) { enqueue(song, false); });
    player.on_add_songs_to_queue([this](std::shared_ptr<slint::Model<Song>> songs) {
        if (remote_ || !songs)
            return;
        std::vector<Track> tracks;
        tracks.reserve(songs->row_count());
        for (std::size_t i = 0; i < songs->row_count(); ++i)
            if (auto song = songs->row_data(i))
                tracks.push_back(std::move(song->track));
        if (tracks.empty())
            return;
        audio_.invalidate_prefetch();
        auto inserted = queue_.insert_manual(std::move(tracks));
        model_.insert_queue_rows(inserted);
        window_->global<Notifier>().invoke_tracks_added_to_queue(static_cast<int>(inserted.count));
    });
    player.on_play_history([this](int position) { play_history(position); });
    player.on_queue_jump([this](int position) { jump_to_queue_row(position); });
    player.on_queue_remove([this](int position) { queue_remove(position); });
    player.on_queue_revision([this] { return slint::SharedString{std::to_string(queue_.revision())}; });
    player.on_queue_manual_count([this] { return static_cast<int>(queue_.manual_count()); });
    player.on_queue_move([this](int from, int to, const slint::SharedString &revision) {
        if (remote_ || from < 0 || to < 0 || std::string_view(revision) != std::to_string(queue_.revision()))
            return false;
        if (!queue_.move(static_cast<std::size_t>(from), static_cast<std::size_t>(to), queue_.revision()))
            return false;
        audio_.invalidate_prefetch();
        model_.move_queue_row(static_cast<std::size_t>(from), static_cast<std::size_t>(to));
        return true;
    });
    player.on_queue_clear([this] {
        if (remote_)
            return;
        auto snapshot = queue_.upcoming_snapshot();
        queue_clear();
        cleared_queue_ = {std::move(snapshot), queue_.revision()};
        window_->global<Player>().set_queue_can_undo_clear(true);
    });
    player.on_queue_undo_clear([this] {
        if (remote_ || !cleared_queue_ || !queue_.restore_upcoming(cleared_queue_->first, cleared_queue_->second))
            return false;
        cleared_queue_.reset();
        audio_.invalidate_prefetch();
        rebuild_queue_model();
        return true;
    });
    player.on_history_remove([this](int position) {
        if (position < 0 || static_cast<std::size_t>(position) >= queue_.history().size())
            return;
        queue_.take_history(position);
        model_.sync_history_model();
    });

    engine_.set_volume(gain());
    engine_.set_direct_output(settings_.get().bit_perfect, settings_.get().bit_perfect_strict);
    progress_timer_.start(slint::TimerMode::Repeated, std::chrono::milliseconds(250), [this] { tick(); });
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

void PlayerController::play_songs(std::shared_ptr<slint::Model<Song>> songs, bool shuffled, const PlayContext &context)
{
    play_context(std::move(songs), 0, shuffled, context);
}

void PlayerController::play_context(std::shared_ptr<slint::Model<Song>> songs, int index, bool shuffled_request,
                                    const PlayContext &context)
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
        const auto state = status().state;
        if (same_media && (!player.get_is_preview() || state == playback::PlaybackState::playing) &&
            state != playback::PlaybackState::idle && state != playback::PlaybackState::failed) {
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

    remember_current();
    auto selected = queue_.replace(std::move(tracks), start_index, shuffled_request);
    if (!selected)
        return;
    model_.set_shuffle(queue_.shuffled());
    rebuild_queue_model();
    player.set_queue_context(context);
    start_track(*selected);
    notify_video_page(*selected);
}

void PlayerController::play_track(const tidal::Track &track)
{
    play_single_track(track, std::nullopt);
}

bool PlayerController::play_remote_track(const tidal::Track &track, std::uint64_t position_ms, bool autoplay,
                                         bool new_session)
{
    if (track.id <= 0)
        return false;

    set_remote_playback(true, new_session);
    remote_->invalidate();
    play_single_track(track, PlaybackStart{position_ms, autoplay});
    return true;
}

bool PlayerController::set_player_volume(int volume, bool unmute)
{
    if (!video_.active() && engine_.direct_active())
        return false;
    if (unmute && muted_) {
        muted_ = false;
        window_->global<Player>().set_is_muted(false);
    }
    volume_ = std::clamp(volume, 0, 100);
    apply_player_volume();
    settings_timer_.start(slint::TimerMode::SingleShot, std::chrono::milliseconds(400),
                          [this] { settings_.set_volume(volume_); });
    return true;
}

void PlayerController::set_volume_curve(audio::VolumeCurve curve)
{
    const auto previous = settings_.get().volume_curve;
    if (curve == previous)
        return;
    volume_ = audio::volume_from_gain(audio::gain_from_volume(volume_, previous), curve);
    settings_timer_.stop();
    settings_.set_volume_curve(curve, volume_);
    publish_volume();
}

void PlayerController::set_player_muted(bool muted)
{
    muted_ = muted;
    window_->global<Player>().set_is_muted(muted_);
    apply_player_volume();
}

float PlayerController::gain() const
{
    if (muted_)
        return 0.0f;
    return static_cast<float>(audio::gain_from_volume(volume_, settings_.get().volume_curve));
}

void PlayerController::update_now_playing_cover(const Track &track)
{
    std::string url;
    if (now_playing_cover_size_ > 0 && track.artwork) {
        std::vector<tidal::ArtworkFile> artwork;
        artwork.reserve(track.artwork->row_count());
        for (std::size_t index = 0; index < track.artwork->row_count(); ++index) {
            if (const auto file = track.artwork->row_data(index))
                artwork.push_back({std::string{file->href}, file->width});
        }
        url = tidal::cover_url(artwork, now_playing_cover_size_);
        if (url == std::string_view(track.cover_url))
            url.clear();
    }
    if (url == now_playing_cover_url_)
        return;

    now_playing_cover_url_ = url;
    window_->global<Player>().set_now_playing_cover(url.empty() ? slint::Image{} : covers_.get(url));
    if (!url.empty()) {
        covers_.when_ready(url, [this, url](slint::Image image) {
            if (url == now_playing_cover_url_)
                window_->global<Player>().set_now_playing_cover(image);
        });
    }
}

void PlayerController::request_motion_cover(int album_id)
{
    if (motion_album_id_ == album_id)
        return;
    motion_album_id_ = album_id;
    reset_motion_cover(0);
    if (album_id <= 0)
        return;

    start_motion_timeout();

    tidal::Route route{tidal::routes::desktop_base, "albums/" + std::to_string(album_id), "application/json", true, {{"x-tidal-token", std::string{tidal::config::client_id}}}};
    client_.get_json<std::string>(
        std::move(route), {{"countryCode", std::string{client_.country_code()}}},
        [](simdjson::dom::element album) -> std::optional<std::string> {
            auto id = tidal::json::str(album, "videoCover");
            if (id.empty() || id.find_first_not_of("0123456789abcdefABCDEF-") != std::string::npos)
                return std::string{};
            std::replace(id.begin(), id.end(), '-', '/');
            return "https://resources.tidal.com/videos/" + id + "/640x640.mp4";
        },
        [this, album_id](std::string url) {
            if (album_id != motion_album_id_ || motion_cover_ || window_->global<Player>().get_resolved_cover_album() == album_id)
                return;
            auto engine = std::make_unique<video::VideoEngine>();
            if (url.empty() || !engine->load(url, false)) {
                reset_motion_cover(motion_album_id_);
                return;
            }
            engine->set_muted(true);
            motion_cover_ = std::move(engine);
            sync_motion_timer();
        },
        [this, album_id](tidal::Error) {
            if (album_id == motion_album_id_ && !motion_cover_)
                reset_motion_cover(motion_album_id_);
        });
}

void PlayerController::reset_motion_cover(int resolved_album)
{
    motion_timeout_.stop();
    motion_timer_.stop();
    motion_cover_.reset();
    auto &player = window_->global<Player>();
    player.set_motion_cover_revealed(false);
    player.set_motion_cover({});
    player.set_resolved_cover_album(resolved_album);
}

void PlayerController::start_motion_timeout()
{
    motion_timeout_.start(slint::TimerMode::SingleShot, std::chrono::seconds(5),
                          [this] { reset_motion_cover(motion_album_id_); });
}

void PlayerController::sync_motion_timer()
{
    if (!motion_cover_)
        return;
    if (window_->get_artwork_suspended()) {
        motion_timer_.stop();
        motion_timeout_.stop();
        motion_cover_->pause();
        return;
    }
    if (window_->global<Player>().get_resolved_cover_album() != motion_album_id_ && !motion_timeout_.running())
        start_motion_timeout();
    motion_timer_.start(slint::TimerMode::Repeated, std::chrono::milliseconds(33),
                        [this] { update_motion_cover(); });
}

void PlayerController::update_motion_cover()
{
    auto &player = window_->global<Player>();
    if (motion_cover_->failed()) {
        reset_motion_cover(motion_album_id_);
        return;
    }
    const bool awaiting_first_frame = player.get_resolved_cover_album() != motion_album_id_;
    if (!awaiting_first_frame && (!player.get_motion_cover_revealed() || !player.get_is_playing())) {
        motion_cover_->pause();
        return;
    }
    if (motion_cover_->state() == video::VideoEngine::State::stopped)
        motion_cover_->seek_ms(0);
    motion_cover_->play();
    if (auto frame = motion_cover_->render_frame(384, 384); frame && frame->rgba) {
        if (awaiting_first_frame) {
            motion_cover_->pause();
            motion_timeout_.stop();
            player.set_resolved_cover_album(motion_album_id_);
        }
        player.set_motion_cover(video_frame_image(*frame));
    }
}

void PlayerController::apply_player_volume()
{
    const float gain = this->gain();
    if (video_.active())
        video_.set_volume(gain);
    engine_.set_volume(gain);
    publish_volume();
}

void PlayerController::publish_volume()
{
    window_->global<Player>().set_volume(audio::displayed_volume(volume_));
    media_.set_volume(volume_level());
    if (status_sink_)
        status_sink_(this->status());
}

void PlayerController::play()
{
    if (media_stopped_) {
        toggle_playback();
        return;
    }
    if (video_.active()) {
        if (video_.status().state == playback::PlaybackState::ended)
            media_.notify_seek(0);
        video_.set_playing(true);
        return;
    }

    const auto state = audio_.status();
    if (!has_current())
        return;
    if (state.state == playback::PlaybackState::idle ||
        (audio_.ended() && window_->global<Player>().get_is_preview()) ||
        (remote_ && (audio_.ended() || remote_failure_ != playback::PlaybackFailure::none ||
                     (state.duration_ms && state.position_ms >= state.duration_ms)))) {
        start_track(current_track(), remote_ ? std::optional{PlaybackStart{}} : std::nullopt);
        return;
    }
    audio_.set_playing(true);
}

void PlayerController::pause()
{
    if (video_.active())
        video_.set_playing(false);
    else
        audio_.set_playing(false);
}

void PlayerController::stop()
{
    if (!has_current() || media_stopped_)
        return;
    ++generation_;
    remote_failure_ = playback::PlaybackFailure::none;

    media_stopped_ = true;
    if (video_.active())
        video_.end_video({});
    last_fm_.end(engine_.rendered_ns());
    audio_.stop();
    media_.stopped();
    publish_status();
}

bool PlayerController::retry(std::uint64_t id)
{
    if (!remote_ || id != generation_ || remote_failure_ != playback::PlaybackFailure::temporary || media_stopped_)
        return false;
    start_track(current_track(), PlaybackStart{remote_last_position_ms_, retry_autoplay_});
    return true;
}

playback::PlaybackStatus PlayerController::status() const
{
    using playback::PlaybackState;

    playback::PlaybackStatus result;
    if (remote_ && remote_failure_ != playback::PlaybackFailure::none) {
        result.state = PlaybackState::failed;
        result.failure = remote_failure_;
        result.position_ms = remote_last_position_ms_;
        result.requested = retry_autoplay_;
    } else if (!media_stopped_ && has_current()) {
        result = video_.active() ? video_.status() : audio_.status();
    }
    result.volume = static_cast<std::uint8_t>(audio::displayed_volume(volume_));
    result.muted = muted_;
    return result;
}

void PlayerController::set_status_sink(std::function<void(playback::PlaybackStatus)> sink)
{
    status_sink_ = std::move(sink);
}

void PlayerController::set_connect_queue_command_sink(std::function<void(connect::QueueCommand)> sink)
{
    connect_queue_command_sink_ = std::move(sink);
}

void PlayerController::set_remote_playback(bool active, bool reset)
{
    if (active == remote_.has_value() && !reset)
        return;
    audio_.invalidate_prefetch();

    if (active)
        remote_.emplace(
            model_, client_, [this](bool only_uncommitted) { audio_.invalidate_prefetch(only_uncommitted); },
            [this](const UpcomingTrack &track, std::uint64_t revision) { audio_.enrich(track, revision); });
    else {
        remote_.reset();
        model_.set_remote(false);
    }
}

void PlayerController::play_single_track(const tidal::Track &track, std::optional<PlaybackStart> remote)
{
    remember_current();

    audio_.invalidate_prefetch();
    const Track row = to_track(track);
    queue_.reset(remote ? nullptr : &row);
    rebuild_queue_model();
    window_->global<Player>().set_queue_context(PlayContext{});
    start_track(row, remote);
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
    tidal::fetch_radio_tracks(
        client_, false, std::to_string(seed.id), fallback_artist_id,
        [this, generation](std::vector<tidal::Track> tracks) {
            radio_extend_in_flight_ = false;
            if (generation != generation_ || video_.active())
                return;

            std::unordered_set<int> queued;
            for (const Track &track : queue_.upcoming())
                queued.insert(track.id);
            for (const Track &track : queue_.history())
                queued.insert(track.id);
            std::vector<Track> fresh;
            for (auto &track : tracks)
                if (track.id != 0 && !queued.contains(track.id))
                    fresh.push_back(to_track(track));
            if (fresh.empty()) {
                stop_after_queue_end();
                return;
            }

            model_.insert_queue_rows(queue_.append(std::move(fresh)));
            begin_track_from_queue_front();
        },
        [this, generation](const tidal::Error &) {
            radio_extend_in_flight_ = false;
            if (generation == generation_)
                stop_after_queue_end();
        });
}

void PlayerController::stop_after_queue_end()
{
    audio_.invalidate_prefetch();
    window_->global<Player>().set_is_playing(false);
}

void PlayerController::play_queue_index(int position, bool open_video_page)
{
    if (remote_ || position < 0)
        return;
    auto selection = queue_.select(static_cast<std::size_t>(position));
    if (!selection)
        return;
    audio_.invalidate_prefetch();
    model_.remove_queue_rows(selection->rows);
    remember_current();
    start_track(selection->track);
    if (open_video_page)
        notify_video_page(selection->track);
}

void PlayerController::play_history(int position)
{
    if (position < 0)
        return;
    auto track = queue_.take_history(static_cast<std::size_t>(position));
    if (!track)
        return;
    audio_.invalidate_prefetch();
    if (has_current() && current_track().id != track->id)
        remember_current();
    start_track(*track);
    notify_video_page(*track);
}

void PlayerController::initialize_playback(std::optional<PlaybackStart> remote)
{
    set_remote_playback(remote.has_value());
    remote_failure_ = playback::PlaybackFailure::none;
    remote_last_position_ms_ = remote ? remote->position_ms : 0;
    retry_autoplay_ = remote && remote->autoplay;
}

void PlayerController::start_track(const Track &track, std::optional<PlaybackStart> remote)
{
    if (track.is_video) {
        play_video(std::to_string(track.id), track, false, remote);
        if (remote && video_.active())
            notify_video_page(track);
        model_.sync_history_model();
        return;
    }
    initialize_playback(remote);
    if (video_.active())
        video_.end_video({});
    ++generation_;
    apply_track(track, generation_);
    auto start = remote.value_or(PlaybackStart{});
    start.allow_preview = !remote;
    audio_.start(track.id, start);
    publish_status();
    model_.sync_history_model();
}

void PlayerController::remember_current()
{
    if (has_current() && current_can_enter_history_)
        queue_.push_history(current_track());
}

void PlayerController::renegotiate_audio_output()
{
    audio_.invalidate_prefetch();
    if (has_current() && window_->global<AudioOutputView>().get_playback_blocked()) {
        recover_bit_perfect(false);
        return;
    }
    if (!has_current() || current_track().is_video || media_stopped_ ||
        audio_.status().state == playback::PlaybackState::idle)
        return;

    window_->global<Player>().set_error(slint::SharedString{});
    audio_.restart(current_track().id);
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
        const auto remote = remote_ ? std::optional{PlaybackStart{remote_last_position_ms_, true}} : std::nullopt;
        play_video(video_.id(), current_track(), use_processing, remote);
        return;
    }
    auto resume = audio_.resume_point();
    resume.use_processing = use_processing;
    resume.autoplay = true;
    media_stopped_ = false;
    remote_failure_ = playback::PlaybackFailure::none;
    window_->global<AudioOutputView>().set_playback_error(slint::SharedString{});
    window_->global<Player>().set_error(slint::SharedString{});
    audio_.start(current_track().id, resume);
}

void PlayerController::block_bit_perfect(slint::SharedString reason)
{
    media_stopped_ = true;
    window_->global<AudioOutputView>().set_playback_error(reason);
    handle_playback_failure(reason, false);
}

void PlayerController::begin_track_from_queue_front()
{
    play_queue_index(0, false);
}

void PlayerController::go_back()
{
    if (remote_) {
        if (connect_queue_command_sink_)
            connect_queue_command_sink_({connect::QueueAction::previous});
        return;
    }
    if (!has_current())
        return;

    const auto position = status().position_ms;
    if (position > k_restart_threshold_ms || window_->global<Player>().get_is_preview()) {
        if (video_.active())
            video_.seek(0);
        else
            audio_.seek(0);
        media_.notify_seek(0);
        return;
    }

    auto previous = queue_.previous(current_track());
    if (!previous)
        return;
    audio_.invalidate_prefetch();
    model_.insert_queue_rows(previous->rows);
    start_track(previous->track);
}

void PlayerController::skip_forward()
{
    if (remote_) {
        if (connect_queue_command_sink_)
            connect_queue_command_sink_({connect::QueueAction::next});
        return;
    }
    if (queue_.upcoming().empty()) {
        if (queue_.can_refill())
            refill_context();
        else
            return;
    }
    play_queue_index(0, false);
}

void PlayerController::jump_to_queue_row(int position)
{
    if (!remote_) {
        play_queue_index(position);
        return;
    }
    if (position < 0 || !remote_->revision() || !connect_queue_command_sink_)
        return;
    if (const auto song = remote_->at(static_cast<std::size_t>(position)); song && !song->item_id.empty())
        connect_queue_command_sink_({connect::QueueAction::select, remote_->revision(), std::string{song->item_id}});
}

void PlayerController::queue_remove(int position)
{
    if (remote_ || position < 0)
        return;
    if (auto removed = queue_.remove(static_cast<std::size_t>(position))) {
        audio_.invalidate_prefetch();
        model_.remove_queue_rows(*removed);
    }
}

void PlayerController::queue_clear()
{
    audio_.invalidate_prefetch();
    queue_.reset();
    rebuild_queue_model();
}

void PlayerController::set_local_repeat_mode(RepeatMode mode)
{
    if (queue_.repeat() == mode)
        return;
    queue_.set_repeat(mode);
    if (mode == RepeatMode::One)
        audio_.invalidate_prefetch(true);
    model_.set_repeat(mode);
}

void PlayerController::toggle_shuffle()
{
    if (remote_) {
        if (remote_->available() && connect_queue_command_sink_)
            connect_queue_command_sink_(
                {remote_->shuffled() ? connect::QueueAction::shuffle_off : connect::QueueAction::shuffle_on});
        return;
    }
    audio_.invalidate_prefetch();
    queue_.toggle_shuffle(current_track());
    model_.set_shuffle(queue_.shuffled());
    rebuild_queue_model();
}

void PlayerController::rebuild_queue_model()
{
    if (remote_)
        return;
    model_.rebuild_queue_model();
}

void PlayerController::refill_context()
{
    queue_.refill_context(current_track());
    rebuild_queue_model();
}

bool PlayerController::has_current() const
{
    return window_->global<Player>().get_has_track();
}

Track PlayerController::current_track() const
{
    return window_->global<Player>().get_current_track();
}

void PlayerController::handle_playback_failure(slint::SharedString reason, bool skip, playback::PlaybackFailure failure)
{
    if (remote_) {
        if (remote_failure_ != playback::PlaybackFailure::none)
            return;
        if (audio_.loading())
            remote_last_position_ms_ = audio_.resume_point().position_ms;
        retry_autoplay_ = current_track().is_video ? video_.status().requested : audio_.resume_point().autoplay;
        remote_failure_ = failure;
        skip = false;
        if (status_sink_)
            status_sink_(this->status());
    }
    if (skip && ++consecutive_failures_ >= k_max_consecutive_failures) {
        reason = window_->global<UiMessages>().invoke_consecutive_playback_failures(k_max_consecutive_failures);
        skip = false;
    }

    bool advance = skip;
    if (advance) {
        if (queue_.upcoming().empty() && queue_.can_refill())
            refill_context();
        advance = !queue_.upcoming().empty();
    }

    const auto message = window_->global<UiMessages>().invoke_track_playback_failed(
        slint::SharedString{title_line(current_track())}, reason);
    if (!advance) {
        last_fm_.end(engine_.rendered_ns());
        audio_.stop();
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
    ++track_revision_;
    media_stopped_ = false;
    current_can_enter_history_ = track.is_video;
    window_->global<AudioOutputView>().set_playback_error(slint::SharedString{});
    const auto &notifier = window_->global<Notifier>();
    if (notifier.get_audio_output_action())
        notifier.invoke_dismiss();
    if (track_sink_)
        track_sink_(track);

    auto &player = window_->global<Player>();
    player.set_is_preview(false);
    player.set_preview_duration(0);
    player.set_current_track(track);
    update_now_playing_cover(track);
    player.set_title_line(slint::SharedString{title_line(track)});
    const tidal::fav_kind fav = track.is_video ? tidal::fav_kind::video : tidal::fav_kind::track;
    player.set_is_favorite(favorites_.is_favorite(fav, std::to_string(track.id)));
    player.set_error(slint::SharedString{});
    player.set_quality_label(slint::SharedString{});
    player.set_progress(0);
    media_.update_media_metadata(track);

    const std::string url{track.cover_url};
    if (url.empty()) {
        if (!video_.active())
            player.set_cover(slint::Image());
        return;
    }

    player.set_cover(covers_.get(url));
    covers_.when_ready(url, [this, generation](slint::Image image) {
        if (generation_ == generation)
            window_->global<Player>().set_cover(image);
    });
    covers_.when_path_ready(url, [this, generation](const std::string &path) {
        if (generation_ == generation)
            media_.thumbnail(path);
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
            start_track(current_track(), remote_ ? std::optional{PlaybackStart{}} : std::nullopt);
        return;
    }

    const auto snapshot = status();
    const bool playing = snapshot.state == playback::PlaybackState::playing ||
                         (snapshot.state == playback::PlaybackState::buffering && snapshot.requested);
    if (playing)
        pause();
    else
        play();
}

void PlayerController::seek_playback(std::uint64_t target_ms)
{
    if (remote_)
        remote_last_position_ms_ = target_ms;
    if (video_.active()) {
        video_.seek(target_ms);
    } else
        audio_.seek(target_ms);
    tick();
    media_.notify_seek(target_ms);
}

void PlayerController::on_audio_loaded(const Track &track, std::uint64_t output_ns)
{
    last_fm_.end(output_ns);
    const auto &player = window_->global<Player>();
    if (player.get_is_preview()) {
        auto preview = track;
        preview.duration = static_cast<int>((audio_.status().duration_ms + 500) / 1000);
        player.set_preview_duration(preview.duration);
        media_.update_media_metadata(preview);
    } else {
        current_can_enter_history_ = true;
        begin_last_fm_track(track, output_ns);
    }
    media_.position(publish_status());
}

void PlayerController::on_finished(std::uint64_t output_ns)
{
    last_fm_.end(output_ns);
    if (remote_) {
        stop_after_queue_end();
        return;
    }
    const bool preview = window_->global<Player>().get_is_preview();
    if (queue_.repeat() == RepeatMode::One) {
        if (!preview)
            begin_last_fm_track(current_track(), output_ns);
        audio_.seek(0);
        audio_.set_playing(true);
        media_.notify_seek(0);
        return;
    }
    if (queue_.upcoming().empty() && queue_.can_refill())
        refill_context();
    if (queue_.upcoming().empty()) {
        if (!preview && settings_.get().autoplay)
            extend_radio();
        else
            stop_after_queue_end();
        return;
    }
    begin_track_from_queue_front();
}

void PlayerController::on_advanced(const UpcomingTrack &next, std::uint64_t revision, std::uint64_t output_ns)
{
    last_fm_.end(output_ns);
    ++generation_;
    const auto &track = next.track;
    if (remote_) {
        remote_last_position_ms_ = 0;
        remote_failure_ = playback::PlaybackFailure::none;
        remote_->advance(next.item_id);
    } else {
        if (auto selected = queue_.select(0))
            model_.remove_queue_rows(selected->rows);
    }
    remember_current();
    apply_track(track, generation_);
    current_can_enter_history_ = true;
    publish_status();
    if (remote_ && connect_queue_command_sink_)
        connect_queue_command_sink_({connect::QueueAction::advanced, revision, std::string{next.item_id}});
    begin_last_fm_track(track, output_ns);
    model_.sync_history_model();
}

void PlayerController::begin_last_fm_track(const Track &track, std::uint64_t output_ns)
{
    const auto state = window_->global<SettingsView>().get_last_fm_state();
    if ((state != LastFmLinkState::Linked && state != LastFmLinkState::UnlinkFailed) || !track.artists)
        return;

    const auto artist = track.artists->row_data(0);
    if (!artist || artist->name.empty() || track.title.empty())
        return;

    last_fm_.begin(
        {std::string{artist->name}, title_line(track), std::string{track.album}, track.duration, track.track_number},
        output_ns);
}

playback::PlaybackStatus PlayerController::publish_status()
{
    const auto snapshot = status();
    using playback::PlaybackState;
    if (remote_ && (snapshot.state == PlaybackState::playing || snapshot.state == PlaybackState::paused))
        remote_last_position_ms_ = snapshot.position_ms;
    if (status_sink_)
        status_sink_(snapshot);
    media_.update(snapshot);
    return snapshot;
}

void PlayerController::tick()
{
    if (video_.active())
        video_.tick();
    const auto snapshot = publish_status();
    using playback::PlaybackState;
    const bool playing = snapshot.state == PlaybackState::playing;
    const auto position = snapshot.position_ms;
    const auto duration = snapshot.duration_ms;
    const auto &player = window_->global<Player>();
#ifdef __linux__
    const bool can_advance = remote_ ? remote_->available() : !queue_.upcoming().empty() || queue_.can_refill();
    const bool can_go_back = remote_ ? remote_->available() : queue_.can_go_back() || position > k_restart_threshold_ms;
    media_.set_navigation(can_advance, has_current() && can_go_back);
    media_.position(snapshot);
#endif
    player.set_is_playing(playing || (snapshot.state == PlaybackState::buffering && snapshot.requested));
    if (snapshot.state == PlaybackState::buffering)
        return;
    player.set_progress(duration ? std::clamp(static_cast<float>(position) / static_cast<float>(duration), 0.0f, 1.0f)
                                 : 0.0f);
    if (video_.active())
        return;
    if (player.get_is_preview())
        return;
    if (playing)
        consecutive_failures_ = 0;
    last_fm_.sample(engine_.rendered_ns());
    if (position_sink_)
        position_sink_(static_cast<std::int64_t>(position));

    if ((!settings_.get().audio_output.empty() && settings_.get().bit_perfect) || audio_.prefetching() ||
        duration == 0 || !playing)
        return;
    if (position >= duration || duration - position > k_prefetch_remaining_ms)
        return;

    if ((remote_ ? remote_->repeat() : queue_.repeat()) == RepeatMode::One ||
        (remote_ && (!remote_->revision() || !connect_queue_command_sink_)))
        return;
    std::optional<UpcomingTrack> next;
    if (remote_) {
        if (auto front = remote_->at(0))
            next = *front;
    } else if (!queue_.upcoming().empty())
        next = UpcomingTrack{queue_.upcoming().front(), {}};
    if (!next || next->track.is_video ||
        (remote_ && (next->item_id.empty() || std::string_view(next->item_id).size() > 1024)))
        return;
    audio_.prepare(std::move(*next), remote_ ? remote_->revision() : 0);
}

void PlayerController::set_position_sink(std::function<void(std::int64_t)> sink)
{
    position_sink_ = std::move(sink);
}

void PlayerController::set_track_sink(std::function<void(const Track &)> sink)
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
    audio_.invalidate_prefetch();
}

void PlayerController::apply_normalization_change(float target_lufs)
{
    if (!video_.active())
        audio_.apply_normalization_change(target_lufs);
}

void PlayerController::play_video_solo(std::string video_id)
{
    remember_current();

    audio_.invalidate_prefetch();
    Track stub;
    stub.id = VideoPlayback::video_numeric_id(video_id);
    stub.is_video = true;
    queue_.reset(&stub);
    rebuild_queue_model();
    window_->global<Player>().set_queue_context(PlayContext{});
    play_video(std::move(video_id), stub);
    model_.sync_history_model();
}

void PlayerController::play_video(std::string video_id, const Track &track, bool use_processing,
                                  std::optional<PlaybackStart> remote)
{
    initialize_playback(remote);
    last_fm_.end(engine_.rendered_ns());
    media_stopped_ = false;
    ++generation_;
    audio_.suspend();
    auto start = remote.value_or(PlaybackStart{});
    start.use_processing = use_processing;
    video_.start(std::move(video_id), track, start, gain(), !remote);
    publish_status();
}

void PlayerController::show_video_page(const std::string &video_id)
{
    video_.show_video_page(video_id);
}

void PlayerController::fail_video(std::string_view error_message, playback::PlaybackFailure failure)
{
    if (remote_) {
        video_.end_video({});
        handle_playback_failure(slint::SharedString{error_message}, false, failure);
        return;
    }
    video_.end_video(error_message);
    if (!queue_.upcoming().empty())
        begin_track_from_queue_front();
}

void PlayerController::finish_video()
{
    if (remote_) {
        window_->global<Player>().set_is_playing(false);
        return;
    }
    if (queue_.repeat() == RepeatMode::One) {
        video_.set_playing(true);
        media_.notify_seek(0);
        return;
    }
    video_.end_video({});
    if (queue_.upcoming().empty() && queue_.can_refill())
        refill_context();
    if (queue_.upcoming().empty())
        return;
    begin_track_from_queue_front();
}

void PlayerController::sign_out_reset()
{
    set_remote_playback(false);
    last_fm_.end(engine_.rendered_ns());
    media_stopped_ = false;
    current_can_enter_history_ = false;

    window_->global<AudioOutputView>().set_playback_error(slint::SharedString{});
    ++generation_;
    audio_.stop();
    video_.end_video({});
    window_->global<Player>().set_video_error(slint::SharedString{});
    video_.clear_id();
    video_.clear_preview();
    queue_.clear_history();
    model_.sync_history_model();
    queue_clear();
    cleared_queue_.reset();

    auto &player = window_->global<Player>();
    player.set_is_preview(false);
    player.set_preview_duration(0);
    player.set_current_track(Track{});
    update_now_playing_cover(Track{});
    player.set_title_line(slint::SharedString{});
    player.set_cover(slint::Image());
    player.set_is_playing(false);
    player.set_is_favorite(false);
    player.set_progress(0);
    player.set_error(slint::SharedString{});

    media_.reset();
}

void PlayerController::refresh_favorite()
{
    const Track current = window_->global<Player>().get_current_track();
    if (current.id == 0)
        return;
    const tidal::fav_kind fav = current.is_video ? tidal::fav_kind::video : tidal::fav_kind::track;
    set_track_favorite(current.id, favorites_.is_favorite(fav, std::to_string(current.id)), current.is_video);
}

} // namespace slidal
