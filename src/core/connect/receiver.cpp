#include "receiver.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <simdjson.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

extern "C" {
struct SlidalConnectReceiver;
using SlidalConnectLoad = std::uint8_t (*)(void *, std::uint64_t, std::uint64_t, std::uint64_t,
                                          std::uint8_t, std::uint8_t, const char *, std::size_t);
using SlidalConnectControl = std::uint8_t (*)(void *, std::uint64_t, std::uint8_t, std::uint64_t, std::uint8_t);
using SlidalConnectStatus = std::uint8_t (*)(void *, std::uint64_t, std::uint64_t *, std::uint64_t *,
                                            std::uint8_t *, std::uint8_t *, std::uint8_t *, std::uint8_t *,
                                            std::uint64_t *, std::uint8_t *, std::uint8_t *);
using SlidalConnectMirrorResult = void (*)(void *, std::uint32_t, const char *, const char *, const char *,
                                          const slidal::connect::MirrorEntry *, std::size_t, std::uint8_t,
                                          std::uint8_t, std::uint8_t);
using SlidalConnectMirror = void (*)(void *, std::uint64_t, std::uint32_t, void *, SlidalConnectMirrorResult);
using SlidalConnectQueue = void (*)(void *, std::uint64_t, std::uint64_t, std::uint8_t, const char *, std::size_t);
using SlidalConnectQueueCommand = std::uint8_t (*)(void *, std::uint64_t, std::uint64_t *,
                                                  char *, std::size_t, std::size_t *);
using SlidalConnectQueueSetting = void (*)(void *, std::uint64_t, std::uint8_t, std::uint8_t);
using SlidalConnectStartup = void (*)(void *, std::uint16_t, std::uint8_t, const char *);
struct SlidalConnectCallbacks {
    std::uint32_t version;
    std::size_t size;
    SlidalConnectLoad load;
    SlidalConnectControl control;
    SlidalConnectStatus status;
    SlidalConnectQueue queue;
    SlidalConnectQueueCommand command;
    SlidalConnectQueueSetting setting;
    SlidalConnectMirror mirror;
    void *context;
};
bool slidal_connect_addresses(const char *, std::size_t, void *, void (*)(void *, const char *, std::size_t));
bool slidal_connect_validate(const char *cert, const char *key, const char *addresses,
                             std::uint16_t port, SlidalConnectStartup startup, void *context);
SlidalConnectReceiver *slidal_connect_start(const char *cert, const char *key, const char *name,
                                           const char *addresses, std::uint16_t port, SlidalConnectStartup startup, void *startup_context,
                                           std::uint64_t account_id, const SlidalConnectCallbacks *callbacks);
void slidal_connect_stop(SlidalConnectReceiver *receiver);
}

namespace slidal::connect
{

namespace
{

struct Callback {
    LoadTrackSink load;
    PlaybackControlSink control;
    QueueSink queue;
    QueueSettingSink setting;
    Receiver &receiver;
    std::stop_token receiver_stop;
};

struct LoadResponse {
    std::mutex mutex;
    std::condition_variable_any ready;
    std::optional<LoadResult> result;
};

bool await_command(const Callback &callback, const auto &submit)
{
    if (callback.receiver_stop.stop_requested())
        return false;

    try {
        std::stop_source request;
        const std::stop_callback stop_on_shutdown(callback.receiver_stop,
                                                  [&request] { request.request_stop(); });
        const auto response = std::make_shared<LoadResponse>();
        submit(request.get_token(),
                      [response](LoadResult result) {
                          {
                              const std::lock_guard lock(response->mutex);
                              response->result = result;
                          }
                          response->ready.notify_one();
                      });

        std::unique_lock lock(response->mutex);
        const bool finished = response->ready.wait_for(lock, request.get_token(),
                                                       std::chrono::seconds(8),
                                                       [&] { return response->result.has_value(); });
        if (!finished)
            request.request_stop();
        return finished && response->result == LoadResult::accepted;
    } catch (...) {
        return 0;
    }
}

std::uint8_t load_track(void *context, std::uint64_t session, std::uint64_t track_id,
                        std::uint64_t position_ms, std::uint8_t autoplay, std::uint8_t queue_step,
                        const char *json, std::size_t size) noexcept
{
    const auto &callback = *static_cast<const Callback *>(context);
    if (track_id == 0 || track_id > std::numeric_limits<int>::max())
        return 0;
    return await_command(callback, [&](std::stop_token stop, LoadCompletion complete) {
        simdjson::dom::parser parser;
        simdjson::dom::element metadata;
        LoadTrack command{static_cast<int>(track_id), position_ms, autoplay != 0, stop, session, queue_step != 0};
        if (!parser.parse(json, size).get(metadata))
            command.metadata = tidal::parse_connect_track(metadata);
        callback.load(std::move(command), std::move(complete));
    });
}

std::uint8_t control_playback(void *context, std::uint64_t session, std::uint8_t action,
                              std::uint64_t value, std::uint8_t desktop) noexcept
{
    const auto &callback = *static_cast<const Callback *>(context);
    if (action < static_cast<std::uint8_t>(PlaybackAction::play) ||
        action > static_cast<std::uint8_t>(PlaybackAction::set_repeat))
        return 0;
    return await_command(callback, [&](std::stop_token stop, LoadCompletion complete) {
        callback.control(session, static_cast<PlaybackAction>(action), value, desktop != 0, stop, std::move(complete));
    });
}

std::uint8_t playback_status(void *context, std::uint64_t session, std::uint64_t *position,
                             std::uint64_t *duration, std::uint8_t *state,
                             std::uint8_t *volume, std::uint8_t *muted, std::uint8_t *failure,
                             std::uint64_t *failure_id, std::uint8_t *autoplay, std::uint8_t *desktop) noexcept
{
    const auto &callback = *static_cast<const Callback *>(context);
    PlaybackStatus status;
    if (!callback.receiver.read_status(session, status))
        return 0;
    *position = status.position_ms;
    *duration = status.duration_ms;
    *state = static_cast<std::uint8_t>(status.state);
    *volume = status.volume;
    *muted = status.muted;
    *failure = static_cast<std::uint8_t>(status.failure);
    *failure_id = status.failure_id;
    *autoplay = status.autoplay;
    *desktop = status.desktop;
    return 1;
}

void mirror_snapshot(void *context, std::uint64_t session, std::uint32_t revision,
                     void *result, SlidalConnectMirrorResult receive) noexcept
{
    const auto &callback = *static_cast<const Callback *>(context);
    if (callback.receiver_stop.stop_requested())
        return;
    if (const auto snapshot = callback.receiver.read_mirror(session, revision)) {
        receive(result, snapshot->revision, snapshot->title.c_str(), snapshot->artist.c_str(),
                snapshot->album.c_str(), snapshot->entries ? snapshot->entries->data() : nullptr,
                snapshot->entries ? snapshot->entries->size() : 0, snapshot->can_previous,
                snapshot->shuffled, static_cast<std::uint8_t>(snapshot->repeat));
    }
}

void queue_update(void *context, std::uint64_t session, std::uint64_t revision, std::uint8_t phase,
                  const char *json, std::size_t size) noexcept
{
    const auto &callback = *static_cast<const Callback *>(context);
    if (callback.receiver_stop.stop_requested() || phase > static_cast<std::uint8_t>(QueuePhase::empty))
        return;
    try {
        QueueUpdate update{session, revision, static_cast<QueuePhase>(phase), {}};
        if (update.phase == QueuePhase::page) {
            simdjson::dom::parser parser;
            simdjson::dom::array rows;
            if (parser.parse(json, size).get_array().get(rows))
                return;
            for (const auto row : rows) {
                auto track = tidal::parse_connect_track(row);
                if (track.id > 0 && !track.item_id.empty())
                    update.tracks.push_back(std::move(track));
            }
        }
        callback.queue(std::move(update));
    } catch (...) {
    }
}

std::uint8_t queue_command(void *context, std::uint64_t session, std::uint64_t *revision,
                           char *item_id, std::size_t capacity, std::size_t *length) noexcept
{
    const auto &callback = *static_cast<const Callback *>(context);
    if (callback.receiver_stop.stop_requested())
        return 0;
    try {
        const auto command = callback.receiver.take_queue_command(session);
        if (!command || command->item_id.size() > capacity)
            return 0;
        std::ranges::copy(command->item_id, item_id);
        *length = command->item_id.size();
        *revision = command->revision;
        return static_cast<std::uint8_t>(command->action);
    } catch (...) {
        return 0;
    }
}

void queue_setting(void *context, std::uint64_t session, std::uint8_t setting, std::uint8_t value) noexcept
{
    const auto &callback = *static_cast<const Callback *>(context);
    if (callback.receiver_stop.stop_requested() || setting > static_cast<std::uint8_t>(QueueSetting::repeat))
        return;
    try {
        callback.setting(session, static_cast<QueueSetting>(setting), value);
    } catch (...) {
    }
}

}

AddressList parse_addresses(std::string_view text)
{
    AddressList result;
    result.valid = text.empty() || slidal_connect_addresses(text.data(), text.size(), &result,
        [](void *context, const char *entry, std::size_t length) {
            static_cast<AddressList *>(context)->entries.emplace_back(entry, length);
        });
    return result;
}

std::string default_device_name()
{
#ifdef _WIN32
    wchar_t name[256]{};
    DWORD length = 256;
    if (GetComputerNameExW(ComputerNameDnsHostname, name, &length) && length > 0) {
        const auto utf8 = std::filesystem::path{name}.u8string();
        return {utf8.begin(), utf8.end()};
    }
#else
    char name[256]{};
    if (gethostname(name, sizeof(name) - 1) == 0 && *name)
        return name;
#endif
    return "Slidal";
}

ConnectSettings effective_settings(ConnectSettings settings)
{
    if (!settings.enabled.has_value())
        settings.enabled = !settings.certificate.empty() && !settings.key.empty();
    return settings;
}

namespace
{

void startup_result(void *context, std::uint16_t port, std::uint8_t field, const char *message)
{
    *static_cast<StartupResult *>(context) = {port, field, message};
}

}

StartupResult validate(const ConnectSettings &settings, int current_port)
{
    StartupResult result;
    if (settings.port < 0 || settings.port > 65535)
        return {0, 2, {}, StartupIssue::invalid_port};
    if (settings.name.size() > 63 || settings.name.find_first_of("\r\n") != std::string::npos)
        return {0, 4, {}, StartupIssue::invalid_name};
    const bool enabled = settings.enabled.value_or(false);
    const bool ready = enabled && !settings.certificate.empty() && !settings.key.empty();
    const auto port = static_cast<std::uint16_t>(!ready || settings.port == current_port ? 0 : settings.port);
    if (!slidal_connect_validate(enabled ? settings.certificate.c_str() : "", enabled ? settings.key.c_str() : "",
                                settings.addresses.c_str(),
                                port, startup_result, &result) && result.error.empty())
        result.issue = StartupIssue::validation_failed;
    return result;
}

void Receiver::start(std::uint64_t account_id, ConnectSettings settings, StartupSink startup,
                     LoadTrackSink load, PlaybackControlSink control, QueueSink queue, QueueSettingSink setting)
{
    if (worker_.thread.joinable() && !worker_.finished->load())
        return;

    auto finished = std::make_shared<std::atomic_bool>(false);
    auto retiring = std::exchange(retiring_, {});
    worker_ = Worker{finished, std::jthread([this, settings = std::move(settings), startup = std::move(startup),
                            retiring = std::move(retiring), account_id, load = std::move(load), control = std::move(control),
                            queue = std::move(queue), setting = std::move(setting), finished](std::stop_token stop) mutable {
        retiring.clear();
        if (stop.stop_requested()) {
            finished->store(true);
            return;
        }
        Callback callback{std::move(load), std::move(control), std::move(queue), std::move(setting), *this, stop};
        StartupResult result;
        const auto name = settings.name.empty() ? default_device_name() : settings.name;
        const SlidalConnectCallbacks callbacks{1, sizeof(SlidalConnectCallbacks), load_track, control_playback,
                                               playback_status, queue_update, queue_command, queue_setting,
                                               mirror_snapshot, &callback};
        std::unique_ptr<SlidalConnectReceiver, decltype(&slidal_connect_stop)> receiver(
            slidal_connect_start(settings.certificate.c_str(), settings.key.c_str(), name.c_str(),
                                 settings.addresses.c_str(), static_cast<std::uint16_t>(settings.port),
                                 startup_result, &result, account_id, &callbacks),
            slidal_connect_stop);
        if (!receiver && result.error.empty())
            result.issue = StartupIssue::start_failed;
        if (!stop.stop_requested())
            startup(std::move(result));
        if (receiver) {
            std::mutex mutex;
            std::condition_variable_any wake;
            std::unique_lock lock(mutex);
            wake.wait(lock, stop, [] { return false; });
        }
        receiver.reset();
        finished->store(true);
    })};
}

void Receiver::stop()
{
    publish_status(0, {});
    if (worker_.thread.joinable()) {
        worker_.thread.request_stop();
        retiring_.push_back(std::move(worker_));
    }
}

void Receiver::publish_status(std::uint64_t session, PlaybackStatus status, std::optional<MirrorSnapshot> snapshot)
{
    auto replacement = snapshot ? std::make_shared<const MirrorSnapshot>(std::move(*snapshot)) : nullptr;
    const std::lock_guard lock(status_mutex_);
    if (session_ != session || status_.desktop != status.desktop)
        queue_commands_.clear();
    if (session_ != session || !status.desktop)
        mirror_.reset();
    if (replacement && status.desktop && session != 0)
        mirror_ = std::move(replacement);
    session_ = session;
    status_ = status;
}

std::shared_ptr<const MirrorSnapshot> Receiver::read_mirror(std::uint64_t session, std::uint32_t revision) const
{
    const std::lock_guard lock(status_mutex_);
    if (session != 0 && session_ == session && mirror_ && mirror_->revision != revision)
        return mirror_;
    return {};
}

void Receiver::submit_queue_command(std::uint64_t session, QueueCommand command)
{
    const std::lock_guard lock(status_mutex_);
    if (session == 0 || session_ != session)
        return;
    if (command.action == QueueAction::advanced)
        queue_commands_.push_front(std::move(command));
    else if (queue_commands_.size() < 16)
        queue_commands_.push_back(std::move(command));
}

std::optional<QueueCommand> Receiver::take_queue_command(std::uint64_t session)
{
    const std::lock_guard lock(status_mutex_);
    if (session == 0 || session_ != session || queue_commands_.empty())
        return std::nullopt;
    auto command = std::move(queue_commands_.front());
    queue_commands_.pop_front();
    return command;
}

bool Receiver::read_status(std::uint64_t session, PlaybackStatus &status) const
{
    const std::lock_guard lock(status_mutex_);
    if (session == 0 || session_ != session)
        return false;
    status = status_;
    return true;
}

}
