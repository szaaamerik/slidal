#pragma once

#include "app-window.h"
#include "core/connect/load_track.h"
#include "core/connect/receiver.h"
#include "core/dispatch.h"

#include <cstdint>
#include <memory>
#include <optional>

namespace slidal
{

namespace tidal
{
class TidalClient;
}

class PlayerController;

class ConnectController
{
  public:
    ConnectController(tidal::TidalClient &client, PlayerController &player, Dispatcher dispatch,
                      SettingsStore &settings);
    ~ConnectController();

    [[nodiscard]] connect::LoadTrackSink load_track_sink();
    void set_account_id(std::uint64_t account_id);
    void apply_settings(ConnectSettings settings);
    using SettingsSink =
        std::function<void(std::optional<ReceiverStatus> status, int port, const connect::StartupResult &result)>;
    void set_settings_sink(SettingsSink sink);

    void set_session_sink(std::function<void(bool)> sink);

  private:
    void start_receiver(const ConnectSettings &settings);
    void on_started(const connect::StartupResult &result);
    void stop_receiver();
    void publish_settings(std::optional<ReceiverStatus> status, int port = 0,
                          const connect::StartupResult &result = {});

    struct State;
    connect::Receiver receiver_;
    std::shared_ptr<State> state_;
    Dispatcher dispatch_;
    SettingsStore &settings_;
    SettingsSink settings_sink_;
    std::uint64_t account_id_{};
    std::uint64_t receiver_generation_{};
    int bound_port_{};
    std::optional<ConnectSettings> pending_settings_;
    connect::StartupResult rollback_error_;
};

}
