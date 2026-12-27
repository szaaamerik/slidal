#pragma once

#include "app-window.h"

#include "controllers/collaboration_controller.h"
#include "controllers/cover_loader.h"
#include "controllers/song_rows.h"
#include "core/text_collation.h"
#include "core/tidal/client.h"
#include "core/tidal/favorites.h"
#include "core/tidal/models.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace slidal
{

class LibraryController
{
  public:
    LibraryController(tidal::TidalClient &client, tidal::FavoritesService &favorites,
                      CoverLoader &covers, CollaborationController &collaboration,
                      std::shared_ptr<const TextCollator> collator,
                      slint::ComponentHandle<AppWindow> window);

    void refresh();
    void set_on_user_id_loaded(std::function<void(std::string_view)> listener);
    [[nodiscard]] const tidal::LibrarySnapshot &collection() const { return collection_; }
    void set_on_collection_page(std::function<void(const tidal::LibrarySnapshot &, bool)> listener);
    void clear();
    void select(std::string_view playlist_id);
    slint::Image playlist_cover(const std::string &playlist_id) const;
    void update_playlist(const tidal::Playlist &playlist);
    void remove_song(const std::string &playlist_id, const std::string &item_id);
    void reload_items(const std::string &playlist_id);
    void with_songs(const std::string &playlist_id,
                    std::function<void(std::shared_ptr<slint::Model<Song>>)> on_ready);
    void set_track_favorite(int track_id, bool favorite);
    void set_video_favorite(int track_id, bool favorite);
    void set_playlist_favorite(const std::string &playlist_id, bool favorite);
    void refresh_favorites(tidal::fav_kind kind);
    void sort_tracks(SongSort column, bool ascending);

  private:
    void append_collection(const tidal::LibrarySnapshot &page);
    void cache_items(const std::string &playlist_id, std::vector<Song> songs,
                     std::optional<std::int64_t> modified_at = std::nullopt);
    void apply_playlist(const tidal::Playlist &playlist, std::uint64_t generation);
    void fetch_playlist_detail(std::string playlist_id, std::uint64_t generation, bool has_cached);
    void fetch_user_id();
    void load_items(std::string playlist_id, std::uint64_t generation);
    void publish_playlist_songs();
    void fetch_library_page(std::uint64_t generation, std::string cursor);
    void fetch_page(std::string playlist_id, std::uint64_t generation, std::string cursor,
                    std::shared_ptr<slint::VectorModel<Song>> model,
                    std::shared_ptr<std::vector<Song>> accumulated);
    void fetch_card_songs(const std::string &playlist_id, std::uint64_t generation,
                          std::string cursor, std::shared_ptr<std::vector<Song>> accumulated,
                          std::function<void(std::shared_ptr<slint::Model<Song>>)> on_ready);
    void attach_covers(const std::shared_ptr<slint::VectorModel<Song>> &model, std::size_t first_row,
                       std::uint64_t generation);

    tidal::TidalClient &client_;
    tidal::FavoritesService &favorites_;
    CoverLoader &covers_;
    CollaborationController &collaboration_;
    std::shared_ptr<const TextCollator> collator_;
    slint::ComponentHandle<AppWindow> window_;
    struct CachedItems {
        std::vector<Song> songs;
        std::optional<std::int64_t> modified_at;
        std::uint64_t last_used;
    };

    tidal::LibrarySnapshot collection_;
    std::shared_ptr<slint::VectorModel<PlaylistRef>> playlist_refs_;
    std::shared_ptr<slint::VectorModel<FolderRef>> folder_refs_;
    std::function<void(const tidal::LibrarySnapshot &, bool)> on_collection_page_;
    std::function<void(std::string_view)> on_user_id_loaded_;
    std::unordered_map<std::string, CachedItems> items_cache_;
    std::optional<std::int64_t> current_items_modified_at_;
    std::uint64_t cache_clock_{0};
    std::string user_id_;
    bool user_id_loading_{};
    std::string current_owner_id_;
    std::uint64_t request_generation_{0};
    std::uint64_t card_songs_generation_{0};
    std::uint64_t library_generation_{0};
    std::shared_ptr<SongSortState> playlist_sort_;
    std::shared_ptr<slint::VectorModel<Song>> playlist_songs_;
    std::shared_ptr<slint::SortModel<Song>> playlist_sorted_;
};

} // namespace slidal
