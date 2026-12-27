#include "update_controller.h"

#include "core/settings/settings_store.h"

#include <chrono>
#include <thread>
#include <utility>

namespace slidal
{

namespace
{

constexpr std::chrono::hours k_reminder_delay{24};

std::int64_t unix_seconds(std::chrono::system_clock::time_point time)
{
    return std::chrono::duration_cast<std::chrono::seconds>(time.time_since_epoch()).count();
}

}

UpdateController::UpdateController(SettingsStore &settings, slint::ComponentHandle<AppWindow> window)
    : settings_(settings), window_(std::move(window))
{
    const auto &view = window_->global<UpdateView>();
    view.set_automatic_checks(settings_.get().automatic_update_checks);
    if (installed_version())
        view.set_installed_version(window_->get_build_version());

    view.on_check_now([this] { check_now(); });
    view.on_automatic_checks_changed([this](bool enabled) {
        settings_.set_automatic_update_checks(enabled);
        window_->global<UpdateView>().set_automatic_checks(enabled);
    });
    view.on_skip_version([this] {
        settings_.set_skipped_update(window_->global<UpdateView>().get_version());
    });
    view.on_remind_later([this] {
        settings_.set_update_reminder_at(unix_seconds(std::chrono::system_clock::now() + k_reminder_delay));
    });
}

void UpdateController::check_at_launch()
{
    const auto installed = installed_version();
    if (!installed || !settings_.get().automatic_update_checks)
        return;

    fetch([this, installed](std::optional<updates::Release> release) {
        if (!release || release->version <= *installed)
            return;
        const auto version = updates::to_string(release->version);
        if (version == settings_.get().skipped_update)
            return;

        publish(*release);
        const auto &notifier = window_->global<Notifier>();
        const bool reminder_due = unix_seconds(std::chrono::system_clock::now()) >= settings_.get().update_reminder_at;
        if (reminder_due && !notifier.get_visible() && !window_->global<UpdateView>().get_dialog_visible())
            notifier.invoke_update_available(slint::SharedString{version});
    });
}

void UpdateController::check_now()
{
    window_->global<Notifier>().invoke_checking_for_updates();
    if (std::exchange(checking_, true))
        return;

    fetch([this](std::optional<updates::Release> release) {
        checking_ = false;
        const auto &notifier = window_->global<Notifier>();
        const auto installed = installed_version();
        if (!release) {
            notifier.invoke_update_check_failed();
        } else if (installed && release->version <= *installed) {
            notifier.invoke_up_to_date();
        } else {
            publish(*release);
            notifier.invoke_dismiss();
            window_->global<UpdateView>().set_dialog_visible(true);
        }
    });
}

void UpdateController::fetch(std::function<void(std::optional<updates::Release>)> on_done)
{
    const auto installed = installed_version();
    const bool include_prereleases = installed && installed->channel != updates::Channel::stable;
    auto weak = slint::ComponentWeakHandle<AppWindow>(window_);
    std::thread([weak, include_prereleases, on_done = std::move(on_done)] {
        auto release = updates::fetch_newest_release(include_prereleases);
        slint::invoke_from_event_loop([weak, on_done, release = std::move(release)] {
            if (weak.lock())
                on_done(release);
        });
    }).detach();
}

void UpdateController::publish(const updates::Release &release)
{
    const auto &view = window_->global<UpdateView>();
    view.set_version(slint::SharedString{updates::to_string(release.version)});
    view.set_release_url(slint::SharedString{release.page_url});
    auto notes = slint::StyledText::from_markdown(release.notes_markdown);
    view.set_release_notes(notes ? std::move(*notes) : slint::StyledText::from_plain_text(release.notes_markdown));
}

std::optional<updates::Version> UpdateController::installed_version() const
{
    if (!window_->get_release_build())
        return std::nullopt;
    return updates::parse_version(window_->get_build_version());
}

}
