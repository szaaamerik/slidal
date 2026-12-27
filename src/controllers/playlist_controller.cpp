#include "playlist_controller.h"

#include "controllers/ui_error.h"

#include "controllers/cover_loader.h"
#include "controllers/library_controller.h"
#include "controllers/library_pages_controller.h"
#include "controllers/song_rows.h"
#include "controllers/ui_dispatch.h"
#include "core/file_picker.h"
#include "core/hash.h"
#include "core/tidal/json.h"
#include "core/tidal/routes.h"

#include <simdjson.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

namespace slidal
{

namespace
{

constexpr int k_picker_cover_size = 80;

constexpr std::uintmax_t k_max_cover_bytes = 20000000;

struct CoverFile {
    std::string bytes;
    std::string md5;
};

std::string lowercase_extension(const std::string &path)
{
    std::string lower = path;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return lower;
}

std::string cover_content_type(const std::string &path)
{
    return lowercase_extension(path).ends_with(".png") ? "image/png" : "image/jpeg";
}

std::optional<CoverFile> read_cover_file(const std::string &path, std::string &error)
{
    std::error_code code;
    const std::filesystem::path file_path = std::filesystem::u8path(path);
    const std::uintmax_t size = std::filesystem::file_size(file_path, code);
    if (code || size == 0) {
        error = "Could not read the selected image.";
        return std::nullopt;
    }
    if (size > k_max_cover_bytes) {
        error = "Image must be 20 MB or smaller.";
        return std::nullopt;
    }

    std::ifstream stream(file_path, std::ios::binary);
    if (!stream) {
        error = "Could not read the selected image.";
        return std::nullopt;
    }
    std::string bytes{std::istreambuf_iterator<char>{stream}, std::istreambuf_iterator<char>{}};
    if (bytes.empty() || bytes.size() > k_max_cover_bytes) {
        error = "Could not read the selected image.";
        return std::nullopt;
    }

    auto md5 = md5_hex(bytes);
    if (!md5) {
        error = "Could not prepare the image.";
        return std::nullopt;
    }
    return CoverFile{std::move(bytes), std::move(*md5)};
}

std::optional<std::string> parse_created_id(simdjson::dom::element root)
{
    simdjson::dom::element data;
    const char *id = nullptr;
    if (root["data"].get(data) != simdjson::SUCCESS || data["id"].get_c_str().get(id) != simdjson::SUCCESS)
        return std::nullopt;
    return std::string{id};
}

std::optional<bool> parse_ok(simdjson::dom::element)
{
    return true;
}

bool is_editable_by(const tidal::Playlist &playlist, std::string_view user_id)
{
    if (user_id.empty() || playlist.owner_id == user_id)
        return true;
    const bool may_be_listed_later = !playlist.collaborators_cursor.empty();
    return may_be_listed_later ||
           std::ranges::contains(playlist.collaborators, user_id, &tidal::PlaylistCollaborator::id);
}

std::string playlist_ref_body(const std::string &playlist_id)
{
    return tidal::json::emit([&](tidal::json::Writer &w) {
        w.arr("data", [&](tidal::json::Writer &data) {
            data.obj_item([&](tidal::json::Writer &ref) {
                ref.kv("type", "playlists");
                ref.kv("id", playlist_id);
            });
        });
    });
}

} // namespace

PlaylistController::PlaylistController(tidal::TidalClient &client,
                                       slint::ComponentHandle<AppWindow> window,
                                       LibraryController &library,
                                       LibraryPagesController &library_pages,
                                       CoverLoader &covers)
    : client_(client), window_(std::move(window)), library_(library), library_pages_(library_pages),
      covers_(covers)
{
    window_->global<PlaylistEditor>().on_confirmed([this] { confirm_editor(); });
    window_->global<PlaylistEditor>().on_choose_cover([this] { choose_cover(); });
    window_->global<PlaylistEditor>().on_edit_opened([this] { seed_edit_cover(); });
    window_->global<FolderEditor>().on_confirmed([this] { confirm_folder_editor(); });
    window_->global<PlaylistPicker>().on_open_requested(
        [this](int track_id, const slint::SharedString &title, bool is_video) { open_playlist_picker(track_id, std::string{title}, is_video); });
    window_->global<PlaylistPicker>().on_copy_opened(
        [this](const slint::SharedString &source_id, const slint::SharedString &title) { open_copy_playlist_picker(std::string{source_id}, std::string{title}); });
    window_->global<PlaylistPicker>().on_radio_copy_opened([this] { open_radio_copy_picker(); });
    auto &confirm = window_->global<ConfirmDialog>();
    confirm.on_skip_confirmed([this] {
        if (window_->global<ConfirmDialog>().get_action() == ConfirmAction::CopyAddAll)
            finish_playlist_copy(true);
    });
    confirm.on_canceled([this] { cancel_confirm(); });
    window_->global<PlaylistPicker>().on_choose(
        [this](const slint::SharedString &playlist_id) { choose_playlist(std::string{playlist_id}); });
}

void PlaylistController::clear()
{
    ++picker_generation_;
    auto &editor = window_->global<PlaylistEditor>();
    picker_model_.reset();
    picker_radio_refs_.reset();
    cancel_confirm();
    window_->global<ConfirmDialog>().set_visible(false);

    auto &picker = window_->global<PlaylistPicker>();
    picker.set_visible(false);
    picker.set_loading(false);
    picker.set_error(slint::SharedString{});

    auto &folder_editor = window_->global<FolderEditor>();
    folder_editor.set_visible(false);
    folder_editor.set_busy(false);
    folder_editor.set_is_rename(false);
    folder_editor.set_folder_id(slint::SharedString{});
    folder_editor.set_name(slint::SharedString{});
    folder_editor.set_error(slint::SharedString{});
}

void PlaylistController::confirm_editor()
{
    auto &editor = window_->global<PlaylistEditor>();
    if (editor.get_busy() || editor.get_name().empty())
        return;

    const std::string cover_path{editor.get_cover_path()};
    if (editor.get_is_edit()) {
        edit_playlist(std::string{editor.get_target_id()}, editor.get_was_public(),
                      std::string{editor.get_name()}, std::string{editor.get_description()},
                      editor.get_is_public(), cover_path);
        return;
    }
    create_playlist(std::string{editor.get_name()}, std::string{editor.get_description()},
                    std::string{editor.get_folder_id()}, editor.get_is_public(), cover_path);
}

void PlaylistController::confirm_folder_editor()
{
    auto &editor = window_->global<FolderEditor>();
    if (editor.get_busy() || editor.get_name().empty())
        return;
    if (editor.get_is_rename())
        rename_folder(std::string{editor.get_folder_id()}, std::string{editor.get_name()});
    else
        create_folder(std::string{editor.get_name()});
}

namespace
{

void apply_cover_pick(const slint::ComponentHandle<AppWindow> &window,
                      const FilePickResult &picked)
{
    const auto &editor = window->global<PlaylistEditor>();
    const auto &messages = window->global<UiMessages>();
    if (picked.status == file_pick_status::cancelled)
        return;
    if (picked.status == file_pick_status::failed) {
        editor.set_error(ui_error(window, picked.error, messages.invoke_could_not_open_image_picker()));
        return;
    }

    std::error_code code;
    const std::filesystem::path file_path = std::filesystem::u8path(picked.path);
    const std::uintmax_t size = std::filesystem::file_size(file_path, code);
    if (code || size == 0) {
        editor.set_error(messages.invoke_could_not_read_the_selected_image());
        return;
    }
    if (size > k_max_cover_bytes) {
        editor.set_error(messages.invoke_image_must_be_20_mb_or_smaller());
        return;
    }

    slint::Image preview = slint::Image::load_from_path(slint::SharedString{picked.path});
    if (preview.size().width == 0) {
        editor.set_error(messages.invoke_could_not_load_the_selected_image());
        return;
    }

    editor.set_cover(preview);
    editor.set_cover_path(slint::SharedString{picked.path});
    editor.set_error(slint::SharedString{});
}

} // namespace

void PlaylistController::choose_cover()
{
    auto &editor = window_->global<PlaylistEditor>();
    if (editor.get_busy() || !editor.get_visible())
        return;

#ifdef _WIN32
    apply_cover_pick(window_, pick_image_file(window_->window().win32_hwnd()));
#elif defined(__linux__)
    apply_cover_pick(window_, pick_image_file(nullptr));
#endif
}

void PlaylistController::seed_edit_cover()
{
    auto &editor = window_->global<PlaylistEditor>();
    if (!editor.get_visible() || !editor.get_is_edit())
        return;

    if (std::string_view{window_->global<PlaylistView>().get_playlist_id()} != std::string_view{editor.get_target_id()})
        return;

    const std::string url{window_->global<PlaylistView>().get_cover_url()};
    if (url.empty())
        return;

    const slint::Image cached = covers_.get(url);
    if (cached.size().width > 0) {
        editor.set_cover(cached);
        return;
    }

    covers_.when_ready(url,
                       [this, url](slint::Image image) {
                           auto &editor = window_->global<PlaylistEditor>();
                           if (!editor.get_visible() || !editor.get_is_edit() || !editor.get_cover_path().empty())
                               return;
                           if (std::string_view{window_->global<PlaylistView>().get_cover_url()} != url)
                               return;
                           editor.set_cover(image);
                       });
}

void PlaylistController::create_playlist(std::string name, std::string description,
                                         std::string folder_id, bool is_public,
                                         std::string cover_path)
{
    auto &editor = window_->global<PlaylistEditor>();
    editor.set_busy(true);
    editor.set_error(slint::SharedString{});

    const auto body = tidal::json::emit([&](tidal::json::Writer &w) {
        w.obj("data", [&](tidal::json::Writer &d) {
            d.kv("type", "playlists");
            d.obj("attributes", [&](tidal::json::Writer &a) {
                a.kv("name", name);
                a.kv_if("description", !description.empty(), description);
                a.kv("accessType", is_public ? "PUBLIC" : "UNLISTED");
            });
        });
    });
    client_.mutate_json<std::string>(
        tidal::http_method::post, tidal::routes::playlist_create(), {}, body, parse_created_id,
        [this, folder_id = std::move(folder_id), cover_path = std::move(cover_path)](
            std::string playlist_id) {
            if (cover_path.empty()) {
                finish_create(std::move(playlist_id), std::move(folder_id));
                return;
            }

            const std::string created_id = playlist_id;
            upload_cover(
                playlist_id, cover_path,
                [this, created_id, folder_id] {
                    finish_create(created_id, folder_id);
                },
                [this, created_id, folder_id](tidal::Error) {
                    window_->global<Notifier>().invoke_show(window_->global<UiMessages>().invoke_playlist_created_but_the_cover_could_not_be_uploaded(), NotificationSeverity::Warning);
                    finish_create(created_id, folder_id);
                });
        },
        [this](tidal::Error error) { fail_editor(window_->global<UiMessages>().invoke_could_not_create_playlist(), error); });
}

void PlaylistController::finish_create(std::string playlist_id, std::string folder_id)
{
    auto &editor = window_->global<PlaylistEditor>();
    editor.set_busy(false);
    editor.set_visible(false);

    if (folder_id.empty()) {
        refresh_views();
        window_->global<Navigation>().invoke_open_playlist(slint::SharedString{playlist_id});
        return;
    }

    const std::string created_id = playlist_id;
    add_to_folder(std::move(playlist_id), std::move(folder_id),
                  [this, created_id] {
                      refresh_views();
                      window_->global<Navigation>().invoke_open_playlist(
                          slint::SharedString{created_id});
                  });
}

void PlaylistController::create_folder(std::string name)
{
    auto &editor = window_->global<FolderEditor>();
    editor.set_busy(true);
    editor.set_error(slint::SharedString{});

    with_collection_id(
        [this, name = std::move(name)](std::string collection_id) {
            const auto body = tidal::json::emit([&](tidal::json::Writer &w) {
                w.obj("data", [&](tidal::json::Writer &d) {
                    d.kv("type", "userCollectionFolders");
                    d.obj("attributes", [&](tidal::json::Writer &a) {
                        a.kv("name", name);
                    });
                    d.obj("relationships", [&](tidal::json::Writer &r) {
                        r.obj("userCollection", [&](tidal::json::Writer &uc) {
                            uc.obj("data", [&](tidal::json::Writer &d2) {
                                d2.kv("type", "userCollectionPlaylists");
                                d2.kv("id", collection_id);
                            });
                        });
                    });
                });
            });
            client_.mutate_json<std::string>(
                tidal::http_method::post, tidal::routes::folder_create(), {}, body,
                parse_created_id,
                [this](std::string) {
                    auto &editor = window_->global<FolderEditor>();
                    editor.set_busy(false);
                    editor.set_visible(false);
                    refresh_views();
                },
                [this](tidal::Error error) { fail_folder_editor(window_->global<UiMessages>().invoke_could_not_create_folder(), error); });
        },
        [this](tidal::Error error) { fail_folder_editor(window_->global<UiMessages>().invoke_could_not_create_folder(), error); });
}

void PlaylistController::with_collection_id(std::function<void(std::string)> on_ready,
                                            std::function<void(tidal::Error)> on_error)
{
    if (!collection_id_.empty()) {
        on_ready(collection_id_);
        return;
    }

    client_.get_json<std::string>(
        tidal::routes::user_collection_playlists(), {}, parse_created_id,
        [this, on_ready = std::move(on_ready)](std::string id) {
            collection_id_ = std::move(id);
            on_ready(collection_id_);
        },
        std::move(on_error));
}

void PlaylistController::rename_folder(std::string folder_id, std::string name)
{
    auto &editor = window_->global<FolderEditor>();
    editor.set_busy(true);
    editor.set_error(slint::SharedString{});

    const auto body = tidal::json::emit([&](tidal::json::Writer &w) {
        w.obj("data", [&](tidal::json::Writer &d) {
            d.kv("type", "userCollectionFolders");
            d.kv("id", folder_id);
            d.obj("attributes", [&](tidal::json::Writer &a) {
                a.kv("name", name);
            });
        });
    });

    client_.mutate_json<bool>(
        tidal::http_method::patch, tidal::routes::folder(folder_id), {}, body, parse_ok,
        [this, folder_id, name](bool) {
            auto &editor = window_->global<FolderEditor>();
            editor.set_busy(false);
            editor.set_visible(false);

            auto &folder_view = window_->global<LibraryFolderView>();
            if (std::string_view{folder_view.get_folder_id()} == folder_id)
                folder_view.set_title(slint::SharedString{name});

            refresh_views();
        },
        [this](tidal::Error error) { fail_folder_editor(window_->global<UiMessages>().invoke_could_not_rename_folder(), error); });
}

void PlaylistController::request_delete_folder(std::string folder_id)
{
    if (folder_id.empty())
        return;

    auto &confirm = window_->global<ConfirmDialog>();
    confirm.set_action(ConfirmAction::DeleteFolder);
    confirm.set_target_id(slint::SharedString{folder_id});
    confirm.set_title(window_->global<UiMessages>().invoke_delete_folder());
    confirm.set_message(
        window_->global<UiMessages>().invoke_delete_folder_message());
    confirm.set_confirm_label(window_->global<UiMessages>().invoke_delete());
    confirm.set_destructive(true);
    confirm.set_visible(true);
}

void PlaylistController::confirm_folder_delete()
{
    const std::string folder_id{window_->global<ConfirmDialog>().get_target_id()};
    if (folder_id.empty())
        return;

    window_->global<ConfirmDialog>().set_target_id(slint::SharedString{});
    fetch_folder_items(folder_id, ++folder_op_generation_, {},
                       std::make_shared<tidal::LibrarySnapshot>());
}

void PlaylistController::fetch_folder_items(const std::string &folder_id,
                                            std::uint64_t generation, std::string cursor,
                                            std::shared_ptr<tidal::LibrarySnapshot> accumulated)
{
    tidal::Params params = {{"sort", "-lastModifiedAt"}};
    if (!cursor.empty())
        params.emplace_back("page[cursor]", std::move(cursor));

    client_.get_json<tidal::LibrarySnapshot>(
        tidal::routes::folder_items(folder_id), std::move(params), tidal::parse_library,
        [this, folder_id, generation, accumulated](tidal::LibrarySnapshot snapshot) {
            if (generation != folder_op_generation_)
                return;

            const std::size_t received = snapshot.playlists.size() + snapshot.folders.size();
            accumulated->playlists.insert(accumulated->playlists.end(),
                                          std::make_move_iterator(snapshot.playlists.begin()),
                                          std::make_move_iterator(snapshot.playlists.end()));

            if (received > 0 && !snapshot.next_cursor.empty()) {
                fetch_folder_items(folder_id, generation, std::move(snapshot.next_cursor),
                                   accumulated);
                return;
            }

            delete_folder_now(folder_id, accumulated);
        },
        [this](tidal::Error error) { notify_failure(error, window_->global<UiMessages>().invoke_could_not_delete_folder()); });
}

void PlaylistController::delete_folder_now(const std::string &folder_id,
                                           std::shared_ptr<tidal::LibrarySnapshot> contents)
{
    const auto finish = [this, folder_id](tidal::Error error = {}) {
        if (!error.message.empty()) {
            notify_failure(error, window_->global<UiMessages>().invoke_could_not_delete_folder());
            return;
        }
        refresh_views();
        if (std::string_view{window_->global<LibraryFolderView>().get_folder_id()} == folder_id)
            window_->global<Navigation>().invoke_open_library(LibrarySection::Playlists);
        window_->global<Notifier>().invoke_show(window_->global<UiMessages>().invoke_folder_deleted(), NotificationSeverity::Success);
    };

    if (!contents->playlists.empty()) {
        window_->global<Notifier>().invoke_show(
            window_->global<UiMessages>().invoke_cannot_delete_playlists_inside(), NotificationSeverity::Warning);
        return;
    }

    client_.mutate_json<bool>(
        tidal::http_method::del, tidal::routes::folder(folder_id), {}, "", parse_ok,
        [finish](bool) { finish(); },
        [finish](tidal::Error error) { finish(std::move(error)); });
}

void PlaylistController::move_to_folder(std::string playlist_id, std::string folder_id)
{
    if (playlist_id.empty() || folder_id.empty())
        return;

    add_to_folder(std::move(playlist_id), std::move(folder_id), [this] { refresh_views(); });
}

void PlaylistController::remove_from_folder(std::string playlist_id, std::string folder_id)
{
    if (playlist_id.empty() || folder_id.empty())
        return;

    const auto body = playlist_ref_body(playlist_id);

    client_.mutate_json<bool>(
        tidal::http_method::del, tidal::routes::folder_items(folder_id), {}, body, parse_ok,
        [this](bool) { refresh_views(); },
        [this](tidal::Error error) { notify_failure(error, window_->global<UiMessages>().invoke_could_not_remove_playlist()); });
}

void PlaylistController::add_to_folder(std::string playlist_id, std::string folder_id,
                                       std::function<void()> on_done)
{
    const auto body = playlist_ref_body(playlist_id);

    client_.mutate_json<bool>(
        tidal::http_method::post, tidal::routes::folder_items(folder_id), {}, body, parse_ok,
        [on_done = std::move(on_done)](bool) { on_done(); },
        [this](tidal::Error error) { notify_failure(error, window_->global<UiMessages>().invoke_could_not_move_playlist()); });
}

void PlaylistController::open_playlist_picker(int track_id, std::string title, bool is_video)
{
    auto &picker = window_->global<PlaylistPicker>();
    picker.set_track_id(track_id);
    picker.set_is_video(is_video);
    picker.set_copy_from(slint::SharedString{});
    picker.set_track_title(slint::SharedString{title});
    begin_picker_session();
}

void PlaylistController::open_copy_playlist_picker(std::string source_id, std::string title)
{
    auto &picker = window_->global<PlaylistPicker>();
    picker.set_track_id(0);
    picker.set_is_video(false);
    picker.set_copy_from(slint::SharedString{source_id});
    picker.set_track_title(slint::SharedString{title});
    begin_picker_session();
}

void PlaylistController::open_radio_copy_picker()
{
    const auto &radio = window_->global<RadioView>();
    const auto songs = radio.get_songs();
    if (!radio.get_complete() || !songs)
        return;

    auto refs = std::make_shared<ItemRefs>();
    const auto count = songs->row_count();
    refs->reserve(count);
    for (std::size_t index = 0; index < count; ++index)
        if (const auto song = songs->row_data(index))
            refs->emplace_back(std::to_string(song->track.id), song->track.is_video);

    auto &picker = window_->global<PlaylistPicker>();
    picker.set_track_id(0);
    picker.set_is_video(false);
    picker.set_copy_from(slint::SharedString{});
    picker.set_track_title(radio.get_title());
    begin_picker_session(std::move(refs));
}

void PlaylistController::begin_picker_session(std::shared_ptr<ItemRefs> radio_refs)
{
    auto &picker = window_->global<PlaylistPicker>();
    picker_radio_refs_ = std::move(radio_refs);
    picker.set_filter(slint::SharedString{});
    picker_model_ = std::make_shared<slint::VectorModel<PlaylistRef>>();
    picker.set_playlists(picker_model_);
    picker.set_loading(true);
    picker.set_error(slint::SharedString{});
    picker.set_visible(true);

    fetch_picker_page(++picker_generation_, {});
}

void PlaylistController::fetch_picker_page(std::uint64_t generation, std::string cursor)
{
    tidal::Params params = {{"sort", "-lastModifiedAt"},
                            {"include", "items.coverArt,items.owners,items.collaborators"}};
    if (!cursor.empty())
        params.emplace_back("page[cursor]", std::move(cursor));

    client_.get_json<tidal::LibrarySnapshot>(
        tidal::routes::user_playlists(), std::move(params), tidal::parse_library,
        [this, generation](tidal::LibrarySnapshot snapshot) {
            if (generation != picker_generation_)
                return;

            const auto user_id = window_->global<Library>().get_user_id();
            for (const auto &playlist : snapshot.playlists) {
                if (!is_editable_by(playlist, user_id))
                    continue;
                const std::string url = tidal::cover_url(playlist.cover, k_picker_cover_size);
                slint::Image cover = covers_.get(url);
                picker_model_->push_back(PlaylistRef{slint::SharedString{playlist.id},
                                                     slint::SharedString{playlist.title},
                                                     playlist.number_of_items,
                                                     cover});
                if (cover.size().width > 0 || url.empty())
                    continue;
                const int index = static_cast<int>(picker_model_->row_count()) - 1;
                covers_.when_ready(url,
                                   [this, generation, index](slint::Image image) {
                                       if (generation != picker_generation_)
                                           return;
                                       if (auto row = picker_model_->row_data(index)) {
                                           row->cover = std::move(image);
                                           picker_model_->set_row_data(index, *row);
                                       }
                                   });
            }
            if (!snapshot.next_cursor.empty())
                fetch_picker_page(generation, std::move(snapshot.next_cursor));
            else
                window_->global<PlaylistPicker>().set_loading(false);
        },
        [this, generation](tidal::Error error) {
            if (generation != picker_generation_)
                return;
            auto &picker = window_->global<PlaylistPicker>();
            picker.set_loading(false);
            picker.set_error(ui_error(window_, error.message,
                         window_->global<UiMessages>().invoke_could_not_load_playlists()));
        });
}

void PlaylistController::add_track_to_playlist(std::string playlist_id, int track_id,
                                               bool allow_duplicates, bool is_video)
{
    const auto body = tidal::json::emit([&](tidal::json::Writer &writer) {
        if (!allow_duplicates)
            writer.obj("meta", [&](tidal::json::Writer &meta) {
                meta.kv("onDuplicates", "SKIP");
            });
        writer.arr("data", [&](tidal::json::Writer &data) {
            data.obj_item([&](tidal::json::Writer &entry) {
                entry.kv("type", is_video ? "videos" : "tracks");
                entry.kv("id", std::to_string(track_id));
            });
        });
    });

    client_.mutate_json<tidal::PlaylistItemsAddResult>(
        tidal::http_method::post, tidal::routes::playlist_items(playlist_id), {}, body,
        tidal::parse_playlist_items_add,
        [this, playlist_id, track_id, is_video](tidal::PlaylistItemsAddResult result) {
            window_->global<PlaylistPicker>().set_visible(false);

            if (result.already_present) {
                duplicate_playlist_id_ = playlist_id;
                duplicate_track_id_ = track_id;
                duplicate_is_video_ = is_video;
                auto &confirm = window_->global<ConfirmDialog>();
                confirm.set_action(ConfirmAction::AddDuplicate);
                confirm.set_title(window_->global<UiMessages>().invoke_already_in_playlist());
                confirm.set_message(window_->global<UiMessages>().invoke_duplicate_track_message());
                confirm.set_confirm_label(window_->global<UiMessages>().invoke_add_anyway());
                confirm.set_destructive(false);
                confirm.set_visible(true);
                return;
            }

            if (result.not_found) {
                window_->global<Notifier>().invoke_show(window_->global<UiMessages>().invoke_track_unavailable(), NotificationSeverity::Warning);
                return;
            }

            window_->global<Notifier>().invoke_show(window_->global<UiMessages>().invoke_added_to_playlist(), NotificationSeverity::Success);
            library_.reload_items(playlist_id);
            library_pages_.refresh_current();
        },
        [this](tidal::Error error) { notify_failure(error, window_->global<UiMessages>().invoke_could_not_add_to_playlist()); });
}

void PlaylistController::choose_playlist(std::string playlist_id)
{
    auto &picker = window_->global<PlaylistPicker>();
    if (playlist_id.empty())
        return;

    if (picker_radio_refs_) {
        picker.set_visible(false);
        prepare_playlist_copy(std::move(playlist_id), ++picker_generation_,
                              std::exchange(picker_radio_refs_, {}));
        return;
    }

    const std::string copy_from{picker.get_copy_from()};
    if (!copy_from.empty()) {
        picker.set_visible(false);
        picker.set_copy_from(slint::SharedString{});
        copy_playlist(copy_from, std::move(playlist_id));
        return;
    }

    const int track_id = picker.get_track_id();
    const bool is_video = picker.get_is_video();
    if (track_id <= 0)
        return;

    add_track_to_playlist(std::move(playlist_id), track_id, false, is_video);
}

void PlaylistController::copy_playlist(std::string source_id, std::string target_id)
{
    if (source_id == target_id) {
        window_->global<Notifier>().invoke_show(
            window_->global<UiMessages>().invoke_pick_a_different_playlist(), NotificationSeverity::Warning);
        return;
    }

    const std::uint64_t generation = ++picker_generation_;
    auto refs = std::make_shared<ItemRefs>();
    fetch_playlist_refs(source_id, generation, {}, refs,
                        [this, generation, target_id = std::move(target_id), refs] {
                            prepare_playlist_copy(target_id, generation, refs);
                        });
}

void PlaylistController::prepare_playlist_copy(std::string target_id, std::uint64_t generation,
                                               std::shared_ptr<ItemRefs> refs)
{
    if (refs->empty()) {
        window_->global<Notifier>().invoke_show(window_->global<UiMessages>().invoke_nothing_to_copy(), NotificationSeverity::Informational);
        return;
    }

    auto target_refs = std::make_shared<ItemRefs>();
    fetch_playlist_refs(target_id, generation, {}, target_refs,
                        [this, target_id, refs = std::move(refs), target_refs] {
                            plan_playlist_copy(target_id, refs, target_refs);
                        });
}

void PlaylistController::plan_playlist_copy(
    const std::string &target_id, std::shared_ptr<ItemRefs> refs,
    const std::shared_ptr<ItemRefs> &target_refs)
{
    const std::set existing(target_refs->begin(), target_refs->end());

    std::size_t duplicates = 0;
    for (const auto &ref : *refs)
        if (existing.contains(ref))
            ++duplicates;

    const std::size_t total = refs->size();
    pending_copy_target_id_ = target_id;
    pending_copy_refs_ = std::move(refs);

    if (duplicates == 0) {
        finish_playlist_copy(false);
        return;
    }

    auto &confirm = window_->global<ConfirmDialog>();
    confirm.set_action(ConfirmAction::CopyAddAll);
    confirm.set_title(window_->global<UiMessages>().invoke_tracks_already_in_playlist());
    confirm.set_message(window_->global<UiMessages>().invoke_duplicate_tracks_message(static_cast<int>(duplicates), static_cast<int>(total)));
    confirm.set_confirm_label(window_->global<UiMessages>().invoke_add_anyway());
    confirm.set_destructive(false);
    confirm.set_visible(true);
}

void PlaylistController::finish_playlist_copy(bool skip_duplicates)
{
    auto refs = std::exchange(pending_copy_refs_, {});
    auto target_id = std::exchange(pending_copy_target_id_, {});
    if (refs)
        post_playlist_copy_batch(target_id, std::move(refs), skip_duplicates, 0);
}

void PlaylistController::fetch_playlist_refs(
    const std::string &playlist_id, std::uint64_t generation, std::string cursor,
    std::shared_ptr<ItemRefs> refs,
    std::function<void()> on_done)
{
    tidal::Params params = {{"include", "items"}};
    if (!cursor.empty())
        params.emplace_back("page[cursor]", std::move(cursor));

    client_.get_json<tidal::PlaylistItemsPage>(
        tidal::routes::playlist_items(playlist_id), std::move(params), tidal::parse_playlist_items,
        [this, playlist_id, generation, refs, on_done](tidal::PlaylistItemsPage page) {
            if (generation != picker_generation_)
                return;

            for (const auto &track : page.tracks)
                refs->emplace_back(std::to_string(track.id), track.is_video);

            if (!page.next_cursor.empty()) {
                fetch_playlist_refs(playlist_id, generation, std::move(page.next_cursor), refs,
                                    std::move(on_done));
                return;
            }

            on_done();
        },
        [this, generation](tidal::Error error) {
            if (generation == picker_generation_)
                notify_failure(error, window_->global<UiMessages>().invoke_could_not_read_playlist());
        });
}

void PlaylistController::post_playlist_copy_batch(
    const std::string &target_id, std::shared_ptr<ItemRefs> refs,
    bool skip_duplicates, std::size_t begin)
{
    constexpr std::size_t max_batch = 50;
    const std::size_t end = std::min(begin + max_batch, refs->size());

    const auto body = tidal::json::emit([&](tidal::json::Writer &w) {
        w.obj("meta", [&](tidal::json::Writer &meta) {
            meta.kv("onDuplicates", skip_duplicates ? "SKIP" : "ADD");
        });
        w.arr("data", [&](tidal::json::Writer &data) {
            for (std::size_t i = begin; i < end; ++i) {
                const auto &[id, is_video] = (*refs)[i];
                data.obj_item([&](tidal::json::Writer &entry) {
                    entry.kv("type", is_video ? "videos" : "tracks");
                    entry.kv("id", id);
                });
            }
        });
    });

    client_.mutate_json<bool>(
        tidal::http_method::post, tidal::routes::playlist_items(target_id), {}, body,
        parse_ok,
        [this, target_id, refs, skip_duplicates, end](bool) {
            if (end < refs->size())
                post_playlist_copy_batch(target_id, refs, skip_duplicates, end);
            else {
                library_.reload_items(target_id);
                library_pages_.refresh_current();
                window_->global<Notifier>().invoke_show(
                    window_->global<UiMessages>().invoke_playlist_tracks_copied(), NotificationSeverity::Success);
            }
        },
        [this](tidal::Error error) { notify_failure(error, window_->global<UiMessages>().invoke_could_not_copy_tracks()); });
}

void PlaylistController::edit_playlist_from_card(std::string playlist_id)
{
    client_.get_json<tidal::Playlist>(
        tidal::routes::playlist(playlist_id), {}, tidal::parse_playlist_detail,
        [this](tidal::Playlist playlist) {
            auto &editor = window_->global<PlaylistEditor>();
            editor.set_is_edit(true);
            editor.set_target_id(slint::SharedString{playlist.id});
            editor.set_was_public(playlist.access_type == "PUBLIC");
            editor.set_folder_id(slint::SharedString{});
            editor.set_name(slint::SharedString{playlist.title});
            editor.set_description(slint::SharedString{playlist.description});
            editor.set_is_public(playlist.access_type == "PUBLIC");
            editor.set_cover(library_.playlist_cover(playlist.id));
            editor.set_cover_path(slint::SharedString{});
            editor.set_error(slint::SharedString{});
            editor.set_busy(false);
            editor.set_visible(true);
        },
        [this](tidal::Error error) { notify_failure(error, window_->global<UiMessages>().invoke_could_not_open_playlist()); });
}

void PlaylistController::upload_cover(const std::string &playlist_id, const std::string &path,
                                      std::function<void()> on_done,
                                      std::function<void(tidal::Error)> on_error)
{
    if (cover_io_.joinable())
        cover_io_.join();

    cover_io_ = std::jthread(
        [this, playlist_id, path, on_done = std::move(on_done),
         on_error = std::move(on_error)] {
            std::string file_error;
            auto file = read_cover_file(path, file_error);
            if (!file) {
                dispatch_to_ui([on_error, file_error = std::move(file_error)] { on_error(tidal::Error{0, "file", file_error}); });
                return;
            }

            const std::string content_type = cover_content_type(path);
            const auto bytes =
                std::make_shared<const std::string>(std::move(file->bytes));
            const std::string md5 = std::move(file->md5);

            const std::string body = tidal::json::emit([&](tidal::json::Writer &w) {
                w.obj("data", [&](tidal::json::Writer &d) {
                    d.kv("type", "artworks");
                    d.obj("attributes", [&](tidal::json::Writer &a) {
                        a.kv("mediaType", "IMAGE");
                        a.obj("sourceFile", [&](tidal::json::Writer &s) {
                            s.kv("md5Hash", md5);
                            s.kv("size", static_cast<std::int64_t>(bytes->size()));
                        });
                    });
                });
            });

            client_.mutate_json<tidal::ArtworkUpload>(
                tidal::http_method::post, tidal::routes::artwork_create(), {}, body,
                tidal::parse_artwork_upload,
                [this, playlist_id, bytes, content_type, on_done, on_error](
                    tidal::ArtworkUpload artwork) {
                    const std::string artwork_id = artwork.id;
                    client_.upload_raw(
                        artwork.href, artwork.method, content_type, artwork.headers, bytes,
                        [this, playlist_id, artwork_id, on_done, on_error] { wait_for_artwork(playlist_id, artwork_id, 15, on_done, on_error); },
                        on_error);
                },
                on_error);
        });
}

void PlaylistController::wait_for_artwork(const std::string &playlist_id,
                                          const std::string &artwork_id, int attempts,
                                          std::function<void()> on_done,
                                          std::function<void(tidal::Error)> on_error)
{
    client_.get_json<tidal::ArtworkStatus>(
        tidal::routes::artwork(artwork_id), {}, tidal::parse_artwork_status,
        [this, playlist_id, artwork_id, attempts, on_done, on_error](tidal::ArtworkStatus status) {
            const bool rejected = status.technical == "ERROR" || status.moderation == "FLAGGED" || status.moderation == "TAKEN_DOWN" || status.moderation == "ERROR";
            if (rejected) {
                on_error(tidal::Error{0, "artwork", "The cover image was rejected."});
                return;
            }
            if (status.technical == "OK") {
                attach_cover(playlist_id, artwork_id, on_done, on_error);
                return;
            }
            if (attempts <= 1) {
                on_error(tidal::Error{0, "artwork", "The cover is still processing."});
                return;
            }
            slint::Timer::single_shot(
                std::chrono::milliseconds{1000},
                [this, playlist_id, artwork_id, attempts, on_done, on_error] {
                    wait_for_artwork(playlist_id, artwork_id, attempts - 1, on_done, on_error);
                });
        },
        on_error);
}

void PlaylistController::attach_cover(const std::string &playlist_id,
                                      const std::string &artwork_id,
                                      std::function<void()> on_done,
                                      std::function<void(tidal::Error)> on_error)
{
    const auto body = tidal::json::emit([&](tidal::json::Writer &w) {
        w.arr("data", [&](tidal::json::Writer &data) {
            data.obj_item([&](tidal::json::Writer &ref) {
                ref.kv("type", "artworks");
                ref.kv("id", artwork_id);
            });
        });
    });

    client_.mutate_json<bool>(
        tidal::http_method::patch, tidal::routes::playlist_cover_art(playlist_id), {}, body,
        parse_ok, [on_done = std::move(on_done)](bool) { on_done(); }, std::move(on_error));
}

void PlaylistController::confirm_duplicate_add()
{
    if (duplicate_track_id_ <= 0 || duplicate_playlist_id_.empty())
        return;

    const std::string playlist_id = std::move(duplicate_playlist_id_);
    const int track_id = std::exchange(duplicate_track_id_, 0);
    add_track_to_playlist(playlist_id, track_id, true, duplicate_is_video_);
}

void PlaylistController::cancel_confirm()
{
    duplicate_playlist_id_.clear();
    duplicate_track_id_ = 0;
    pending_copy_target_id_.clear();
    pending_copy_refs_.reset();
}

void PlaylistController::handle_confirm()
{
    switch (window_->global<ConfirmDialog>().get_action()) {
    case ConfirmAction::DeletePlaylist:
        confirm_delete();
        break;
    case ConfirmAction::AddDuplicate:
        confirm_duplicate_add();
        break;
    case ConfirmAction::DeleteFolder:
        confirm_folder_delete();
        break;
    case ConfirmAction::CopyAddAll:
        finish_playlist_copy(false);
        break;
    case ConfirmAction::RemoveCollaborator:
    case ConfirmAction::LeavePlaylist:
    case ConfirmAction::ClearCoverCache:
    case ConfirmAction::None:
        break;
    }
}

void PlaylistController::remove_track(int track_id, std::string item_id, bool is_video)
{
    auto &view = window_->global<PlaylistView>();
    const std::string playlist_id{view.get_playlist_id()};
    if (playlist_id.empty() || item_id.empty())
        return;

    const auto body = tidal::json::emit([&](tidal::json::Writer &writer) {
        writer.arr("data", [&](tidal::json::Writer &data) {
            data.obj_item([&](tidal::json::Writer &entry) {
                entry.kv("type", is_video ? "videos" : "tracks");
                entry.kv("id", std::to_string(track_id));
                entry.obj("meta", [&](tidal::json::Writer &meta) { meta.kv("itemId", item_id); });
            });
        });
    });

    client_.mutate_json<bool>(
        tidal::http_method::del, tidal::routes::playlist_items(playlist_id), {}, body, parse_ok,
        [this, playlist_id, item_id](bool) {
            library_.remove_song(playlist_id, item_id);
            library_pages_.refresh_current();
        },
        [this](tidal::Error error) { notify_failure(error, window_->global<UiMessages>().invoke_could_not_remove_track()); });
}

void PlaylistController::refresh_views()
{
    library_.refresh();
    library_pages_.refresh_folder();
}

void PlaylistController::edit_playlist(std::string playlist_id, bool was_public, std::string name,
                                       std::string description, bool is_public,
                                       std::string cover_path)
{
    auto &editor = window_->global<PlaylistEditor>();
    editor.set_busy(true);
    editor.set_error(slint::SharedString{});
    const auto body = tidal::json::emit([&](tidal::json::Writer &w) {
        w.obj("data", [&](tidal::json::Writer &d) {
            d.kv("type", "playlists");
            d.kv("id", playlist_id);
            d.obj("attributes", [&](tidal::json::Writer &a) {
                a.kv("name", name);
                a.kv("description", description);
                a.kv("accessType", is_public ? "PUBLIC" : "UNLISTED");
            });
        });
    });
    client_.mutate_json<tidal::Playlist>(
        tidal::http_method::patch, tidal::routes::playlist(playlist_id), {}, body,
        tidal::parse_playlist_detail,
        [this, was_public, cover_path = std::move(cover_path)](tidal::Playlist playlist) {
            library_.update_playlist(playlist);
            const bool now_public = playlist.access_type == "PUBLIC";
            if (now_public != was_public)
                window_->global<Notifier>().invoke_show(now_public ? window_->global<UiMessages>().invoke_playlist_is_now_public()
                               : window_->global<UiMessages>().invoke_playlist_is_now_unlisted(), NotificationSeverity::Success);

            const std::string edited_id = playlist.id;
            const auto finish = [this, edited_id] {
                auto &editor = window_->global<PlaylistEditor>();
                editor.set_busy(false);
                editor.set_visible(false);
                refresh_views();
                library_.select(edited_id);
            };

            if (cover_path.empty()) {
                finish();
                return;
            }
            upload_cover(edited_id, cover_path, finish,
                         [this](tidal::Error error) { fail_editor(window_->global<UiMessages>().invoke_could_not_upload_cover(), error); });
        },
        [this](tidal::Error error) { fail_editor(window_->global<UiMessages>().invoke_could_not_save_playlist(), error); });
}

void PlaylistController::confirm_delete()
{
    const std::string playlist_id{window_->global<ConfirmDialog>().get_target_id()};
    if (playlist_id.empty())
        return;

    client_.mutate_json<bool>(
        tidal::http_method::del, tidal::routes::playlist(playlist_id), {}, "", parse_ok,
        [this, playlist_id](bool) {
            refresh_views();
            window_->global<Navigation>().invoke_playlist_deleted(
                slint::SharedString{playlist_id});
        },
        [this](tidal::Error error) { notify_failure(error, window_->global<UiMessages>().invoke_could_not_delete_playlist()); });
}

void PlaylistController::fail_editor(slint::SharedString fallback, const tidal::Error &error)
{
    auto &editor = window_->global<PlaylistEditor>();
    editor.set_busy(false);
    editor.set_error(ui_error(window_, error.message, fallback));
}

void PlaylistController::fail_folder_editor(slint::SharedString fallback,
                                            const tidal::Error &error)
{
    auto &editor = window_->global<FolderEditor>();
    editor.set_busy(false);
    editor.set_error(ui_error(window_, error.message, fallback));
}

void PlaylistController::notify_failure(const tidal::Error &error, slint::SharedString fallback)
{
    window_->global<Notifier>().invoke_show(ui_error(window_, error.message, fallback), NotificationSeverity::Error);
}

} // namespace slidal
