#include "connect_controller.h"
#include "player/connect_mirror.h"

#include "controllers/player_controller.h"
#include "core/tidal/client.h"
#include "core/tidal/models.h"

#include "player/queue_metadata_loader.h"
#include <string>
#include <utility>

namespace slidal
{
struct ConnectController::State : std::enable_shared_from_this<State> {
    State(tidal::TidalClient &client, PlayerController &player, connect::Receiver &receiver)
        : client(client), player(player), receiver(receiver)
    {
    }

    tidal::TidalClient &client;
    PlayerController &player;
    connect::Receiver &receiver;
    bool signed_in{false};
    bool accepting_load{};
    std::uint64_t request_generation{};
    std::uint64_t active_session{};
    ConnectMirror mirror;
    connect::LoadCompletion pending;
    std::function<void(bool)> session_sink;

    connect::PlaybackStatus receiver_status(playback::PlaybackStatus status) const
    {
        return {status, player.playback_generation(), status.requested, !player.remote() && player.has_current()};
    }

    bool control(connect::PlaybackAction action, std::uint64_t value, bool desktop)
    {
        using connect::PlaybackAction;
        if (desktop == player.remote() || (desktop && !player.has_current()))
            return false;
        switch (action) {
        case PlaybackAction::play:
            if (!desktop && player.stopped())
                return false;
            player.play();
            return true;
        case PlaybackAction::pause:
            player.pause();
            return true;
        case PlaybackAction::stop:
            if (desktop)
                player.pause();
            else
                player.stop();
            return true;
        case PlaybackAction::seek:
            if (player.stopped())
                return false;
            player.seek_playback(value);
            return true;
        case PlaybackAction::set_volume:
            return value <= 100 && player.set_player_volume(static_cast<int>(value));
        case PlaybackAction::set_mute:
            if (value > 1 || !player.volume_available())
                return false;
            player.set_player_muted(value != 0);
            return true;
        case PlaybackAction::retry:
            return player.retry(value);
        default:
            break;
        }
        if (!desktop)
            return false;
        switch (action) {
        case PlaybackAction::next:
            player.skip_forward();
            return true;
        case PlaybackAction::previous:
            player.go_back();
            return true;
        case PlaybackAction::select:
            return mirror.select(player, value);
        case PlaybackAction::set_shuffle:
            if (value > 1)
                return false;
            if (player.queue().shuffled() != (value != 0))
                player.toggle_shuffle();
            return true;
        case PlaybackAction::set_repeat:
            switch (value) {
            case static_cast<std::uint64_t>(connect::QueueRepeat::off):
                player.set_local_repeat_mode(RepeatMode::Off);
                return true;
            case static_cast<std::uint64_t>(connect::QueueRepeat::one):
                player.set_local_repeat_mode(RepeatMode::One);
                return true;
            case static_cast<std::uint64_t>(connect::QueueRepeat::all):
                player.set_local_repeat_mode(RepeatMode::All);
                return true;
            default:
                return false;
            }

        default:
            return false;
        }
    }

    void finish(connect::LoadResult result)
    {
        if (auto completion = std::exchange(pending, {}))
            completion(result);
    }

    void finish_load(const connect::LoadTrack &command, std::uint64_t playback_generation, tidal::Track track)
    {
        using connect::LoadResult;
        if (command.stop.stop_requested() || player.playback_generation() != playback_generation) {
            finish(LoadResult::cancelled);
            return;
        }
        accepting_load = true;
        const bool accepted =
            track.id == command.track_id &&
            player.play_remote_track(track, command.position_ms, command.autoplay, active_session != command.session);
        accepting_load = false;
        if (!accepted) {
            finish(LoadResult::track_lookup_failed);
            return;
        }
        mirror.clear();
        active_session = command.session;
        if (session_sink)
            session_sink(true);
        receiver.publish_status(command.session, receiver_status(player.status()));
        finish(LoadResult::accepted);
    }

    void on_queue_update(connect::QueueUpdate update)
    {
        if (!signed_in || update.session != active_session)
            return;
        if (update.phase == connect::QueuePhase::clear) {
            active_session = 0;
            if (session_sink)
                session_sink(false);
            mirror.clear();
            receiver.publish_status(0, {});
            player.release_remote();
        } else if (auto queue = player.remote_queue())
            queue->update_queue(std::move(update));
    }

    void on_setting(std::uint64_t session, connect::QueueSetting setting, std::uint8_t value)
    {
        if (!signed_in || session != active_session)
            return;

        auto queue = player.remote_queue();
        if (!queue)
            return;
        if (setting == connect::QueueSetting::repeat) {
            if (value <= 3)
                queue->update_repeat(value == 3 ? std::nullopt
                                                : std::optional{static_cast<connect::QueueRepeat>(value)});
        } else if (value <= 2)
            queue->update_shuffle(value == 2 ? std::nullopt : std::optional{value != 0});
    }

    void load(connect::LoadTrack command, connect::LoadCompletion completion)
    {
        using connect::LoadResult;
        if (command.stop.stop_requested()) {
            if (completion)
                completion(LoadResult::cancelled);
            return;
        }
        if (!signed_in || command.track_id <= 0) {
            if (completion)
                completion(signed_in ? LoadResult::invalid_track : LoadResult::unavailable);
            return;
        }
        if (command.queue_step && (!player.remote() || active_session != command.session ||
                                   player.status().state == connect::PlaybackState::idle)) {
            if (completion)
                completion(LoadResult::cancelled);
            return;
        }

        const auto generation = ++request_generation;
        finish(LoadResult::cancelled);
        pending = std::move(completion);
        const auto playback_generation = player.playback_generation();
        if (command.metadata.is_video) {
            finish_load(command, playback_generation, command.metadata);
            return;
        }
        const auto weak = weak_from_this();
        client.get_json<tidal::Track>(
            tidal::routes::track(std::to_string(command.track_id)),
            {{"include", std::string{QueueMetadataLoader::k_track_includes}}}, tidal::parse_track,
            [weak, generation, playback_generation, command](tidal::Track track) {
                const auto state = weak.lock();
                if (!state || state->request_generation != generation)
                    return;
                state->finish_load(command, playback_generation,
                                   QueueMetadataLoader::merge_track(std::move(track), command.metadata));
            },
            [weak, generation, playback_generation, command](tidal::Error) {
                if (const auto state = weak.lock(); state && state->request_generation == generation) {
                    state->finish_load(command, playback_generation, command.metadata);
                }
            });
    }
};

ConnectController::ConnectController(tidal::TidalClient &client, PlayerController &player, Dispatcher dispatch,
                                     SettingsStore &settings)
    : state_(std::make_shared<State>(client, player, receiver_)), dispatch_(std::move(dispatch)), settings_(settings)
{
    player.set_status_sink([this](playback::PlaybackStatus playback) {
        if (!state_->active_session || state_->accepting_load)
            return;
        const auto status = state_->receiver_status(playback);
        if (!status.desktop)
            state_->mirror.clear();
        auto snapshot = status.desktop ? state_->mirror.snapshot(state_->player) : std::nullopt;
        receiver_.publish_status(state_->active_session, status, std::move(snapshot));
    });
    player.set_connect_queue_command_sink([this](connect::QueueCommand command) {
        receiver_.submit_queue_command(state_->active_session, std::move(command));
    });
}

ConnectController::~ConnectController()
{
    state_->player.set_status_sink({});
    state_->player.set_connect_queue_command_sink({});
    settings_sink_ = {};
    state_->session_sink = {};
    stop_receiver();
}

connect::LoadTrackSink ConnectController::load_track_sink()
{
    return [weak = std::weak_ptr{state_}, dispatch = dispatch_](connect::LoadTrack command,
                                                                connect::LoadCompletion completion) {
        dispatch([weak, command, completion = std::move(completion)]() mutable {
            if (const auto state = weak.lock())
                state->load(std::move(command), std::move(completion));
            else if (completion)
                completion(connect::LoadResult::unavailable);
        });
    };
}

void ConnectController::set_account_id(std::uint64_t account_id)
{
    if (account_id_ == account_id)
        return;
    account_id_ = account_id;
    pending_settings_.reset();
    rollback_error_ = {};
    stop_receiver();
    state_->signed_in = account_id != 0;
    start_receiver(settings_.get().connect);
}

void ConnectController::set_settings_sink(SettingsSink sink)
{
    settings_sink_ = std::move(sink);
    if (bound_port_)
        publish_settings(ReceiverStatus::Ready, bound_port_);
    else if (!account_id_)
        start_receiver(settings_.get().connect);
}

void ConnectController::set_session_sink(std::function<void(bool)> sink)
{
    state_->session_sink = std::move(sink);
}

void ConnectController::publish_settings(std::optional<ReceiverStatus> status, int port,
                                         const connect::StartupResult &result)
{
    if (settings_sink_)
        settings_sink_(status, port, result);
}

void ConnectController::apply_settings(ConnectSettings settings)
{
    if (pending_settings_)
        return;
    const auto config = connect::effective_settings(settings);
    if (config.enabled.value_or(false)) {
        if (config == connect::effective_settings(settings_.get().connect) &&
            (bound_port_ != 0 || account_id_ == 0 || config.certificate.empty() || config.key.empty())) {
            publish_settings(std::nullopt);
            return;
        }
        const auto validation = connect::validate(config, bound_port_);
        if (validation.issue != connect::StartupIssue::none || !validation.error.empty()) {
            publish_settings(std::nullopt, bound_port_, validation);
            return;
        }
    }
    stop_receiver();
    pending_settings_ = std::move(settings);
    start_receiver(*pending_settings_);
}

void ConnectController::start_receiver(const ConnectSettings &settings)
{
    const auto config = connect::effective_settings(settings);
    const auto inactive_status = !config.enabled.value_or(false)                    ? ReceiverStatus::Off
                                 : config.certificate.empty() || config.key.empty() ? ReceiverStatus::SetupRequired
                                 : account_id_ == 0 ? std::optional{ReceiverStatus::SignInRequired}
                                                    : std::nullopt;
    if (inactive_status) {
        if (pending_settings_)
            settings_.set_connect(std::move(*std::exchange(pending_settings_, std::nullopt)));
        publish_settings(inactive_status, 0, rollback_error_);
        rollback_error_ = {};
        return;
    }

    const auto generation = ++receiver_generation_;
    publish_settings(ReceiverStatus::Starting);

    const auto weak = std::weak_ptr{state_};
    auto startup = [this, weak, dispatch = dispatch_, generation](connect::StartupResult result) {
        dispatch([this, weak, generation, result = std::move(result)] {
            if (weak.lock() && generation == receiver_generation_)
                on_started(result);
        });
    };
    auto control = [weak, dispatch = dispatch_](std::uint64_t session, connect::PlaybackAction action,
                                                std::uint64_t value, bool desktop, std::stop_token stop,
                                                connect::LoadCompletion complete) {
        dispatch([weak, session, action, value, desktop, stop, complete = std::move(complete)] {
            const auto state = weak.lock();
            bool accepted = state && state->signed_in && !stop.stop_requested() && session != 0 &&
                            session == state->active_session && state->control(action, value, desktop);
            complete(accepted ? connect::LoadResult::accepted : connect::LoadResult::unavailable);
        });
    };
    auto queue = [weak, dispatch = dispatch_](connect::QueueUpdate update) {
        dispatch([weak, update = std::move(update)]() mutable {
            if (auto state = weak.lock())
                state->on_queue_update(std::move(update));
        });
    };
    auto setting = [weak, dispatch = dispatch_](std::uint64_t session, connect::QueueSetting key, std::uint8_t value) {
        dispatch([weak, session, key, value] {
            if (auto state = weak.lock())
                state->on_setting(session, key, value);
        });
    };
    receiver_.start(account_id_, config, std::move(startup), load_track_sink(), std::move(control), std::move(queue),
                    std::move(setting));
}

void ConnectController::on_started(const connect::StartupResult &result)
{
    bound_port_ = result.port;
    if (result.port != 0) {
        if (pending_settings_)
            settings_.set_connect(std::move(*std::exchange(pending_settings_, std::nullopt)));
        publish_settings(ReceiverStatus::Ready, result.port, rollback_error_);
        rollback_error_ = {};
    } else if (pending_settings_) {
        pending_settings_.reset();
        rollback_error_ = result;
        stop_receiver();
        start_receiver(settings_.get().connect);
    } else {
        publish_settings(ReceiverStatus::Failed, 0, result);
        rollback_error_ = {};
    }
}

void ConnectController::stop_receiver()
{
    ++receiver_generation_;
    bound_port_ = 0;
    state_->player.release_remote();
    ++state_->request_generation;
    state_->active_session = 0;
    if (state_->session_sink)
        state_->session_sink(false);
    state_->mirror.clear();
    state_->finish(connect::LoadResult::cancelled);
    receiver_.stop();
}

}
