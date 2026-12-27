#include "settings_controller.h"

#include "controllers/connect_controller.h"
#include "controllers/player_controller.h"
#include "controllers/ui_error.h"
#include "core/connect/receiver.h"
#include "core/file_picker.h"
#include "core/autostart.h"
#include "core/last_fm/auth.h"
#include "core/settings/languages.h"
#include "core/tidal/client.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <format>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

namespace slidal
{

namespace
{

slint::SharedString receiver_error(const slint::ComponentHandle<AppWindow> &window,
                                  const connect::StartupResult &result)
{
    const auto &messages = window->global<UiMessages>();
    switch (result.issue) {
    case connect::StartupIssue::invalid_port:
        return messages.invoke_invalid_receiver_port();
    case connect::StartupIssue::invalid_name:
        return messages.invoke_invalid_receiver_name();
    case connect::StartupIssue::validation_failed:
        return messages.invoke_could_not_check_receiver_settings();
    case connect::StartupIssue::start_failed:
        return messages.invoke_could_not_start_receiver();
    case connect::StartupIssue::none:
        break;
    }

    if (result.error.empty())
        return {};
    if (result.field == 1)
        return ui_error(window, result.error, messages.invoke_could_not_use_receiver_certificate());
    if (result.field == 2)
        return ui_error(window, result.error, messages.invoke_could_not_open_receiver_port());
    if (result.field == 3)
        return messages.invoke_invalid_receiver_address();
    return ui_error(window, result.error, messages.invoke_could_not_start_receiver());
}

slint::SharedString receiver_file_error(const UiMessages &messages, FilePickError cause)
{
    switch (cause) {
    case FilePickError::read:
        return messages.invoke_could_not_read_receiver_file();
    case FilePickError::local_file_required:
        return messages.invoke_choose_local_receiver_file();
    case FilePickError::open:
        return messages.invoke_could_not_open_receiver_file_picker();
    }
    return {};
}

tidal::StreamingQuality to_core_quality(StreamingQuality quality)
{
    switch (quality) {
    case StreamingQuality::Low:
        return tidal::StreamingQuality::low;
    case StreamingQuality::High:
        return tidal::StreamingQuality::high;
    case StreamingQuality::Lossless:
        return tidal::StreamingQuality::lossless;
    case StreamingQuality::HiResLossless:
        return tidal::StreamingQuality::hi_res_lossless;
    }
    return tidal::StreamingQuality::hi_res_lossless;
}

StreamingQuality to_ui_quality(tidal::StreamingQuality quality)
{
    switch (quality) {
    case tidal::StreamingQuality::low:
        return StreamingQuality::Low;
    case tidal::StreamingQuality::high:
        return StreamingQuality::High;
    case tidal::StreamingQuality::lossless:
        return StreamingQuality::Lossless;
    case tidal::StreamingQuality::hi_res_lossless:
        return StreamingQuality::HiResLossless;
    }
    return StreamingQuality::HiResLossless;
}

VideoQualityTier to_core_video_quality(VideoQuality quality)
{
    switch (quality) {
    case VideoQuality::Best:
        return VideoQualityTier::best;
    case VideoQuality::Medium:
        return VideoQualityTier::medium;
    case VideoQuality::DataSaver:
        return VideoQualityTier::data_saver;
    }
    return VideoQualityTier::best;
}

VideoQuality to_ui_video_quality(VideoQualityTier quality)
{
    switch (quality) {
    case VideoQualityTier::best:
        return VideoQuality::Best;
    case VideoQualityTier::medium:
        return VideoQuality::Medium;
    case VideoQualityTier::data_saver:
        return VideoQuality::DataSaver;
    }
    return VideoQuality::Best;
}

LoudnessMode to_core_normalization_mode(NormalizationMode mode)
{
    switch (mode) {
    case NormalizationMode::Off:
        return LoudnessMode::off;
    case NormalizationMode::Track:
        return LoudnessMode::track;
    case NormalizationMode::Album:
        return LoudnessMode::album;
    }
    return LoudnessMode::album;
}

NormalizationMode to_ui_normalization_mode(LoudnessMode mode)
{
    switch (mode) {
    case LoudnessMode::off:
        return NormalizationMode::Off;
    case LoudnessMode::track:
        return NormalizationMode::Track;
    case LoudnessMode::album:
        return NormalizationMode::Album;
    }
    return NormalizationMode::Album;
}

ThemeId to_theme_id(ThemeKind kind)
{
    switch (kind) {
    case ThemeKind::PlumDark:
        return ThemeId::plum_dark;
    case ThemeKind::OliveDark:
        return ThemeId::olive_dark;
    case ThemeKind::EspressoDark:
        return ThemeId::espresso_dark;
    case ThemeKind::GraphiteDark:
        return ThemeId::graphite_dark;
    case ThemeKind::CobaltDark:
        return ThemeId::cobalt_dark;
    case ThemeKind::HoneyDark:
        return ThemeId::honey_dark;
    case ThemeKind::LinenLight:
        return ThemeId::linen_light;
    case ThemeKind::LinenDark:
        return ThemeId::linen_dark;
    case ThemeKind::CobaltLight:
        return ThemeId::cobalt_light;
    case ThemeKind::ForestDark:
        return ThemeId::forest_dark;
    }
    return ThemeId::cobalt_dark;
}

ThemeKind to_theme_kind(ThemeId id)
{
    switch (id) {
    case ThemeId::plum_dark:
        return ThemeKind::PlumDark;
    case ThemeId::olive_dark:
        return ThemeKind::OliveDark;
    case ThemeId::espresso_dark:
        return ThemeKind::EspressoDark;
    case ThemeId::graphite_dark:
        return ThemeKind::GraphiteDark;
    case ThemeId::cobalt_dark:
        return ThemeKind::CobaltDark;
    case ThemeId::honey_dark:
        return ThemeKind::HoneyDark;
    case ThemeId::linen_light:
        return ThemeKind::LinenLight;
    case ThemeId::linen_dark:
        return ThemeKind::LinenDark;
    case ThemeId::cobalt_light:
        return ThemeKind::CobaltLight;
    case ThemeId::forest_dark:
        return ThemeKind::ForestDark;
    }
    return ThemeKind::CobaltDark;
}
}

SettingsController::SettingsController(SettingsStore &settings, PlayerController &player,
                                       tidal::TidalClient &client, slint::ComponentHandle<AppWindow> window)
    : settings_(settings), player_(player), client_(client), window_(std::move(window))
{
    const auto &view = window_->global<SettingsView>();
    auto weak = slint::ComponentWeakHandle<AppWindow>(window_);
    std::thread([weak] {
        const auto state = last_fm::playback_session().empty() ? LastFmLinkState::Idle : LastFmLinkState::Linked;
        slint::invoke_from_event_loop([weak, state] {
            if (auto window = weak.lock()) {
                const auto &view = (*window)->global<SettingsView>();
                if (view.get_last_fm_state() == LastFmLinkState::Working)
                    view.set_last_fm_state(state);
            }
        });
    }).detach();

    view.set_show_track_analysis(settings_.get().show_track_analysis);
    view.set_alphanumeric_keys(settings_.get().alphanumeric_keys);
    view.on_show_track_analysis_changed([this](bool enabled) {
        settings_.set_show_track_analysis(enabled);
        window_->global<SettingsView>().set_show_track_analysis(enabled);
    });
    view.on_alphanumeric_keys_changed([this](bool enabled) {
        settings_.set_alphanumeric_keys(enabled);
        window_->global<SettingsView>().set_alphanumeric_keys(enabled);
    });

    std::vector<slint::SharedString> names;
    names.reserve(k_languages.size());
    for (const auto &language : k_languages)
        names.emplace_back(language.name);
    window_->global<SettingsView>().set_language_options(
        std::make_shared<slint::VectorModel<slint::SharedString>>(std::move(names)));

    if (!set_language(language_index(settings_.get().language)))
        set_language(0);
}

void SettingsController::bind_receiver(ConnectController &receiver)
{
    const auto file_name = [](std::string_view path) {
        const auto separator = path.find_last_of("/\\");
        return slint::SharedString{separator == std::string_view::npos ? path : path.substr(separator + 1)};
    };
    const auto &receiver_view = window_->global<SettingsView>();
    const auto receiver_settings = connect::effective_settings(settings_.get().connect);
    receiver_view.set_receiver_default_name(slint::SharedString{connect::default_device_name()});
    receiver_view.set_receiver_enabled(receiver_settings.enabled.value_or(false));
    receiver_view.set_receiver_name(slint::SharedString{receiver_settings.name});
    receiver_view.set_receiver_certificate(slint::SharedString{receiver_settings.certificate});
    receiver_view.set_receiver_key(slint::SharedString{receiver_settings.key});
    receiver_view.set_receiver_certificate_label(file_name(receiver_settings.certificate));
    receiver_view.set_receiver_key_label(file_name(receiver_settings.key));
    receiver_view.set_receiver_fixed_port(receiver_settings.port != 0);
    if (receiver_settings.port != 0)
        receiver_view.set_receiver_port(slint::SharedString{std::to_string(receiver_settings.port)});
    using AddressModel = slint::VectorModel<slint::SharedString>;
    auto addresses = std::make_shared<AddressModel>();
    for (const auto &entry : connect::parse_addresses(receiver_settings.addresses).entries)
        addresses->push_back(slint::SharedString{entry});
    receiver_view.set_receiver_addresses(addresses);
    receiver_view.on_clear_receiver_addresses([addresses] {
        addresses->set_vector({});
    });
    receiver_view.on_valid_receiver_addresses([](slint::SharedString text) {
        return connect::parse_addresses(text).valid;
    });
    receiver_view.on_add_receiver_addresses([this, model = addresses](slint::SharedString text) {
        const auto parsed = connect::parse_addresses(text);
        if (!parsed.valid)
            return false;
        const auto &view = window_->global<SettingsView>();
        const auto before = model->row_count();
        for (const auto &entry : parsed.entries) {
            bool duplicate = false;
            for (std::size_t i = 0; i < model->row_count(); ++i) {
                if (std::string_view{model->row_data(i).value()} == entry) {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate)
                model->push_back(slint::SharedString{entry});
        }
        if (before != model->row_count())
            view.invoke_receiver_settings_changed(true);
        return true;
    });
    receiver_view.on_remove_receiver_address([this, model = addresses](int index) {
        const auto &view = window_->global<SettingsView>();
        if (index >= 0 && static_cast<std::size_t>(index) < model->row_count()) {
            model->erase(index);
            view.invoke_receiver_settings_changed(true);
        }
    });
    receiver.set_settings_sink([this](std::optional<ReceiverStatus> status, int port,
                                      const connect::StartupResult &result) {
        const auto &view = window_->global<SettingsView>();
        if (status) {
            view.set_receiver_status(*status);
            view.set_receiver_bound_port(port);
        }
        view.set_receiver_error_field(result.field);
        view.set_receiver_error(receiver_error(window_, result));
    });
    receiver.set_session_sink([this](bool active) {
        window_->global<SettingsView>().set_receiver_active(active);
    });
    receiver_view.on_pick_receiver_file([this, file_name](bool certificate) {
        const auto &messages = window_->global<UiMessages>();
        const auto title = certificate ? messages.invoke_choose_receiver_certificate()
                                       : messages.invoke_choose_receiver_private_key();
#ifdef _WIN32
        const auto result = pick_receiver_file(window_->window().win32_hwnd(), title.data());
#else
        const auto result = pick_receiver_file(nullptr, title.data());
#endif
        const auto &view = window_->global<SettingsView>();
        if (result.status == file_pick_status::picked) {
            if (certificate) {
                view.set_receiver_certificate(slint::SharedString{result.path});
                view.set_receiver_certificate_label(file_name(result.path));
            } else {
                view.set_receiver_key(slint::SharedString{result.path});
                view.set_receiver_key_label(file_name(result.path));
            }
            view.invoke_receiver_settings_changed(false);
        } else if (result.status == file_pick_status::failed) {
            view.set_receiver_error_field(1);
            view.set_receiver_error(receiver_file_error(messages, result.cause));
        }
    });
    const auto save_receiver = [this, &receiver] {
        const auto &view = window_->global<SettingsView>();
        if (view.get_receiver_status() == ReceiverStatus::Starting)
            return;

        receiver_save_timer_.stop();
        if (!view.get_receiver_enabled()) {
            auto settings = settings_.get().connect;
            settings.enabled = false;
            receiver.apply_settings(std::move(settings));
            return;
        }

        ConnectSettings settings;
        settings.enabled = true;
        settings.name = std::string{std::string_view{view.get_receiver_name()}};
        settings.certificate = std::string{std::string_view{view.get_receiver_certificate()}};
        settings.key = std::string{std::string_view{view.get_receiver_key()}};
        const auto addresses = view.get_receiver_addresses();
        for (std::size_t i = 0; i < addresses->row_count(); ++i) {
            if (i > 0)
                settings.addresses += '\n';
            settings.addresses += std::string_view{addresses->row_data(i).value()};
        }
        if (view.get_receiver_fixed_port()) {
            const auto port_text = view.get_receiver_port();
            const std::string_view text = port_text;
            const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), settings.port);
            if (error != std::errc{} || end != text.data() + text.size() || settings.port <= 0 || settings.port > 65535) {
                view.set_receiver_error_field(2);
                view.set_receiver_error(window_->global<UiMessages>().invoke_invalid_receiver_port());
                return;
            }
        }
        receiver.apply_settings(std::move(settings));
    };
    receiver_view.on_receiver_settings_changed([this, save_receiver](bool debounce) {
        if (debounce || window_->global<SettingsView>().get_receiver_status() == ReceiverStatus::Starting)
            receiver_save_timer_.start(slint::TimerMode::Repeated, std::chrono::milliseconds(600), save_receiver);
        else
            save_receiver();
    });
}

void SettingsController::open()
{
    window_->global<Navigation>().set_page(NavPage::Settings);
    publish();
}

void SettingsController::set_quality(StreamingQuality quality)
{
    settings_.set_streaming_quality(to_core_quality(quality));
    publish();
    player_.apply_quality_change();
}

void SettingsController::set_video_quality(VideoQuality quality)
{
    settings_.set_video_quality(to_core_video_quality(quality));
    publish();
}

void SettingsController::set_theme_kind(ThemeKind kind)
{
    settings_.set_theme_kind(to_theme_id(kind));
}

void SettingsController::set_autoplay(bool enabled)
{
    settings_.set_autoplay(enabled);
    publish();
}

void SettingsController::set_linear_volume(bool enabled)
{
    player_.set_volume_curve(enabled ? audio::VolumeCurve::linear : audio::VolumeCurve::perceptual);
    publish();
}

void SettingsController::set_hardware_acceleration(bool enabled)
{
    settings_.set_hardware_acceleration(enabled);
    window_->global<SettingsView>().set_hardware_acceleration(settings_.get().hardware_acceleration);
}

void SettingsController::set_launch_at_login(bool enabled)
{
#ifdef __linux__
    auto &view = window_->global<SettingsView>();
    if (view.get_launch_at_login_pending())
        return;
    view.set_launch_at_login_pending(true);
    auto weak = slint::ComponentWeakHandle<AppWindow>(window_);
    std::thread([weak, enabled] {
        autostart::set_enabled(enabled);
        const bool registered = autostart::enabled();
        slint::invoke_from_event_loop([weak, registered, enabled] {
            if (auto window = weak.lock()) {
                auto &settings_view = (*window)->global<SettingsView>();
                settings_view.set_launch_at_login(registered);
                settings_view.set_launch_at_login_failed(registered != enabled);
                settings_view.set_launch_at_login_pending(false);
            }
        });
    }).detach();
#else
    autostart::set_enabled(enabled);
    publish();
#endif
}

void SettingsController::set_normalization_mode(NormalizationMode mode)
{
    settings_.set_normalization_mode(to_core_normalization_mode(mode));
    publish();
    player_.apply_normalization_change(settings_.get().normalization_target);
}

void SettingsController::set_normalization_target(float target)
{
    settings_.set_normalization_target(std::clamp(target, -24.0f, -10.0f));
    player_.apply_normalization_change(settings_.get().normalization_target);
}

bool SettingsController::set_language(int index)
{
    auto &view = window_->global<SettingsView>();
    if (index >= 0 && index < static_cast<int>(k_languages.size())) {
        const auto &language = k_languages[index];
        if (slint::select_bundled_translation(language.id)) {
            settings_.set_language(language.id);
            client_.set_locale(language.tidal_locale);
            view.set_language_index(index);
            return true;
        }
    }
    view.set_language_index(language_index(settings_.get().language));
    return false;
}

void SettingsController::restore_theme()
{
    window_->global<Theme>().set_kind(to_theme_kind(settings_.get().theme_kind));
}

void SettingsController::clear_cover_cache()
{
    const CoverCacheSummary summary = slidal::clear_cover_cache();
    const double megabytes = static_cast<double>(summary.bytes) / (1024.0 * 1024.0);
    window_->global<Notifier>().invoke_cover_cache_cleared(
        static_cast<int>(summary.files), slint::SharedString{std::format("{:.1f}", megabytes)});
}

void SettingsController::publish()
{
    window_->global<SettingsView>().set_quality(
        to_ui_quality(settings_.get().streaming_quality));
    window_->global<SettingsView>().set_video_quality(
        to_ui_video_quality(settings_.get().video_quality));
    window_->global<SettingsView>().set_normalization_mode(
        to_ui_normalization_mode(settings_.get().normalization_mode));
    window_->global<SettingsView>().set_normalization_target(
        settings_.get().normalization_target);
    window_->global<SettingsView>().set_autoplay(settings_.get().autoplay);
    window_->global<SettingsView>().set_linear_volume(
        settings_.get().volume_curve == audio::VolumeCurve::linear);
    window_->global<SettingsView>().set_hardware_acceleration(settings_.get().hardware_acceleration);
    window_->global<SettingsView>().set_launch_at_login(autostart::enabled());
}

} // namespace slidal
