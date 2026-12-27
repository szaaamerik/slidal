#include "app-window-controller.h"

#include "controllers/ui_error.h"

#include "controllers/song_rows.h"
#include "controllers/ui_dispatch.h"
#include "core/clipboard.h"
#include "core/last_fm/auth.h"
#include "core/last_fm/config.h"
#include "core/settings/languages.h"
#include "core/tidal/auth.h"
#include "core/tidal/config.h"
#include "core/tidal/json.h"
#include "core/tidal/radio.h"
#include "core/tidal/url_policy.h"
#include "core/webview_runtime.h"

#ifdef __linux__
#include "core/tray_host_linux.h"
#endif

#include <ada.h>
#include "core/tidal/share_link.h"
#include <saucer/smartview.hpp>
#include <saucer/window.hpp>

#include <coco/stray/stray.hpp>

#ifdef _WIN32
#include <windows.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <windowsx.h>
#endif

#include <charconv>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace slidal
{

namespace
{

std::optional<tidal::fav_kind> card_favorite_kind(MediaKind kind)
{
    switch (kind) {
    case MediaKind::Album: return tidal::fav_kind::album;
    case MediaKind::Artist: return tidal::fav_kind::artist;
    case MediaKind::Playlist:
    case MediaKind::Mix: return tidal::fav_kind::playlist;
    case MediaKind::Video: return tidal::fav_kind::video;
    default: return std::nullopt;
    }
}

#ifdef _WIN32
LRESULT CALLBACK window_frame_subclass(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam,
                                       UINT_PTR subclass_id, DWORD_PTR)
{
    // winit clips a maximized frameless window to the work area even while it is fullscreen
    if (message == WM_NCCALCSIZE && wparam && IsZoomed(hwnd) && (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CAPTION) != WS_CAPTION)
        return 0;
    if (message == WM_NCHITTEST && !IsZoomed(hwnd) && !GetCapture()
        && (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_THICKFRAME)) {
        POINT cursor{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        RECT client{};
        if (ScreenToClient(hwnd, &cursor) && GetClientRect(hwnd, &client)) {
            constexpr int corner_size_dip = 16;
            const int corner_size = MulDiv(corner_size_dip, GetDpiForWindow(hwnd), USER_DEFAULT_SCREEN_DPI);
            RECT corner{client.right - corner_size, client.bottom - corner_size, client.right, client.bottom};
            if (PtInRect(&corner, cursor))
                return HTBOTTOMRIGHT;
        }
    }
    if (message == WM_NCDESTROY)
        RemoveWindowSubclass(hwnd, window_frame_subclass, subclass_id);
    return DefSubclassProc(hwnd, message, wparam, lparam);
}
#endif

std::optional<int> parse_track_id(const std::string &id)
{
    int value = 0;
    const auto result = std::from_chars(id.data(), id.data() + id.size(), value);
    if (result.ec != std::errc{} || result.ptr != id.data() + id.size())
        return std::nullopt;
    return value;
}

class LoginService
{
  public:
    static LoginService &instance()
    {
        static LoginService service;
        return service;
    }

    void open(std::string url, std::string_view redirect_url,
              std::string title, std::function<void(std::string, std::string)> done)
    {
        if (!start()) {
            done({}, start_error_);
            return;
        }

        app_->post(
            [this, url = std::move(url), redirect_url = std::string{redirect_url},
             title = std::move(title), done = std::move(done)] {
                if (window_) {
                    done({}, "Another sign-in window is open");
                    return;
                }
                auto window = saucer::window::create(app_);
                if (!window) {
                    done({}, window.error().message());
                    return;
                }
                (*window)->set_title(title);

                auto webview = saucer::smartview::create({.window = *window});
                if (!webview) {
                    done({}, webview.error().message());
                    return;
                }
                auto completed = std::make_shared<bool>(false);
                webview->on<saucer::webview::event::navigate>(
                    [this, redirect_url, done, completed](const saucer::navigation &navigation) -> saucer::policy {
                        std::string target = navigation.url().string();
                        auto redirect = ada::parse<ada::url_aggregator>(redirect_url);
                        auto parsed = ada::parse<ada::url_aggregator>(target);
                        if (!redirect || !parsed || !tidal::same_origin_path(*redirect, *parsed) ||
                            redirect->get_host() != parsed->get_host())
                            return saucer::policy::allow;

                        if (!std::exchange(*completed, true)) {
                            close();
                            done(std::move(target), {});
                        }
                        return saucer::policy::block;
                    });

                (*window)->on<saucer::window::event::closed>(
                    [this, completed, done] {
                        if (!std::exchange(*completed, true)) {
                            close();
                            done({}, {});
                        }
                    });

                window_ = std::move(*window);
                webview_.emplace(std::move(*webview));

                webview_->set_url(url);
                window_->show();
            });
    }

  private:
    LoginService() = default;

    ~LoginService()
    {
        if (!app_)
            return;

        // saucer windows must be torn down on their own loop, which then has to
        // be stopped and joined before this object can die.
        webview_.reset();
        window_.reset();
        app_->quit();

        if (thread_.joinable())
            thread_.join();
    }

    bool start()
    {
        if (app_)
            return true;
        if (start_failed_)
            return false;

        std::promise<bool> ready;
        auto signal = ready.get_future();

        thread_ = std::thread(
            [this, &ready] {
#ifdef __linux__
                constexpr auto login_application_id = "io.github.szaaamerik.slidal.Login";
#else
                constexpr auto login_application_id = "slidal-login";
#endif
                auto app = saucer::application::create({.id = login_application_id,
                                                        .quit_on_last_window_closed = false});
                if (!app) {
                    start_error_ = app.error().message();
                    ready.set_value(false);
                    return;
                }
                app_ = std::addressof(*app);
                ready.set_value(true);
                app_->run([](saucer::application *) -> coco::stray { co_return; });
            });

        if (signal.get() == false) {
            start_failed_ = true;
            thread_.join();
            return false;
        }
        return true;
    }

    void close()
    {
        app_->post(
            [this] {
                webview_.reset();
                window_.reset();
            });
    }

    saucer::application *app_{};
    std::thread thread_;
    std::shared_ptr<saucer::window> window_;
    std::optional<saucer::smartview> webview_;
    bool start_failed_{false};
    std::string start_error_;
};

bool window_position_visible(int x, int y, int width, int height)
{
#ifdef _WIN32
    const RECT rect{x, y, x + width, y + height};
    return MonitorFromRect(&rect, MONITOR_DEFAULTTONULL) != nullptr;
#else
    return true;
#endif
}

} // namespace

void AppWindowController::apply_window_chrome()
{
#ifdef _WIN32
    dispatch_to_ui(
        [this] {
            const HWND hwnd = window_->window().win32_hwnd();
            if (!hwnd)
                return;
            SetWindowSubclass(hwnd, window_frame_subclass, 0, 0);
            const DWM_WINDOW_CORNER_PREFERENCE preference = DWMWCP_ROUND;
            window_->set_rounded_corners(SUCCEEDED(DwmSetWindowAttribute(
                hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &preference, sizeof(preference))));
        });
#endif
}

void AppWindowController::activate_window()
{
    window_->show();
    window_->window().set_minimized(false);
#ifdef _WIN32
    single_instance::raise_native_window(window_->window().win32_hwnd());
#endif
}

void AppWindowController::run()
{
    auto tray = AppTray::create();
    tray->on_open_requested([this] { activate_window(); });
    tray->on_quit_requested([this] {
        if (window_->window().is_visible())
            save_window_geometry();
        slint::quit_event_loop();
    });

    const auto &view = window_->global<SettingsView>();
#ifdef __linux__
    view.set_close_to_tray_available(has_tray_host());
#else
    view.set_close_to_tray_available(true);
#endif
    auto apply_close_to_tray = [this, weak_tray = slint::ComponentWeakHandle(tray)](bool enabled) {
        settings_store_.set_close_to_tray(enabled);
        const auto &view = window_->global<SettingsView>();
        view.set_close_to_tray(enabled);
        if (auto tray = weak_tray.lock()) {
            if (enabled && view.get_close_to_tray_available())
                (*tray)->show();
            else
                (*tray)->hide();
        }
    };
    apply_close_to_tray(settings_store_.get().close_to_tray);
    view.on_close_to_tray_changed(std::move(apply_close_to_tray));

    updates_.check_at_launch();

    window_->show();
    slint::run_event_loop(slint::EventLoopMode::RunUntilQuit);
}

void AppWindowController::restore_window_geometry()
{
    const Settings &settings = settings_store_.get();
    if (!settings.window_geometry_valid())
        return;

    const int x = settings.window_x;
    const int y = settings.window_y;
    const int width = settings.window_width;
    const int height = settings.window_height;

    auto &win = window_->window();
    win.set_size(slint::PhysicalSize({static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height)}));
    if (window_position_visible(x, y, width, height))
        win.set_position(slint::PhysicalPosition({x, y}));
    win.set_maximized(settings.window_maximized);
}

void AppWindowController::save_window_geometry()
{
    const slint::Window &win = window_->window();
    if (win.is_minimized() || win.is_fullscreen())
        return;

    if (win.is_maximized()) {
        settings_store_.set_window_maximized(true);
        return;
    }

    const slint::PhysicalSize size = win.size();
    const slint::PhysicalPosition position = win.position();
    settings_store_.set_window_geometry(position.x, position.y,
                                        static_cast<int>(size.width), static_cast<int>(size.height));
}

AppWindowController::AppWindowController(slint::ComponentHandle<AppWindow> window,
                                         std::vector<std::string> launch_args, SettingsStore settings)
    : instance_guard_(std::move(launch_args),
                      [this](std::vector<std::string> args) {
                          dispatch_to_ui([this, args = std::move(args)] { activate_window(); });
                      }),
      window_(std::move(window)),
      tokens_(),
      settings_store_(std::move(settings)),
      client_(tokens_, dispatch_to_ui, k_languages.front().tidal_locale),
      favorites_(client_),
      covers_(dispatch_to_ui),
      collator_(std::make_shared<TextCollator>("en-US")),
      collaboration_(client_, covers_, window_),
      library_(client_, favorites_, covers_, collaboration_, collator_, window_),
      library_pages_(client_, favorites_, library_, covers_, collator_, window_),
      playlists_(client_, window_, library_, library_pages_, covers_),
      albums_(client_, favorites_, covers_, window_),
      artists_(client_, favorites_, covers_, window_),
      search_(client_, favorites_, covers_, recent_store_, window_),
      player_(client_, favorites_, covers_, dispatch_to_ui, settings_store_, window_),
      connect_(client_, player_, dispatch_to_ui, settings_store_),
      activity_(client_, covers_, window_),
      radio_(client_, favorites_, covers_, window_),
      credits_(client_, window_),
      artist_credits_(client_, favorites_, covers_, window_),
      lyrics_(client_, window_),
      mixes_(client_, covers_),
      feed_module_(client_, favorites_, covers_, window_),
      home_(client_, covers_, window_, "HOME_STATIC", NavPage::Music),
      explore_(client_, covers_, window_, "HOME_FREE", NavPage::Music),
      uploads_(client_, covers_, window_, "HOME_UPLOADS", NavPage::Music),
      settings_(settings_store_, player_, client_, window_),
      updates_(settings_store_, window_)
{
    apply_window_chrome();
    restore_window_geometry();
#ifdef _WIN32
    window_->on_reduce_lyric_motion([] {
        BOOL animations_enabled = TRUE;
        return SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animations_enabled, 0) && !animations_enabled;
    });
#endif
    window_->on_minimize_requested([this] {
        auto &window = window_->window();
#ifdef __linux__
        // Wayland does not report dock restores, so clear Slint's cached minimize state.
        if (window.wayland_surface()) {
            window_->set_suspend_on_minimize(false);
            window.set_minimized(false);
        }
#endif
        window.set_minimized(true);
    });
    window_->window().on_close_requested(
        [this] {
            save_window_geometry();
            bool hide_to_tray = settings_store_.get().close_to_tray;
#ifdef __linux__
            hide_to_tray = hide_to_tray
                && window_->global<SettingsView>().get_close_to_tray_available()
                && has_tray_host();
#endif
            if (!hide_to_tray)
                slint::quit_event_loop();
            return slint::CloseRequestResponse::HideWindow;
        });
    player_.set_position_sink([this](std::int64_t position) { lyrics_.set_position(position); });
    player_.set_track_sink([this](const Track &track) {
        window_->global<AlbumView>().set_linked_track_id(0);
        lyrics_.on_track_changed(track);
    });
    player_.set_video_page_sink(
        [this](const std::string &id) { open_entry({NavEntry::Video, id}, true); });

    tokens_.set_on_keychain_error(
        [this](tidal::KeychainError error) {
            dispatch_to_ui([this, error] {
                const auto &messages = window_->global<UiMessages>();
                const auto message = [&] {
                    switch (error) {
                    case tidal::KeychainError::read_failed:
                        return messages.invoke_keychain_read_failed();
                    case tidal::KeychainError::write_failed:
                        return messages.invoke_keychain_write_failed();
                    case tidal::KeychainError::remove_failed:
                        return messages.invoke_keychain_remove_failed();
                    }
                    return slint::SharedString{};
                }();
                window_->global<Notifier>().invoke_show(message, NotificationSeverity::Error);
            });
        });

    window_->on_open_login([this]() { sign_in(); });
    window_->on_open_profile([this]() { open_profile(); });
    window_->on_logout([this]() { sign_out(); });
    window_->global<LinkClipboard>().on_write([this](const slint::SharedString &url) {
#if WIN32
        return copy_text_to_clipboard(window_->window().win32_hwnd(), url);
#elif defined(__linux__)
        return copy_text_to_clipboard(nullptr, url);
#else
        return false;
#endif
    });
    window_->on_activate_section([this](SidebarSection section) {
        switch (section) {
        case SidebarSection::Music:
            open_entry({NavEntry::Music, {}, window_->global<MusicView>().get_tab()}, true);
            break;
        case SidebarSection::Settings:
            open_entry({NavEntry::Settings}, true);
            break;
        }
    });
    window_->on_music_tab_selected([this](MusicTab tab) {
        open_entry({NavEntry::Music, {}, tab}, true);
    });
    auto &nav = window_->global<Navigation>();
    nav.on_open_album([this](int album_id) {
        open_entry({NavEntry::Album, std::to_string(album_id)}, true);
    });
    nav.on_open_artist([this](int artist_id) {
        open_entry({NavEntry::Artist, std::to_string(artist_id)}, true);
    });
    nav.on_open_feed_module([this](const slint::SharedString &id, const slint::SharedString &title,
                                   ModuleLayout layout, const slint::SharedString &seed) {
        if (!id.empty())
            open_entry({.kind = NavEntry::FeedModule, .str_param = std::string{id},
                        .title = std::string{title}, .module_layout = layout,
                        .refresh_seed = std::string{seed}}, true);
    });
    nav.on_open_artist_top_tracks([this] {
        open_entry({NavEntry::ArtistTopTracks, std::string{window_->global<ArtistView>().get_artist_id()}}, true);
    });
    nav.on_open_track_radio([this](const Song &song) {
        if (const std::string param = radio_.track_radio_param(song); !param.empty())
            open_entry({NavEntry::Radio, param}, true);
    });
    nav.on_open_artist_radio([this](const slint::SharedString &artist_id,
                                    const slint::SharedString &) {
        if (const std::string param = radio_.artist_radio_param(artist_id); !param.empty())
            open_entry({NavEntry::Radio, param}, true);
    });
    nav.on_open_feed([this] { open_entry({NavEntry::Feed}, true); });
    window_->global<ActivityView>().on_mark_all_seen([this] { activity_.mark_all_seen(); });
    nav.on_retry_radio([this] { radio_.retry(); });
    nav.on_open_album_credits([this](const slint::SharedString &id, const slint::SharedString &title) {
        if (!id.empty())
            open_entry({.kind = NavEntry::AlbumCredits, .str_param = std::string{id}, .title = std::string{title}}, true);
    });
    nav.on_open_track_credits([this](int id, const slint::SharedString &title) {
        if (id > 0)
            open_entry({.kind = NavEntry::TrackCredits, .str_param = std::to_string(id), .title = std::string{title}}, true);
    });
    window_->global<CreditsView>().on_retry([this] { credits_.retry(); });
    nav.on_open_artist_credits([this](const slint::SharedString &id, const slint::SharedString &name) {
        if (!id.empty())
            open_entry({.kind = NavEntry::ArtistCredits, .str_param = std::string{id}, .title = std::string{name}}, true);
    });
    auto &artist_credits_view = window_->global<ArtistCreditsView>();
    artist_credits_view.on_select_role([this](int index) { artist_credits_.select_role(index); });
    artist_credits_view.on_retry([this] { artist_credits_.retry(); });
    auto &artist_actions = window_->global<ArtistActions>();
    artist_actions.on_is_blocked([this](const slint::SharedString &id) {
        return favorites_.is_favorite(tidal::fav_kind::blocked_artist, id);
    });
    artist_actions.on_toggle_block([this](const slint::SharedString &id, const slint::SharedString &name) {
        toggle_artist_block(std::string{id}, name);
    });
    nav.on_open_card([this](MediaKind kind, const slint::SharedString &id) {
        switch (kind) {
        case MediaKind::Album:
            open_entry({NavEntry::Album, std::string{id}}, true);
            break;
        case MediaKind::Artist:
            open_entry({NavEntry::Artist, std::string{id}}, true);
            break;
        case MediaKind::Playlist:
            open_entry({NavEntry::Playlist, std::string{id}}, true);
            break;
        case MediaKind::Folder:
            open_entry({NavEntry::Folder, std::string{id}}, true);
            break;
        case MediaKind::Mix:
            open_entry({NavEntry::Radio, "m:" + std::string{id}}, true);
            break;
        case MediaKind::Video:
            play_video_and_open(std::string{id});
            break;
        case MediaKind::Track:
        case MediaKind::None:
            break;
        }
    });
    nav.on_open_search_results(
        [this](const slint::SharedString &query) {
            open_entry({NavEntry::Search, std::string{query}}, true);
        });
    nav.on_open_library([this](LibrarySection section) {
        open_entry({NavEntry::LibraryCollection, {}, MusicTab::Home, section}, true);
    });
    nav.on_open_playlist([this](const slint::SharedString &id) {
        open_entry({NavEntry::Playlist, std::string{id}}, true);
    });
    nav.on_open_playlist_from_sidebar([this](const slint::SharedString &id) {
        open_entry({NavEntry::Playlist, std::string{id}}, true, NavTransition::Refresh);
    });
    nav.on_open_folder_from_sidebar([this](const slint::SharedString &id) {
        open_entry({NavEntry::Folder, std::string{id}}, true, NavTransition::Refresh);
    });
    nav.on_playlist_deleted([this](const slint::SharedString &id) { forget_playlist(id); });
    nav.on_open_video([this] { open_entry({NavEntry::Video, player_.current_video_id()}, true); });
    window_->on_reload_playlist(
        [this] {
            const auto playlist_id = window_->global<PlaylistView>().get_playlist_id();
            if (!playlist_id.empty())
                library_.select(playlist_id);
        });
    window_->on_open_bio_link(
        [this](const slint::SharedString &url) {
            std::string_view link{url};
            constexpr std::string_view scheme = "slidal://";
            if (!link.starts_with(scheme))
                return;
            link.remove_prefix(scheme.size());
            const std::size_t slash = link.find('/');
            if (slash == std::string_view::npos)
                return;
            const std::string_view kind = link.substr(0, slash);
            const std::string_view id = link.substr(slash + 1);
            if (id.empty())
                return;
            if (kind == "artistId")
                open_entry({NavEntry::Artist, std::string{id}}, true);
            else if (kind == "albumId")
                open_entry({NavEntry::Album, std::string{id}}, true);
        });
    window_->on_search_requested([this](const slint::SharedString &query) {
        if (tidal::parse_share_link(query)) {
            search_.clear();
            return;
        }
        search_.request(query);
    });
    window_->on_open_share_link([this](const slint::SharedString &text) { return open_share_link(text); });
    window_->on_search_cleared([this]() {
        ++share_link_generation_;
        search_.clear();
    });
    window_->on_search_history_deleted([this](const slint::SharedString &id,
                                              const slint::SharedString &query) {
        search_.remove_history(id, query);
    });
    window_->on_search_recent_deleted(
        [this](const slint::SharedString &key) { search_.remove_recent(key); });
    window_->on_search_recents_cleared([this]() { search_.clear_recents(); });
    window_->on_search_recents_requested([this]() { search_.show_recents(); });
    window_->on_search_hit([this](MediaKind kind, const slint::SharedString &id) {
        search_.save_hit(id);
        switch (kind) {
        case MediaKind::Album:
            open_entry({NavEntry::Album, std::string{id}}, true);
            break;
        case MediaKind::Artist:
            open_entry({NavEntry::Artist, std::string{id}}, true);
            break;
        case MediaKind::Playlist:
            open_entry({NavEntry::Playlist, std::string{id}}, true);
            break;
        case MediaKind::Mix:
            open_entry({NavEntry::Radio, "m:" + std::string{id}}, true);
            break;
        case MediaKind::Track:
            if (const auto track = search_.hit_track(id)) {
                player_.play_track(*track);
            } else {
                client_.get_json<tidal::Track>(
                    tidal::routes::track(id),
                    tidal::Params{{"include", "albums,albums.coverArt,artists"}},
                    tidal::parse_track,
                    [this](tidal::Track track) { player_.play_track(std::move(track)); },
                    [this](tidal::Error) {
                        window_->global<Notifier>().invoke_show(window_->global<UiMessages>().invoke_could_not_load_track(), NotificationSeverity::Error);
                    });
            }
            break;
        case MediaKind::Video:
            play_video_and_open(std::string{id});
            break;
        case MediaKind::None:
            break;
        }
    });
    window_->on_move_playlist_to_folder(
        [this](const slint::SharedString &playlist_id, const slint::SharedString &folder_id) {
            playlists_.move_to_folder(std::string{playlist_id}, std::string{folder_id});
        });
    window_->on_remove_playlist_from_folder(
        [this](const slint::SharedString &playlist_id, const slint::SharedString &folder_id) {
            playlists_.remove_from_folder(std::string{playlist_id}, std::string{folder_id});
        });
    window_->on_delete_folder(
        [this](const slint::SharedString &folder_id) {
            playlists_.request_delete_folder(std::string{folder_id});
        });
    auto &media_menu = window_->global<MediaMenu>();
#ifdef _WIN32
    const int digitizer = GetSystemMetrics(SM_DIGITIZER);
    media_menu.set_touch_enabled((digitizer & NID_READY) != 0 &&
                                 (digitizer & (NID_INTEGRATED_TOUCH | NID_EXTERNAL_TOUCH)) != 0);
#endif
    media_menu.on_request([this](const MediaCardRef &target, float x, float y) {
        window_->invoke_show_media_menu(target, x, y);
    });
    media_menu.on_is_favorite([this](MediaKind kind, const slint::SharedString &id) {
        const auto favorite_kind = card_favorite_kind(kind);
        return favorite_kind && favorites_.is_favorite(*favorite_kind, id);
    });
    media_menu.on_toggle_favorite([this](MediaKind kind, const slint::SharedString &id) {
        if (const auto favorite_kind = card_favorite_kind(kind); favorite_kind && !id.empty())
            toggle_favorite(*favorite_kind, std::string{id});
    });
    media_menu.on_playback([this](const MediaCardRef &target, bool shuffled, bool queued) {
        load_card_songs(target, shuffled, queued, {},
                        std::make_shared<slint::VectorModel<Song>>(), tokens_.session());
    });
    window_->on_play_playlist_card(
        [this](const slint::SharedString &playlist_id, const slint::SharedString &title,
               bool shuffled) {
            const std::string id{playlist_id};
            library_.with_songs(id,
                                [this, id, title = std::string{title}, shuffled](
                                    std::shared_ptr<slint::Model<Song>> songs) {
                                    const PlayContext context{
                                        PlaybackContext::Playlist, slint::SharedString{id},
                                        slint::SharedString{title}};
                                    player_.play_songs(std::move(songs), shuffled, context);
                                });
        });
    window_->on_queue_playlist_card(
        [this](const slint::SharedString &playlist_id, const slint::SharedString &) {
            library_.with_songs(std::string{playlist_id},
                                [this](std::shared_ptr<slint::Model<Song>> songs) {
                                    window_->global<Player>().invoke_add_songs_to_queue(
                                        std::move(songs));
                                });
        });
    window_->on_edit_playlist_card(
        [this](const slint::SharedString &playlist_id) {
            playlists_.edit_playlist_from_card(std::string{playlist_id});
        });
    window_->on_remove_track_from_playlist(
        [this](int track_id, const slint::SharedString &item_id, bool is_video) {
            playlists_.remove_track(track_id, std::string{item_id}, is_video);
        });
    nav.on_back([this] { dismiss_search(); go_back(); });
    nav.on_forward([this] { dismiss_search(); go_forward(); });
    library_.set_on_collection_page(
        [this](const tidal::LibrarySnapshot &page, bool reset) {
            library_pages_.collection_page(page, reset);
        });
    collaboration_.set_on_membership_changed([this] {
        library_.refresh();
        library_pages_.refresh_current();
    });
    library_.set_on_user_id_loaded([this](std::string_view id) {
        std::uint64_t account_id{};
        const auto end = id.data() + id.size();
        const auto parsed = std::from_chars(id.data(), end, account_id);
        if (parsed.ec == std::errc{} && parsed.ptr == end)
            connect_.set_account_id(account_id);
    });
    auto &library_view = window_->global<Library>();
    library_view.on_toggle_track_favorite([this](int track_id) {
        toggle_favorite(tidal::fav_kind::track, std::to_string(track_id));
    });
    library_view.on_toggle_video_favorite([this](int track_id) {
        toggle_favorite(tidal::fav_kind::video, std::to_string(track_id));
    });
    library_view.on_toggle_album_favorite([this] {
        toggle_favorite(tidal::fav_kind::album,
                        std::string{window_->global<AlbumView>().get_album_id()});
    });
    library_view.on_toggle_artist_follow([this] {
        toggle_favorite(tidal::fav_kind::artist,
                        std::string{window_->global<ArtistView>().get_artist_id()});
    });
    library_view.on_toggle_playlist_favorite([this] {
        toggle_favorite(tidal::fav_kind::playlist,
                        std::string{window_->global<PlaylistView>().get_playlist_id()});
    });
    library_view.on_toggle_radio_favorite([this] {
        toggle_favorite(tidal::fav_kind::playlist,
                        std::string{window_->global<RadioView>().get_mix_id()});
    });
    auto &song_filter = window_->global<SongFilter>();
    song_filter.on_project(filter_songs);
    song_filter.on_source_index(unfiltered_song_index);

    window_->global<PlaylistView>().on_sort_tracks(
        [this](SongSort column, bool ascending) { library_.sort_tracks(column, ascending); });
    window_->global<LibraryTracksView>().on_sort_tracks(
        [this](SongSort column, bool ascending) { library_pages_.sort_tracks(column, ascending); });

    favorites_.set_on_change(
        [this](tidal::fav_kind kind, const std::string &id, bool favorite) {
            switch (kind) {
            case tidal::fav_kind::track: {
                const auto track_id = parse_track_id(id);
                if (!track_id)
                    return;
                albums_.set_track_favorite(*track_id, favorite);
                artists_.set_track_favorite(*track_id, favorite);
                feed_module_.set_track_favorite(*track_id, favorite);
                search_.set_track_favorite(*track_id, favorite);
                library_.set_track_favorite(*track_id, favorite);
                library_pages_.set_track_favorite(*track_id, favorite);
                radio_.set_song_favorite(*track_id, favorite);
                artist_credits_.set_track_favorite(*track_id, favorite);
                player_.set_track_favorite(*track_id, favorite);
                break;
            }
            case tidal::fav_kind::video: {
                const auto track_id = parse_track_id(id);
                if (!track_id)
                    return;
                albums_.set_track_favorite(*track_id, favorite, true);
                library_.set_video_favorite(*track_id, favorite);
                feed_module_.set_track_favorite(*track_id, favorite, true);
                radio_.set_song_favorite(*track_id, favorite, true);
                artist_credits_.set_track_favorite(*track_id, favorite, true);
                player_.set_track_favorite(*track_id, favorite, true);
                break;
            }
            case tidal::fav_kind::album:
                albums_.set_album_favorite(id, favorite);
                break;
            case tidal::fav_kind::artist:
                artists_.set_following(id, favorite);
                break;
            case tidal::fav_kind::playlist:
                library_.set_playlist_favorite(id, favorite);
                if (std::string_view{window_->global<RadioView>().get_mix_id()} == id)
                    window_->global<RadioView>().set_is_favorite(favorite);
                break;
            case tidal::fav_kind::blocked_artist:
                artists_.set_blocked(id, favorite);
                break;
            }
        });
    favorites_.set_on_hydrated(
        [this](tidal::fav_kind kind) {
            switch (kind) {
            case tidal::fav_kind::track:
                artists_.refresh_favorites(kind);
                search_.refresh_favorites();
                [[fallthrough]];
            case tidal::fav_kind::video:
                albums_.refresh_favorites(kind);
                library_.refresh_favorites(kind);
                player_.refresh_favorite();
                radio_.refresh_favorites(kind);
                artist_credits_.refresh_favorites(kind);
                break;
            case tidal::fav_kind::album:
                albums_.refresh_favorites(kind);
                break;
            case tidal::fav_kind::artist:
                artists_.refresh_favorites(kind);
                break;
            case tidal::fav_kind::playlist:
                library_.refresh_favorites(kind);
                radio_.refresh_favorites(kind);
                break;
            case tidal::fav_kind::blocked_artist:
                artists_.refresh_favorites(kind);
                break;
            }
        });
    favorites_.set_on_hydrate_failed(
        [this](const tidal::Error &error) { notify_favorite_error(error); });

    using ViewKind = LibraryPagesController::ViewKind;
    const auto bind_collection_controls = [this](auto &view, ViewKind kind) {
        view.on_filter_changed([this, kind](const slint::SharedString &text) {
            library_pages_.set_filter(kind, std::string{text});
        });
        view.on_sort_requested([this, kind](CollectionSort field) {
            library_pages_.set_sort(kind, field);
        });
    };
    bind_collection_controls(window_->global<LibraryAlbumsView>(), ViewKind::albums);
    bind_collection_controls(window_->global<LibraryProfilesView>(), ViewKind::profiles);
    bind_collection_controls(window_->global<LibraryPlaylistsView>(), ViewKind::playlists);
    bind_collection_controls(window_->global<LibraryMixesView>(), ViewKind::mixes);
    bind_collection_controls(window_->global<LibraryFolderView>(), ViewKind::folder);
    bind_collection_controls(window_->global<LibraryVideosView>(), ViewKind::videos);

    settings_.bind_receiver(connect_);

    window_->global<SettingsView>().on_language_changed([this](int index) {
        if (index == language_index(settings_store_.get().language) || !settings_.set_language(index))
            return;
        home_.clear();
        feed_module_.clear();
        explore_.clear();
        uploads_.clear();
        activity_.clear();
    });
    window_->global<SettingsView>().on_link_last_fm([this] { link_last_fm(); });
    window_->global<SettingsView>().on_unlink_last_fm([this] {
        const auto &view = window_->global<SettingsView>();
        const auto state = view.get_last_fm_state();
        if (state == LastFmLinkState::Linked || state == LastFmLinkState::UnlinkFailed)
            view.set_last_fm_state(player_.disconnect_last_fm() ? LastFmLinkState::Idle
                                                              : LastFmLinkState::UnlinkFailed);
    });

    window_->global<SettingsView>().on_video_quality_changed(
        [this](VideoQuality quality) { settings_.set_video_quality(quality); });

    window_->global<SettingsView>().on_autoplay_changed(
        [this](bool enabled) { settings_.set_autoplay(enabled); });

    window_->global<SettingsView>().on_linear_volume_changed(
        [this](bool enabled) { settings_.set_linear_volume(enabled); });

    window_->global<SettingsView>().on_hardware_acceleration_changed(
        [this](bool enabled) { settings_.set_hardware_acceleration(enabled); });

    window_->global<SettingsView>().on_launch_at_login_changed(
        [this](bool enabled) { settings_.set_launch_at_login(enabled); });

    window_->global<SettingsView>().on_quality_changed(
        [this](StreamingQuality quality) { settings_.set_quality(quality); });

    window_->global<SettingsView>().on_normalization_mode_changed(
        [this](NormalizationMode mode) { settings_.set_normalization_mode(mode); });

    window_->global<SettingsView>().on_normalization_target_changed(
        [this](float target) { settings_.set_normalization_target(target); });

    window_->global<ConfirmDialog>().on_confirmed(
        [this] {
            const auto action = window_->global<ConfirmDialog>().get_action();
            if (action == ConfirmAction::ClearCoverCache)
                settings_.clear_cover_cache();
            else if (action == ConfirmAction::RemoveCollaborator || action == ConfirmAction::LeavePlaylist)
                collaboration_.handle_confirm(action);
            else
                playlists_.handle_confirm();
        });

    window_->global<Theme>().on_theme_changed(
        [this](ThemeKind kind) { settings_.set_theme_kind(kind); });

    window_->on_sidebar_toggle_requested(
        [this] {
            auto &state = window_->global<SidebarState>();
            const bool collapsed = !state.get_user_collapsed();
            settings_store_.set_sidebar_collapsed(collapsed);
            state.set_user_collapsed(collapsed);
        });

    window_->global<SidebarState>().set_user_collapsed(settings_store_.get().sidebar_collapsed);

    settings_.restore_theme();

    restore_session();
}

AppWindowController::~AppWindowController() = default;

void AppWindowController::restore_session()
{
    client_.authenticate(
        [this](tidal::SessionRestore result) {
            const auto &messages = window_->global<UiMessages>();
            const auto &notifier = window_->global<Notifier>();
            window_->set_is_logged_in(result == tidal::SessionRestore::restored);
            switch (result) {
            case tidal::SessionRestore::restored:
                library_.refresh();
                favorites_.hydrate();
                open_music();
                break;
            case tidal::SessionRestore::missing:
                break;
            case tidal::SessionRestore::keychain_failed:
                notifier.invoke_show(messages.invoke_keychain_read_failed(), NotificationSeverity::Error);
                break;
            case tidal::SessionRestore::expired:
                notifier.invoke_show(messages.invoke_session_expired(), NotificationSeverity::Warning);
                break;
            case tidal::SessionRestore::unreachable:
                notifier.invoke_show(messages.invoke_tidal_unreachable(), NotificationSeverity::Error);
                break;
            }
        });
}

void AppWindowController::open_music()
{
    open_entry({NavEntry::Music, {}, MusicTab::Home}, true);
}

void AppWindowController::sign_in()
{
    if (window_->get_login_busy() || window_->get_login_result_visible())
        return;

    if (!webview::runtime_version()) {
        window_->global<Notifier>().invoke_show(window_->global<UiMessages>().invoke_webview_runtime_missing("https://go.microsoft.com/fwlink/?LinkId=2124703"), NotificationSeverity::Error);
        return;
    }

    auto session = std::make_shared<tidal::Session>();
    session->verifier = tidal::generate_code_verifier();
    session->client_unique_key = tidal::generate_uuid();

    auto url = tidal::build_authorize_url(tidal::config::client_id, tidal::config::redirect_uri, tidal::config::scope, session->client_unique_key,
                                          tidal::generate_code_challenge(session->verifier));

    window_->set_is_logged_in(false);
    window_->set_login_busy(true);

    auto weak = slint::ComponentWeakHandle<AppWindow>(window_);
    LoginService::instance().open(std::move(url), tidal::config::redirect_uri,
        std::string{window_->global<UiMessages>().invoke_login().data()},
                                  [this, weak, session](std::string target, std::string error) {
                                      bool authenticated = false;
                                      if (auto code = tidal::extract_code(target)) {
                                          if (auto tokens = tidal::exchange_code(
                                                  *code, session->verifier, session->client_unique_key,
                                                  tidal::config::client_id, tidal::config::redirect_uri, tidal::config::scope)) {
                                              tokens_.store(*tokens);
                                              authenticated = true;
                                          }
                                      }
                                      slint::invoke_from_event_loop(
                                          [this, weak, authenticated, error = std::move(error)] {
                                              if (auto window = weak.lock()) {
                                                  (*window)->set_is_logged_in(authenticated);
                                                  (*window)->set_login_busy(false);
                                                  (*window)->set_login_result_visible(true);
                                                  if (!authenticated && !error.empty())
                                                      (*window)->global<Notifier>().invoke_show(ui_error(
                                                          *window, error, (*window)->global<UiMessages>().invoke_sign_in_failed()), NotificationSeverity::Error);
                                              }
                                              if (authenticated) {
                                                  library_.refresh();
                                                  favorites_.hydrate();
                                                  open_music();
                                              }
                                          });
                                  });
}

void AppWindowController::link_last_fm()
{
    const auto &view = window_->global<SettingsView>();
    const auto current = view.get_last_fm_state();
    if (current == LastFmLinkState::Working || current == LastFmLinkState::Linking ||
        current == LastFmLinkState::Linked || current == LastFmLinkState::UnlinkFailed)
        return;

    const auto state = tidal::generate_code_verifier();
    if (state.empty() || !webview::runtime_version()) {
        view.set_last_fm_state(LastFmLinkState::BrowserFailed);
        return;
    }

    view.set_last_fm_state(LastFmLinkState::Linking);
    auto weak = slint::ComponentWeakHandle<AppWindow>(window_);
    auto publish = [weak](LastFmLinkState result) {
        slint::invoke_from_event_loop([weak, result] {
            if (auto window = weak.lock())
                (*window)->global<SettingsView>().set_last_fm_state(result);
        });
    };
    LoginService::instance().open(last_fm::authorization_url(state), last_fm::config::callback_url,
        std::string{window_->global<UiMessages>().invoke_connect_last_fm().data()},
        [state, publish](std::string target, std::string error) {
            if (target.empty()) {
                publish(error.empty() ? LastFmLinkState::Idle : LastFmLinkState::BrowserFailed);
                return;
            }

            auto token = last_fm::callback_token(target, state);
            if (token.empty()) {
                publish(LastFmLinkState::Failed);
                return;
            }

            std::thread([token = std::move(token), publish] {
                switch (last_fm::link_account(token)) {
                case last_fm::LinkResult::linked:
                    publish(LastFmLinkState::Linked);
                    break;
                case last_fm::LinkResult::expired:
                    publish(LastFmLinkState::Expired);
                    break;
                case last_fm::LinkResult::storage_failed:
                    publish(LastFmLinkState::StorageFailed);
                    break;
                case last_fm::LinkResult::failed:
                    publish(LastFmLinkState::Failed);
                    break;
                }
            }).detach();
        });
}

void AppWindowController::open_profile()
{
    auto parse_artist_id = [](const simdjson::dom::element &root) -> std::optional<std::string> {
        auto data = tidal::json::field(root, "data");
        if (!data)
            return std::nullopt;
        auto relationships = tidal::json::field(*data, "relationships");
        auto artist = relationships ? tidal::json::field(*relationships, "artist") : std::nullopt;
        auto target = artist ? tidal::json::field(*artist, "data") : std::nullopt;
        if (!target)
            return std::string{};
        std::string id = tidal::json::str(*target, "id");
        if (id.empty())
            return std::nullopt;
        return id;
    };

    client_.get_json<std::string>(
        tidal::routes::me_user(), {{"include", "artist"}}, parse_artist_id,
        [this](std::string artist_id) {
            if (artist_id.empty()) {
                window_->global<Notifier>().invoke_show(window_->global<UiMessages>().invoke_this_account_has_no_artist_profile(), NotificationSeverity::Informational);
                return;
            }
            open_entry({NavEntry::Artist, artist_id}, true);
        },
        [this](const tidal::Error &) {
            window_->global<Notifier>().invoke_show(window_->global<UiMessages>().invoke_could_not_open_artist_profile(), NotificationSeverity::Error);
        });
}

void AppWindowController::load_card_songs(MediaCardRef target, bool shuffled, bool queued,
                                          std::string cursor,
                                          std::shared_ptr<slint::VectorModel<Song>> songs,
                                          std::uint64_t session)
{
    const bool artist = target.kind == MediaKind::Artist;
    const auto on_error = [this, session](const tidal::Error &error) {
        if (session == tokens_.session()) {
            const auto fallback = window_->global<UiMessages>().invoke_could_not_load_tracks();
            window_->global<Notifier>().invoke_show(ui_error(window_, error.message, fallback),
                                                     NotificationSeverity::Error);
        }
    };
    auto on_page = [this, target, artist, shuffled, queued, songs, session](tidal::PlaylistItemsPage page) {
        if (session != tokens_.session())
            return;

        if (artist && page.tracks.size() > ArtistController::top_tracks_preview_limit)
            page.tracks.resize(ArtistController::top_tracks_preview_limit);

        for (const auto &track : page.tracks) {
            const auto kind = track.is_video ? tidal::fav_kind::video : tidal::fav_kind::track;
            songs->push_back(to_song(track, favorites_.is_favorite(kind, std::to_string(track.id))));
        }
        if (!artist && !page.next_cursor.empty()) {
            load_card_songs(target, shuffled, queued, std::move(page.next_cursor), songs, session);
            return;
        }
        if (songs->row_count() == 0)
            return;
        if (queued) {
            window_->global<Player>().invoke_add_songs_to_queue(songs);
            return;
        }

        const auto context = artist ? PlaybackContext::Artist
            : target.kind == MediaKind::Album ? PlaybackContext::Album : PlaybackContext::Radio;
        player_.play_songs(songs, shuffled, {context, target.id, target.title});
    };

    if (target.kind == MediaKind::Mix) {
        tidal::fetch_radio_page(client_, std::string{target.id}, std::move(cursor),
                                std::move(on_page), on_error);
        return;
    }

    tidal::Params params;
    if (artist) {
        params.emplace_back("collapseBy", "FINGERPRINT");
        params.emplace_back("include", "tracks,tracks.artists,tracks.albums,tracks.albums.coverArt");
    } else {
        params.emplace_back("include", "items,items.artists,items.albums,items.albums.coverArt");
    }
    if (!cursor.empty())
        params.emplace_back("page[cursor]", std::move(cursor));

    const auto route = artist ? tidal::routes::artist_tracks(target.id)
                              : tidal::routes::album_items(target.id);
    client_.get_json<tidal::PlaylistItemsPage>(route, std::move(params), tidal::parse_playlist_items,
                                            std::move(on_page), on_error);
}

void AppWindowController::toggle_favorite(tidal::fav_kind kind, std::string id)
{
    const auto done = [this, kind, id](std::optional<tidal::Error> error) {
        if (error) {
            notify_favorite_error(*error);
            return;
        }
        if (kind == tidal::fav_kind::track) {
            if (const auto track_id = parse_track_id(id))
                library_pages_.commit_track_favorite(*track_id, favorites_.is_favorite(kind, id));
        } else if (kind == tidal::fav_kind::playlist) {
            library_.refresh();
            library_pages_.refresh_folder();
        } else {
            library_pages_.refresh_favorite_collection(kind);
        }
    };
    favorites_.toggle(kind, std::move(id), done);
}

void AppWindowController::toggle_artist_block(std::string id, slint::SharedString name)
{
    const auto done = [this, id, name](std::optional<tidal::Error> error) {
        auto &messages = window_->global<UiMessages>();
        if (error) {
            window_->global<Notifier>().invoke_show(
                ui_error(window_, error->message, messages.invoke_could_not_update_blocked_artists()),
                NotificationSeverity::Error);
            return;
        }
        const bool blocked = favorites_.is_favorite(tidal::fav_kind::blocked_artist, id);
        window_->global<Notifier>().invoke_show(
            blocked ? messages.invoke_artist_blocked(name) : messages.invoke_artist_unblocked(name),
            NotificationSeverity::Success);
    };
    favorites_.toggle(tidal::fav_kind::blocked_artist, std::move(id), done);
}

void AppWindowController::notify_favorite_error(const tidal::Error &error)
{
    window_->global<Notifier>().invoke_show(ui_error(window_, error.message,
                         window_->global<UiMessages>().invoke_could_not_update_favorites()), NotificationSeverity::Error);
}

void AppWindowController::dismiss_search()
{
    ++share_link_generation_;
    window_->global<SearchView>().set_visible(false);
}

bool AppWindowController::open_share_link(std::string_view text)
{
    const auto link = tidal::parse_share_link(text);
    if (!link)
        return false;

    search_.clear();
    const auto generation = ++share_link_generation_;
    const auto notify_error = [this, generation](tidal::Error) {
        if (generation == share_link_generation_)
            window_->global<Notifier>().invoke_show(window_->global<UiMessages>().invoke_could_not_load_tidal_link(),
                                                     NotificationSeverity::Error);
    };
    const auto open_card = [this, generation, &notify_error](tidal::Route route, tidal::Params params, NavEntry::Kind destination) {
        client_.get_json<tidal::MediaCard>(
            route, std::move(params), tidal::parse_media_card,
            [this, generation, destination](tidal::MediaCard card) {
                if (generation != share_link_generation_)
                    return;
                if (destination == NavEntry::Radio) {
                    card.kind = tidal::MediaCardKind::mix;
                    card.subtitle.clear();
                }
                recent_store_.record_item(card);
                if (destination == NavEntry::Video)
                    play_video_and_open(std::move(card.id));
                else if (destination == NavEntry::Radio)
                    open_entry({destination, "m:" + card.id}, true);
                else
                    open_entry({destination, std::move(card.id)}, true);
            },
            notify_error);
    };
    using Kind = tidal::ShareLink::Kind;
    switch (link->kind) {
    case Kind::Album:
        open_card(tidal::routes::album(link->id), {{"include", "coverArt,artists"}}, NavEntry::Album);
        break;
    case Kind::Artist:
        open_card(tidal::routes::artist(link->id), {{"include", "profileArt"}}, NavEntry::Artist);
        break;
    case Kind::Playlist:
        open_card(tidal::routes::playlist(link->id), {{"include", "coverArt"}}, NavEntry::Playlist);
        break;
    case Kind::PlaylistInvite:
        collaboration_.open_invite(link->id);
        break;
    case Kind::Mix:
        open_card(tidal::routes::playlist(link->id), {{"include", "coverArt"}}, NavEntry::Radio);
        break;
    case Kind::Video:
        open_card(tidal::routes::video(link->id), {{"include", "thumbnailArt"}}, NavEntry::Video);
        break;
    case Kind::Track:
        client_.get_json<tidal::Track>(
            tidal::routes::track(link->id), {{"include", "albums,albums.coverArt,artists"}}, tidal::parse_track,
            [this, generation, notify_error](tidal::Track track) {
                if (generation != share_link_generation_)
                    return;
                if (track.album_id <= 0) {
                    notify_error({});
                    return;
                }
                recent_store_.record_item({.id = std::to_string(track.id), .title = track.title,
                                            .subtitle = track.artists.empty() ? std::string{} : track.artists.front().name,
                                            .cover = std::move(track.cover), .kind = tidal::MediaCardKind::track,
                                            .is_explicit = track.explicit_rating.value_or(false)});
                open_entry({.kind = NavEntry::Album, .str_param = std::to_string(track.album_id),
                            .linked_track_id = track.id}, true);
            },
            notify_error);
        break;
    case Kind::Unsupported:
        window_->global<Notifier>().invoke_show(window_->global<UiMessages>().invoke_unsupported_tidal_link(),
                                                 NotificationSeverity::Informational);
        break;
    }
    return true;
}

void AppWindowController::play_video_and_open(std::string id)
{
    player_.play_video_solo(id);
    open_entry({NavEntry::Video, std::move(id)}, true);
}

void AppWindowController::open_entry(const NavEntry &entry, bool push,
                                     std::optional<NavTransition> forced_transition)
{
    auto &navigation = window_->global<Navigation>();

    auto &lyrics = window_->global<Lyrics>();
    if (lyrics.get_visible() && !window_->global<LyricsMode>().get_docked()) {
        lyrics.set_visible(false);
        lyrics.invoke_toggled();
    }

    dismiss_search();

    if (push) {
        if (entry.kind != NavEntry::Search && history_cursor_ >= 0) {
            const NavEntry &current_entry = history_[static_cast<size_t>(history_cursor_)];
            if (current_entry.kind == entry.kind && current_entry.str_param == entry.str_param && current_entry.tab == entry.tab && current_entry.section == entry.section && current_entry.linked_track_id == entry.linked_track_id)
                return;
        }

        if (forced_transition)
            navigation.set_transition(*forced_transition);
        else {
            switch (entry.kind) {
            case NavEntry::Album:
            case NavEntry::Artist:
            case NavEntry::ArtistTopTracks:
            case NavEntry::FeedModule:
            case NavEntry::Radio:
            case NavEntry::AlbumCredits:
            case NavEntry::TrackCredits:
            case NavEntry::ArtistCredits:
            case NavEntry::Playlist:
            case NavEntry::Folder:
                navigation.set_transition(NavTransition::Drill);
                break;
            default:
                navigation.set_transition(NavTransition::Refresh);
                break;
            }
        }

        if (history_cursor_ + 1 < static_cast<int>(history_.size()))
            history_.erase(history_.begin() + history_cursor_ + 1, history_.end());
        history_.push_back(entry);
        history_cursor_ = static_cast<int>(history_.size()) - 1;
    }

    // Parks every page active-but-hidden; the arm timer dwell lets the renderer
    // store the incoming page's pose from the transition set above. Without it
    // the entered-state animation replays the previous navigation's pose.
    navigation.set_returned_feed_module({});
    navigation.set_armed(false);
    navigation.set_tick(navigation.get_tick() + 1);

    if (entry.kind != NavEntry::AlbumCredits && entry.kind != NavEntry::TrackCredits)
        credits_.close();
    if (entry.kind != NavEntry::ArtistCredits)
        artist_credits_.pause();

    switch (entry.kind) {
    case NavEntry::AlbumCredits:
    case NavEntry::TrackCredits:
        credits_.open(entry.kind == NavEntry::AlbumCredits, entry.str_param, entry.title);
        break;
    case NavEntry::ArtistCredits:
        artist_credits_.open(entry.str_param, entry.title);
        break;
    case NavEntry::Feed:
        navigation.set_page(NavPage::Feed);
        activity_.open();
        break;
    case NavEntry::Music:
        window_->global<MusicView>().set_tab(entry.tab);
        switch (entry.tab) {
        case MusicTab::Home:
            home_.open();
            mixes_.load([this] { home_.set_prefix(mixes_.modules()); });
            break;
        case MusicTab::Explore:
            explore_.open();
            break;
        case MusicTab::Uploads:
            uploads_.open();
            break;
        }
        break;
    case NavEntry::Album:
        albums_.open(entry.str_param);
        window_->global<AlbumView>().set_linked_track_id(entry.linked_track_id);
        break;
    case NavEntry::Artist:
        artists_.open(entry.str_param);
        break;
    case NavEntry::FeedModule:
        feed_module_.open(entry.str_param, entry.title, entry.module_layout, entry.refresh_seed);
        break;
    case NavEntry::ArtistTopTracks:
        artists_.open_top_tracks(entry.str_param);
        break;
    case NavEntry::Radio:
        radio_.open(entry.str_param);
        break;
    case NavEntry::Playlist:
        library_.select(entry.str_param);
        break;
    case NavEntry::Search:
        search_.open_results(entry.str_param);
        break;
    case NavEntry::LibraryCollection:
        library_pages_.open(entry.section);
        break;
    case NavEntry::Folder:
        library_pages_.open_folder(entry.str_param);
        break;
    case NavEntry::Settings:
        settings_.open();
        break;
    case NavEntry::Video:
        player_.show_video_page(entry.str_param);
        break;
    }

    update_nav_flags();
}

void AppWindowController::go_back()
{
    if (history_cursor_ <= 0)
        return;
    const auto &origin = history_[history_cursor_];
    --history_cursor_;
    window_->global<Navigation>().set_transition(NavTransition::SlideBack);
    const auto &destination = history_[history_cursor_];
    open_entry(destination, false);
    if (origin.kind == NavEntry::FeedModule && destination.kind == NavEntry::Music)
        window_->global<Navigation>().set_returned_feed_module(slint::SharedString{origin.str_param});
}

void AppWindowController::go_forward()
{
    if (history_cursor_ + 1 >= static_cast<int>(history_.size()))
        return;
    ++history_cursor_;
    window_->global<Navigation>().set_transition(NavTransition::SlideForward);
    open_entry(history_[history_cursor_], false);
}

void AppWindowController::update_nav_flags()
{
    auto &nav = window_->global<Navigation>();
    nav.set_can_go_back(history_cursor_ > 0);
    nav.set_can_go_forward(history_cursor_ + 1 < static_cast<int>(history_.size()));
}

void AppWindowController::forget_playlist(const slint::SharedString &id)
{
    const auto playlist_id = std::string_view(id);
    std::erase_if(history_, [playlist_id](const NavEntry &entry) {
        return entry.kind == NavEntry::Playlist && std::string_view(entry.str_param) == playlist_id;
    });
    if (!history_.empty() && history_.back().kind == NavEntry::Music)
        history_.pop_back();
    history_cursor_ = static_cast<int>(history_.size()) - 1;
    open_entry({NavEntry::Music, {}, MusicTab::Home}, true);
}

void AppWindowController::sign_out()
{
    ++share_link_generation_;
    connect_.set_account_id(0);
    tokens_.clear();
    favorites_.clear();
    player_.sign_out_reset();
    library_.clear();
    library_pages_.clear();
    radio_.clear();
    credits_.close();
    artist_credits_.clear();
    playlists_.clear();
    collaboration_.clear();
    albums_.clear();
    artists_.clear();
    search_.clear();
    lyrics_.reset();
    mixes_.clear();
    feed_module_.clear();
    home_.set_prefix(nullptr);
    home_.clear();
    explore_.clear();
    uploads_.clear();
    activity_.clear();
    history_.clear();
    history_cursor_ = -1;
    window_->global<Navigation>().set_transition(NavTransition::Refresh);
    window_->global<Navigation>().set_armed(false);
    window_->global<Navigation>().set_tick(window_->global<Navigation>().get_tick() + 1);
    window_->global<Navigation>().set_page(NavPage::Music);
    window_->global<Navigation>().set_can_go_back(false);
    window_->global<Navigation>().set_can_go_forward(false);
    window_->set_is_logged_in(false);
}

} // namespace slidal
