#pragma once

#include "core/connect/playback.h"
#include "core/connect/mirror.h"
#include "core/connect/queue.h"

#include "core/settings/settings_store.h"

#include <atomic>
#include <functional>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace slidal::connect
{

struct AddressList {
    std::vector<std::string> entries;
    bool valid{};
};

[[nodiscard]] AddressList parse_addresses(std::string_view text);

enum class StartupIssue { none, invalid_port, invalid_name, validation_failed, start_failed };

struct StartupResult {
    int port{};
    int field{};
    std::string error;
    StartupIssue issue{StartupIssue::none};
};

using StartupSink = std::function<void(StartupResult)>;

[[nodiscard]] ConnectSettings effective_settings(ConnectSettings settings);
[[nodiscard]] std::string default_device_name();
[[nodiscard]] StartupResult validate(const ConnectSettings &settings, int current_port);

class Receiver
{
  public:
    void start(std::uint64_t account_id, ConnectSettings settings, StartupSink startup,
               LoadTrackSink load, PlaybackControlSink control, QueueSink queue, QueueSettingSink setting);
    void stop();
    void publish_status(std::uint64_t session, PlaybackStatus status,
                        std::optional<MirrorSnapshot> snapshot = std::nullopt);
    [[nodiscard]] bool read_status(std::uint64_t session, PlaybackStatus &status) const;
    std::shared_ptr<const MirrorSnapshot> read_mirror(std::uint64_t session, std::uint32_t revision) const;
    void submit_queue_command(std::uint64_t session, QueueCommand command);
    std::optional<QueueCommand> take_queue_command(std::uint64_t session);

  private:
    struct Worker {
        std::shared_ptr<std::atomic_bool> finished;
        std::jthread thread;
    };

    mutable std::mutex status_mutex_;
    PlaybackStatus status_;
    std::shared_ptr<const MirrorSnapshot> mirror_;
    std::uint64_t session_{};
    std::deque<QueueCommand> queue_commands_;
    Worker worker_;
    std::vector<Worker> retiring_;
};

}
