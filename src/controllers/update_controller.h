#pragma once

#include "app-window.h"
#include "core/updates.h"

#include <slint.h>

#include <functional>
#include <optional>

namespace slidal
{

class SettingsStore;

class UpdateController
{
  public:
    UpdateController(SettingsStore &settings, slint::ComponentHandle<AppWindow> window);

    void check_at_launch();

  private:
    void check_now();
    void fetch(std::function<void(std::optional<updates::Release>)> on_done);
    void publish(const updates::Release &release);
    [[nodiscard]] std::optional<updates::Version> installed_version() const;

    SettingsStore &settings_;
    slint::ComponentHandle<AppWindow> window_;
    bool checking_{false};
};

}
