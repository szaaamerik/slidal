#pragma once

#include "app-window.h"

#include "core/tidal/client.h"
#include "core/tidal/models.h"

#include <cstdint>
#include <functional>
#include <set>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace slidal
{

class CoverLoader;
class LibraryController;
class LibraryPagesController;

class PlaylistController
{
  public:
    PlaylistController(tidal::TidalClient &client, slint::ComponentHandle<AppWindow> window,
                       LibraryController &library, LibraryPagesController &library_pages,
                       CoverLoader &covers);

    void move_to_folder(std::string playlist_id, std::string folder_id);
    void remove_from_folder(std::string playlist_id, std::string folder_id);
    void request_delete_folder(std::string folder_id);
    void clear();
    void open_playlist_picker(int track_id, std::string title, bool is_video);
    void open_copy_playlist_picker(std::string source_id, std::string title);
    void choose_playlist(std::string playlist_id);
    void edit_playlist_from_card(std::string playlist_id);
    void remove_track(int track_id, std::string item_id, bool is_video);
    void handle_confirm();

  private:
    using ItemRefs = std::vector<std::pair<std::string, bool>>;

    void open_radio_copy_picker();
    void cancel_confirm();
    void fetch_picker_page(std::uint64_t generation, std::string cursor);
    void add_track_to_playlist(std::string playlist_id, int track_id, bool allow_duplicates,
                               bool is_video);
    void confirm_duplicate_add();
    void confirm_editor();
    void confirm_folder_editor();
    void confirm_delete();
    void choose_cover();
    void seed_edit_cover();
    void create_playlist(std::string name, std::string description, std::string folder_id,
                         bool is_public, std::string cover_path);
    void edit_playlist(std::string playlist_id, bool was_public, std::string name,
                       std::string description, bool is_public, std::string cover_path);
    void begin_picker_session(std::shared_ptr<ItemRefs> radio_refs = {});
    void copy_playlist(std::string source_id, std::string target_id);
    void prepare_playlist_copy(std::string target_id, std::uint64_t generation,
                               std::shared_ptr<ItemRefs> refs);
    void plan_playlist_copy(const std::string &target_id,
                            std::shared_ptr<ItemRefs> refs,
                            const std::shared_ptr<ItemRefs> &target_refs);
    void finish_playlist_copy(bool skip_duplicates);
    void fetch_playlist_refs(const std::string &playlist_id, std::uint64_t generation,
                             std::string cursor,
                             std::shared_ptr<ItemRefs> refs,
                             std::function<void()> on_done);
    void post_playlist_copy_batch(const std::string &target_id,
                                  std::shared_ptr<ItemRefs> refs,
                                  bool skip_duplicates, std::size_t begin);
    void upload_cover(const std::string &playlist_id, const std::string &path,
                      std::function<void()> on_done,
                      std::function<void(tidal::Error)> on_error);
    void wait_for_artwork(const std::string &playlist_id, const std::string &artwork_id,
                          int attempts, std::function<void()> on_done,
                          std::function<void(tidal::Error)> on_error);
    void attach_cover(const std::string &playlist_id, const std::string &artwork_id,
                      std::function<void()> on_done,
                      std::function<void(tidal::Error)> on_error);
    void finish_create(std::string playlist_id, std::string folder_id);
    void create_folder(std::string name);
    void rename_folder(std::string folder_id, std::string name);
    void confirm_folder_delete();
    void fetch_folder_items(const std::string &folder_id, std::uint64_t generation,
                            std::string cursor,
                            std::shared_ptr<tidal::LibrarySnapshot> accumulated);
    void delete_folder_now(const std::string &folder_id,
                           std::shared_ptr<tidal::LibrarySnapshot> contents);
    void add_to_folder(std::string playlist_id, std::string folder_id, std::function<void()> on_done);
    void with_collection_id(std::function<void(std::string)> on_ready,
                            std::function<void(tidal::Error)> on_error);
    void refresh_views();
    void fail_editor(slint::SharedString fallback, const tidal::Error &error);
    void fail_folder_editor(slint::SharedString fallback, const tidal::Error &error);
    void notify_failure(const tidal::Error &error, slint::SharedString fallback);

    tidal::TidalClient &client_;
    slint::ComponentHandle<AppWindow> window_;
    LibraryController &library_;
    LibraryPagesController &library_pages_;
    CoverLoader &covers_;
    std::string collection_id_;
    std::uint64_t picker_generation_{0};
    std::uint64_t folder_op_generation_{0};
    std::shared_ptr<slint::VectorModel<PlaylistRef>> picker_model_;
    std::shared_ptr<ItemRefs> picker_radio_refs_;
    std::string duplicate_playlist_id_;
    int duplicate_track_id_{0};
    bool duplicate_is_video_{false};
    std::string pending_copy_target_id_;
    std::shared_ptr<ItemRefs> pending_copy_refs_;
    std::jthread cover_io_;
};

} // namespace slidal
