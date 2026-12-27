#pragma once

#include "app-window.h"

#include "controllers/album_controller.h"
#include "controllers/artist_controller.h"
#include "controllers/artist_credits_controller.h"
#include "controllers/collaboration_controller.h"
#include "controllers/connect_controller.h"
#include "controllers/cover_loader.h"
#include "controllers/activity_controller.h"
#include "controllers/feed_controller.h"
#include "controllers/feed_module_controller.h"
#include "controllers/library_controller.h"
#include "controllers/library_pages_controller.h"
#include "controllers/lyrics_controller.h"
#include "controllers/personal_mixes_loader.h"
#include "controllers/player_controller.h"
#include "controllers/playlist_controller.h"
#include "controllers/radio_controller.h"
#include "controllers/credits_controller.h"
#include "controllers/search_controller.h"
#include "controllers/settings_controller.h"
#include "controllers/update_controller.h"
#include "core/recents_store.h"
#include "core/settings/settings_store.h"
#include "core/single_instance.h"
#include "core/text_collation.h"
#include "core/tidal/client.h"
#include "core/tidal/favorites.h"
#include "core/tidal/token_store.h"

#include <optional>
#include <string>
#include <vector>

namespace slidal
{

class AppWindowController
{
  public:
    AppWindowController(slint::ComponentHandle<AppWindow> window, std::vector<std::string> launch_args,
                        SettingsStore settings);
    ~AppWindowController();

    AppWindowController(const AppWindowController &) = delete;
    AppWindowController &operator=(const AppWindowController &) = delete;

    [[nodiscard]] bool is_primary() const { return instance_guard_.is_primary(); }
    void run();

  private:
    struct NavEntry {
        enum Kind {
            Music,
            Album,
            Artist,
            ArtistTopTracks,
            FeedModule,
            Radio,
            Feed,
            AlbumCredits,
            TrackCredits,
            ArtistCredits,
            Playlist,
            Search,
            LibraryCollection,
            Folder,
            Settings,
            Video,
        };
        Kind kind{Music};
        std::string str_param;
        MusicTab tab{MusicTab::Home};
        LibrarySection section{LibrarySection::Tracks};
        std::string title{};
        int linked_track_id{};
        ModuleLayout module_layout{ModuleLayout::Grid};
        std::string refresh_seed;
    };

    void restore_session();
    void apply_window_chrome();
    void activate_window();
    void restore_window_geometry();
    void save_window_geometry();
    void open_music();
    void sign_in();
    void link_last_fm();
    void open_profile();
    void sign_out();
    void dismiss_search();
    bool open_share_link(std::string_view text);
    void play_video_and_open(std::string id);
    void open_entry(const NavEntry &entry, bool push,
                    std::optional<NavTransition> forced_transition = std::nullopt);
    void go_back();
    void go_forward();
    void update_nav_flags();
    void forget_playlist(const slint::SharedString &id);
    void toggle_favorite(tidal::fav_kind kind, std::string id);
    void load_card_songs(MediaCardRef target, bool shuffled, bool queued, std::string cursor,
                         std::shared_ptr<slint::VectorModel<Song>> songs, std::uint64_t session);
    void notify_favorite_error(const tidal::Error &error);
    void toggle_artist_block(std::string id, slint::SharedString name);

    single_instance::Guard instance_guard_;
    slint::ComponentHandle<AppWindow> window_;
    tidal::TokenStore tokens_;
    SettingsStore settings_store_;
    RecentSearchStore recent_store_;
    tidal::TidalClient client_;
    tidal::FavoritesService favorites_;
    CoverLoader covers_;
    std::shared_ptr<const TextCollator> collator_;
    CollaborationController collaboration_;
    LibraryController library_;
    LibraryPagesController library_pages_;
    PlaylistController playlists_;
    AlbumController albums_;
    ArtistController artists_;
    SearchController search_;
    PlayerController player_;
    ConnectController connect_;
    ActivityController activity_;
    RadioController radio_;
    CreditsController credits_;
    ArtistCreditsController artist_credits_;
    LyricsController lyrics_;
    PersonalMixesLoader mixes_;
    FeedModuleController feed_module_;
    FeedController<HomeView> home_;
    FeedController<ExploreView> explore_;
    FeedController<UploadsView> uploads_;
    SettingsController settings_;
    UpdateController updates_;
    std::vector<NavEntry> history_;
    int history_cursor_{-1};
    std::uint64_t share_link_generation_{};
};

} // namespace slidal
