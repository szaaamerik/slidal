#include "library_controller.h"

#include "controllers/ui_error.h"

#include "controllers/song_rows.h"
#include "core/tidal/routes.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <iterator>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace slidal
{

namespace
{

std::string collaborator_initials(std::string_view name)
{
    std::string initials;
    bool starts_word = true;
    for (unsigned char character : name) {
        if (!std::isalnum(character)) {
            starts_word = true;
            continue;
        }
        if (!starts_word)
            continue;
        initials.push_back(static_cast<char>(std::toupper(character)));
        starts_word = false;
        if (initials.size() == 2)
            break;
    }
    return initials.empty() ? std::string{"?"} : initials;
}

constexpr std::size_t max_cached_playlists = 4;
constexpr std::size_t max_cached_rows = 10000;

std::shared_ptr<slint::VectorModel<Song>> songs_model(std::vector<Song> songs)
{
    return std::make_shared<slint::VectorModel<Song>>(std::move(songs));
}

} // namespace

LibraryController::LibraryController(tidal::TidalClient &client, tidal::FavoritesService &favorites,
                                     CoverLoader &covers,
                                     std::shared_ptr<const TextCollator> collator,
                                     slint::ComponentHandle<AppWindow> window)
    : client_(client), favorites_(favorites), covers_(covers), collator_(std::move(collator)),
      window_(std::move(window)), playlist_sort_(std::make_shared<SongSortState>(collator_))
{
}

void LibraryController::set_on_collection_page(
    std::function<void(const tidal::LibrarySnapshot &, bool)> listener)
{
    on_collection_page_ = std::move(listener);
}

void LibraryController::refresh()
{
    const auto generation = ++library_generation_;
    if (user_id_.empty() && !user_id_loading_)
        fetch_user_id();

    collection_ = {};
    playlist_refs_ = std::make_shared<slint::VectorModel<PlaylistRef>>();
    folder_refs_ = std::make_shared<slint::VectorModel<FolderRef>>();

    auto &library = window_->global<Library>();
    library.set_playlists(playlist_refs_);
    library.set_folders(folder_refs_);
    library.set_loading(true);
    library.set_error(slint::SharedString{});
    if (on_collection_page_)
        on_collection_page_(collection_, true);

    fetch_library_page(generation, {});
}

void LibraryController::set_on_user_id_loaded(std::function<void(std::string_view)> listener)
{
    on_user_id_loaded_ = std::move(listener);
}

void LibraryController::fetch_user_id()
{
    user_id_loading_ = true;
    client_.load_current_user(
        [this](std::string id) {
            user_id_loading_ = false;
            user_id_ = std::move(id);
            window_->global<Library>().set_user_id(slint::SharedString{user_id_});
            if (!current_owner_id_.empty() && window_->global<Navigation>().get_page() == NavPage::Playlist) {
                auto &view = window_->global<PlaylistView>();
                view.set_is_owned(current_owner_id_ == user_id_);
                view.set_is_collaborator(current_collaborator_ids_.count(user_id_) != 0);
            }
            if (on_user_id_loaded_)
                on_user_id_loaded_(user_id_);
        },
        [this](const tidal::Error &) { user_id_loading_ = false; });
}

void LibraryController::fetch_library_page(std::uint64_t generation, std::string cursor)
{
    tidal::Params params = {
        {"collectionView", "FOLDERS"},
        {"sort", "-lastModifiedAt"},
        {"include", "items.coverArt, items.owners, items.ownerProfiles"},
    };
    if (!cursor.empty())
        params.emplace_back("page[cursor]", std::move(cursor));

    client_.get_json<tidal::LibrarySnapshot>(
        tidal::routes::user_playlists(), std::move(params), tidal::parse_library,
        [this, generation](tidal::LibrarySnapshot page) {
            if (generation != library_generation_)
                return;

            append_collection(page);
            window_->global<Library>().set_loading(!page.next_cursor.empty());
            if (on_collection_page_)
                on_collection_page_(page, false);

            const auto append = [](auto &dest, auto &source) {
                dest.insert(dest.end(), std::make_move_iterator(source.begin()),
                            std::make_move_iterator(source.end()));
            };
            append(collection_.playlists, page.playlists);
            append(collection_.mixes, page.mixes);
            append(collection_.folders, page.folders);

            if (!page.next_cursor.empty())
                fetch_library_page(generation, std::move(page.next_cursor));
        },
        [this, generation](tidal::Error error) {
            if (generation != library_generation_)
                return;

            auto &library = window_->global<Library>();
            library.set_loading(false);
            library.set_error(ui_error(window_, error.message,
                         window_->global<UiMessages>().invoke_could_not_load_playlists()));
            if (on_collection_page_)
                on_collection_page_(tidal::LibrarySnapshot{}, false);
        });
}

void LibraryController::append_collection(const tidal::LibrarySnapshot &page)
{
    for (const auto &playlist : page.playlists) {
        const std::string url = tidal::cover_url(playlist.cover, 160);
        auto image = covers_.get(url);
        const bool needs_cover = !url.empty() && image.size().width == 0;
        const auto index = playlist_refs_->row_count();
        playlist_refs_->push_back(PlaylistRef{slint::SharedString{playlist.id},
                                              slint::SharedString{playlist.title},
                                              playlist.number_of_items, std::move(image),
                                              slint::SharedString{playlist.owner_id}});
        if (needs_cover) {
            covers_.when_ready(url,
                               [model = std::weak_ptr{playlist_refs_}, index](slint::Image image) {
                                   if (const auto rows = model.lock()) {
                                       auto row = rows->row_data(index).value();
                                       row.cover = std::move(image);
                                       rows->set_row_data(index, row);
                                   }
                               });
        }
    }

    for (const auto &folder : page.folders) {
        folder_refs_->push_back(FolderRef{slint::SharedString{folder.id},
                                          slint::SharedString{folder.name},
                                          folder.number_of_items});
    }
}

void LibraryController::select(std::string_view playlist_id)
{
    window_->global<Navigation>().set_page(NavPage::Playlist);
    const std::uint64_t generation = ++request_generation_;
    const std::string id{playlist_id};

    current_items_modified_at_.reset();
    current_owner_id_.clear();
    current_collaborator_ids_.clear();

    auto &view = window_->global<PlaylistView>();
    view.set_collaborator_count(0);
    view.set_is_collaborator(false);
    view.set_collaborators(
        std::make_shared<slint::VectorModel<CollaboratorRef>>(std::vector<CollaboratorRef>{}));
    view.set_collaborator_avatars(
        std::make_shared<slint::VectorModel<CollaboratorRef>>(std::vector<CollaboratorRef>{}));
    view.set_error(slint::SharedString{});

    const auto found = std::find_if(collection_.playlists.begin(), collection_.playlists.end(),
                                    [playlist_id](const tidal::Playlist &playlist) { return playlist.id == playlist_id; });

    if (found != collection_.playlists.end()) {
        apply_playlist(*found, generation);
    } else {
        view.invoke_clear();
        view.set_playlist_id(slint::SharedString{id});
        view.set_loading(true);
    }

    load_items(id, generation);
    fetch_playlist_detail(id, generation, found != collection_.playlists.end());
}

void LibraryController::fetch_playlist_detail(std::string playlist_id, std::uint64_t generation,
                                              bool has_cached)
{
    client_.get_json<tidal::Playlist>(
        tidal::routes::playlist(playlist_id),
        {{"include", "coverArt,owners,ownerProfiles,collaborators"}},
        tidal::parse_playlist_detail,
        [this, generation](tidal::Playlist playlist) {
            if (generation != request_generation_)
                return;

            const auto cached = items_cache_.find(playlist.id);
            const bool stale = cached != items_cache_.end() && cached->second.modified_at && *cached->second.modified_at != playlist.last_modified_at;
            current_items_modified_at_ = playlist.last_modified_at;
            apply_playlist(playlist, generation);

            if (stale) {
                items_cache_.erase(cached);
                load_items(playlist.id, generation);
            } else if (cached != items_cache_.end()) {
                cached->second.modified_at = current_items_modified_at_;
            }
        },
        [this, generation, has_cached](tidal::Error error) {
            if (generation != request_generation_ || has_cached)
                return;
            auto &view = window_->global<PlaylistView>();
            view.set_loading(false);
            view.set_error(ui_error(window_, error.message,
                         window_->global<UiMessages>().invoke_could_not_load_playlist()));
        });
}

void LibraryController::apply_playlist(const tidal::Playlist &playlist, std::uint64_t generation)
{
    auto &view = window_->global<PlaylistView>();

    std::string owner = playlist.owner_name;
    if (owner.empty() && playlist.playlist_type == "EDITORIAL")
        owner = "TIDAL";

    view.set_playlist_id(slint::SharedString{playlist.id});
    view.set_title(slint::SharedString{playlist.title});
    view.set_description(slint::SharedString{playlist.description});
    view.set_owner_name(slint::SharedString{owner});
    view.set_owner_artist_id(playlist.owner_artist_id);
    view.set_share_url(slint::SharedString{playlist.share_url});
    view.set_duration_seconds(playlist.duration);
    current_owner_id_ = playlist.owner_id;

    if (playlist.collaborators_visible) {
        current_collaborator_ids_.clear();
        for (const auto &collaborator : playlist.collaborators)
            current_collaborator_ids_.insert(collaborator.id);
        view.set_collaborator_count(static_cast<int>(playlist.collaborators.size()));

        std::vector<CollaboratorRef> people;
        std::vector<CollaboratorRef> avatars;
        people.reserve(playlist.collaborators.size() + 1);
        if (!playlist.owner_id.empty() || !owner.empty()) {
            people.push_back(CollaboratorRef{
                slint::SharedString{playlist.owner_id},
                slint::SharedString{owner},
                slint::SharedString{collaborator_initials(owner)},
                true,
                !user_id_.empty() && playlist.owner_id == user_id_,
            });
        }
        for (const auto &collaborator : playlist.collaborators) {
            const std::string name = collaborator.username.empty()
                ? std::string{window_->global<UiMessages>().invoke_collaborator().data()}
                : collaborator.username;
            CollaboratorRef person{
                slint::SharedString{collaborator.id},
                slint::SharedString{name},
                slint::SharedString{collaborator_initials(name)},
                false,
                !user_id_.empty() && collaborator.id == user_id_,
            };
            if (avatars.size() < 4)
                avatars.push_back(person);
            people.push_back(std::move(person));
        }
        view.set_collaborators(
            std::make_shared<slint::VectorModel<CollaboratorRef>>(std::move(people)));
        view.set_collaborator_avatars(
            std::make_shared<slint::VectorModel<CollaboratorRef>>(std::move(avatars)));
    }

    view.set_is_owned(!user_id_.empty() && current_owner_id_ == user_id_);
    view.set_is_collaborator(!user_id_.empty() && current_collaborator_ids_.count(user_id_) != 0);
    view.set_is_public(playlist.access_type == "PUBLIC");
    view.set_is_favorite(favorites_.is_favorite(tidal::fav_kind::playlist, playlist.id));

    const std::string url = tidal::cover_url(playlist.cover, 640);
    view.set_cover_url(slint::SharedString{url});
    view.set_cover(covers_.get(url));
    if (!url.empty() && covers_.get(url).size().width == 0) {
        covers_.when_ready(url,
                           [this, generation](slint::Image image) {
                               if (generation == request_generation_)
                                   window_->global<PlaylistView>().set_cover(std::move(image));
                           });
    }
}

void LibraryController::remove_song(const std::string &playlist_id, const std::string &item_id)
{
    const auto cached = items_cache_.find(playlist_id);
    if (cached == items_cache_.end()) {
        reload_items(playlist_id);
        return;
    }

    auto &songs = cached->second.songs;
    songs.erase(std::remove_if(songs.begin(), songs.end(),
                               [&item_id](const Song &song) { return std::string_view(song.item_id) == item_id; }),
                songs.end());

    if (std::string_view(window_->global<PlaylistView>().get_playlist_id()) != playlist_id)
        return;

    playlist_songs_ = songs_model(songs);
    seed_track_favorites(*playlist_songs_, favorites_);
    publish_playlist_songs();
    attach_covers(playlist_songs_, 0, request_generation_);

    int duration = 0;
    for (const auto &song : songs)
        duration += song.track.duration;
    window_->global<PlaylistView>().set_duration_seconds(duration);
    cached->second.modified_at.reset();
}

void LibraryController::reload_items(const std::string &playlist_id)
{
    items_cache_.erase(playlist_id);
    if (std::string_view(window_->global<PlaylistView>().get_playlist_id()) != playlist_id)
        return;

    const std::uint64_t generation = ++request_generation_;
    load_items(playlist_id, generation);
    fetch_playlist_detail(playlist_id, generation, true);
}

void LibraryController::with_songs(const std::string &playlist_id,
                                   std::function<void(std::shared_ptr<slint::Model<Song>>)> on_ready)
{
    const auto generation = ++card_songs_generation_;
    if (const auto cached = items_cache_.find(playlist_id); cached != items_cache_.end()) {
        cached->second.last_used = ++cache_clock_;
        auto model = songs_model(cached->second.songs);
        seed_track_favorites(*model, favorites_);
        on_ready(std::move(model));
        return;
    }

    fetch_card_songs(playlist_id, generation, {}, std::make_shared<std::vector<Song>>(),
                     std::move(on_ready));
}

void LibraryController::fetch_card_songs(
    const std::string &playlist_id, std::uint64_t generation, std::string cursor,
    std::shared_ptr<std::vector<Song>> accumulated,
    std::function<void(std::shared_ptr<slint::Model<Song>>)> on_ready)
{
    tidal::Params params = {
        {"include", "items, items.artists, items.albums, items.albums.coverArt, items.thumbnailArt"},
        {"replaceMedia", "items"},
    };
    if (!cursor.empty())
        params.emplace_back("page[cursor]", std::move(cursor));

    client_.get_json<tidal::PlaylistItemsPage>(
        tidal::routes::playlist_items(playlist_id), std::move(params), tidal::parse_playlist_items,
        [this, playlist_id, generation, accumulated, on_ready](tidal::PlaylistItemsPage page) {
            if (generation != card_songs_generation_)
                return;

            for (const auto &track : page.tracks)
                accumulated->push_back(to_song(track));

            if (!page.next_cursor.empty()) {
                fetch_card_songs(playlist_id, generation, std::move(page.next_cursor),
                                 accumulated, std::move(on_ready));
                return;
            }

            if (accumulated->size() <= max_cached_rows && !items_cache_.contains(playlist_id))
                cache_items(playlist_id, *accumulated);
            auto model = songs_model(std::move(*accumulated));
            seed_track_favorites(*model, favorites_);
            on_ready(std::move(model));
        },
        [this, generation, on_ready](tidal::Error) {
            if (generation != card_songs_generation_)
                return;
            window_->global<Notifier>().invoke_show(
                window_->global<UiMessages>().invoke_could_not_load_playlist(), NotificationSeverity::Error);
            on_ready(std::make_shared<slint::VectorModel<Song>>(std::vector<Song>{}));
        });
}

void LibraryController::load_items(std::string playlist_id, std::uint64_t generation)
{
    auto &view = window_->global<PlaylistView>();

    if (const auto cached = items_cache_.find(playlist_id); cached != items_cache_.end()) {
        playlist_sort_->active = true;
        cached->second.last_used = ++cache_clock_;
        playlist_songs_ = songs_model(cached->second.songs);
        seed_track_favorites(*playlist_songs_, favorites_);
        publish_playlist_songs();
        view.set_loading(false);
        view.set_complete(true);
        attach_covers(playlist_songs_, 0, generation);
        return;
    }

    playlist_sort_->active = false;
    playlist_songs_ = songs_model({});
    publish_playlist_songs();
    view.set_loading(true);
    view.set_complete(false);
    fetch_page(playlist_id, generation, {}, playlist_songs_, std::make_shared<std::vector<Song>>());
}

void LibraryController::publish_playlist_songs()
{
    playlist_sorted_ = std::make_shared<slint::SortModel<Song>>(
        playlist_songs_, song_comparator(playlist_sort_));

    int video_count = 0;
    for (std::size_t row = 0; row < playlist_songs_->row_count(); ++row)
        video_count += playlist_songs_->row_data(row)->track.is_video;

    auto &view = window_->global<PlaylistView>();
    view.set_songs(playlist_sorted_);
    view.set_video_count(video_count);
    view.set_sort_column(playlist_sort_->column);
    view.set_sort_ascending(playlist_sort_->ascending);
}

void LibraryController::fetch_page(std::string playlist_id, std::uint64_t generation,
                                   std::string cursor,
                                   std::shared_ptr<slint::VectorModel<Song>> model,
                                   std::shared_ptr<std::vector<Song>> accumulated)
{
    tidal::Params params = {
        {"include",
         "items, items.artists, items.albums, items.albums.coverArt, items.thumbnailArt"},
        {"replaceMedia", "items"},
    };
    if (!cursor.empty())
        params.emplace_back("page[cursor]", std::move(cursor));

    client_.get_json<tidal::PlaylistItemsPage>(
        tidal::routes::playlist_items(playlist_id), std::move(params), tidal::parse_playlist_items,
        [this, playlist_id, generation, model, accumulated](tidal::PlaylistItemsPage page) mutable {
            if (generation != request_generation_)
                return;

            const std::size_t first_row = model->row_count();
            auto &view = window_->global<PlaylistView>();
            int video_count = view.get_video_count();
            if (accumulated && first_row + page.tracks.size() > max_cached_rows)
                accumulated.reset();
            for (const auto &track : page.tracks) {
                video_count += track.is_video;
                Song song = to_song(track);
                song.order = static_cast<int>(model->row_count());
                if (accumulated)
                    accumulated->push_back(song);

                const auto kind = track.is_video ? tidal::fav_kind::video : tidal::fav_kind::track;
                song.is_favorite = favorites_.is_favorite(kind, std::to_string(track.id));
                model->push_back(song);
            }
            attach_covers(model, first_row, generation);

            view.set_video_count(video_count);
            view.set_loading(false);

            if (!page.next_cursor.empty()) {
                fetch_page(playlist_id, generation, std::move(page.next_cursor), model, accumulated);
                return;
            }

            playlist_sort_->active = true;
            if (playlist_sorted_)
                playlist_sorted_->reset();
            view.set_complete(true);
            if (accumulated)
                cache_items(playlist_id, std::move(*accumulated), current_items_modified_at_);
        },
        [this, generation, model](tidal::Error error) {
            if (generation != request_generation_)
                return;

            auto &view = window_->global<PlaylistView>();
            view.set_loading(false);
            view.set_complete(true);
            playlist_sort_->active = true;
            if (playlist_sorted_)
                playlist_sorted_->reset();
            if (model->row_count() > 0)
                return;

            view.set_error(ui_error(window_, error.message,
                         window_->global<UiMessages>().invoke_could_not_load_playlist()));
        });
}

void LibraryController::cache_items(const std::string &playlist_id, std::vector<Song> songs,
                                    std::optional<std::int64_t> modified_at)
{
    items_cache_.insert_or_assign(playlist_id,
                                  CachedItems{std::move(songs), modified_at, ++cache_clock_});
    std::size_t total_rows = 0;
    for (const auto &[id, cached] : items_cache_)
        total_rows += cached.songs.size();

    while (items_cache_.size() > max_cached_playlists || total_rows > max_cached_rows) {
        const auto oldest = std::min_element(
            items_cache_.begin(), items_cache_.end(),
            [](const auto &left, const auto &right) {
                return left.second.last_used < right.second.last_used;
            });
        total_rows -= oldest->second.songs.size();
        items_cache_.erase(oldest);
    }
}

void LibraryController::attach_covers(const std::shared_ptr<slint::VectorModel<Song>> &model,
                                      std::size_t first_row, std::uint64_t generation)
{
    attach_song_covers(covers_, model, first_row,
                       [this, weak = std::weak_ptr{model}, generation](std::size_t index,
                                                                       const Song &) {
                           return [this, weak, index, generation](slint::Image image) {
                               if (generation != request_generation_)
                                   return;
                               if (const auto rows = weak.lock()) {
                                   auto row = rows->row_data(index).value();
                                   row.cover = std::move(image);
                                   rows->set_row_data(index, row);
                               }
                           };
                       });
}

void LibraryController::clear()
{
    ++request_generation_;
    ++library_generation_;
    ++card_songs_generation_;
    items_cache_.clear();
    current_items_modified_at_.reset();
    collection_ = {};
    playlist_refs_.reset();
    folder_refs_.reset();
    user_id_.clear();
    user_id_loading_ = false;
    current_owner_id_.clear();
    current_collaborator_ids_.clear();
    *playlist_sort_ = SongSortState{collator_};
    playlist_songs_.reset();
    playlist_sorted_.reset();

    auto &library = window_->global<Library>();
    library.set_user_id(slint::SharedString{});
    library.set_playlists(
        std::make_shared<slint::VectorModel<PlaylistRef>>(std::vector<PlaylistRef>{}));
    library.set_folders(
        std::make_shared<slint::VectorModel<FolderRef>>(std::vector<FolderRef>{}));
    library.set_loading(false);
    library.set_error(slint::SharedString{});

    auto &view = window_->global<PlaylistView>();
    view.invoke_clear();
    view.set_sort_column(SongSort::None);
    view.set_sort_ascending(true);
}

slint::Image LibraryController::playlist_cover(const std::string &playlist_id) const
{
    const auto found = std::find_if(collection_.playlists.begin(), collection_.playlists.end(),
                                    [&](const tidal::Playlist &playlist) { return playlist.id == playlist_id; });
    if (found == collection_.playlists.end())
        return slint::Image{};
    return covers_.get(tidal::cover_url(found->cover, 160));
}

void LibraryController::update_playlist(const tidal::Playlist &playlist)
{
    auto &view = window_->global<PlaylistView>();
    if (std::string_view(view.get_playlist_id()) == playlist.id) {
        view.set_title(slint::SharedString{playlist.title});
        view.set_description(slint::SharedString{playlist.description});
        view.set_is_public(playlist.access_type == "PUBLIC");
    }
    refresh();
}

void LibraryController::set_track_favorite(int track_id, bool favorite)
{
    if (playlist_songs_)
        apply_track_favorite(*playlist_songs_, track_id, favorite);
}

void LibraryController::set_video_favorite(int track_id, bool favorite)
{
    if (playlist_songs_)
        apply_track_favorite(*playlist_songs_, track_id, favorite, true);
}

void LibraryController::set_playlist_favorite(const std::string &playlist_id, bool favorite)
{
    auto &view = window_->global<PlaylistView>();
    if (std::string_view{view.get_playlist_id()} == playlist_id)
        view.set_is_favorite(favorite);
}

void LibraryController::refresh_favorites(tidal::fav_kind kind)
{
    if (kind == tidal::fav_kind::playlist) {
        auto &view = window_->global<PlaylistView>();
        const auto playlist_id = view.get_playlist_id();
        if (!playlist_id.empty())
            view.set_is_favorite(favorites_.is_favorite(kind, playlist_id));
    } else if (playlist_songs_) {
        seed_track_favorites(*playlist_songs_, favorites_, kind);
    }
}

void LibraryController::sort_tracks(SongSort column, bool ascending)
{
    playlist_sort_->column = column;
    playlist_sort_->ascending = ascending;

    auto &view = window_->global<PlaylistView>();
    view.set_sort_column(column);
    view.set_sort_ascending(ascending);

    if (playlist_sorted_)
        playlist_sorted_->reset();
}

} // namespace slidal
