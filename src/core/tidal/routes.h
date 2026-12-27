#pragma once

#include "auth.h"
#include "config.h"

#include <chrono>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace slidal::tidal
{

struct Route {
    std::string_view base;
    std::string path;
    std::string_view accept;
    bool authenticated{true};
    std::vector<std::pair<std::string, std::string>> extra_headers;
    std::chrono::seconds fresh_for{0};
};

namespace routes
{

inline constexpr std::string_view openapi_base = "https://openapi.tidal.com/v2/";
inline constexpr std::string_view jsonapi_accept = "application/vnd.api+json";
inline constexpr std::string_view desktop_base = "https://desktop.tidal.com/v1/";
inline constexpr std::string_view stream_user_agent = "TIDAL_NATIVE_PLAYER/WIN/3.1.4.221";

inline constexpr std::chrono::minutes catalog_freshness{15};

inline Route catalog(std::string path)
{
    return {openapi_base, std::move(path), jsonapi_accept, true, {}, catalog_freshness};
}

inline Route playback_info(std::string_view track_id, std::string_view quality)
{
    return {desktop_base,
            "tracks/" + std::string{track_id} + "/playbackinfo",
            "*/*",
            true,
            {{"x-tidal-token", std::string{config::client_id}},
             {"x-tidal-streamingsessionid", generate_uuid()}}};
}

inline Route user_playlists()
{
    return {openapi_base, "userCollectionPlaylists/me/relationships/items", jsonapi_accept, true};
}

inline Route user_tracks()
{
    return {openapi_base, "userCollectionTracks/me/relationships/items", jsonapi_accept, true};
}

inline Route user_videos()
{
    return {openapi_base, "userCollectionVideos/me/relationships/items", jsonapi_accept, true};
}

inline Route user_albums()
{
    return {openapi_base, "userCollectionAlbums/me/relationships/items", jsonapi_accept, true};
}

inline Route user_artists()
{
    return {openapi_base, "userCollectionArtists/me/relationships/items", jsonapi_accept, true};
}

inline Route blocked_artists()
{
    return {openapi_base, "userRecommendationBlocks/me/relationships/artists", jsonapi_accept, true};
}

inline Route contributor_page()
{
    return {desktop_base, "pages/contributor", "application/json", true};
}

inline Route page_data(std::string path)
{
    return {desktop_base, std::move(path), "application/json", true};
}

inline Route user_daily_mixes()
{
    return {openapi_base, "userDailyMixes/me/relationships/items", jsonapi_accept, true};
}

inline Route user_discovery_mixes()
{
    return {openapi_base, "userDiscoveryMixes/me/relationships/items", jsonapi_accept, true};
}

inline Route user_new_release_mixes()
{
    return {openapi_base, "userNewReleaseMixes/me/relationships/items", jsonapi_accept, true};
}

inline Route me_user()
{
    return {openapi_base, "users/me", jsonapi_accept, true};
}

inline Route purchases()
{
    return {openapi_base, "purchases", jsonapi_accept, true};
}

inline Route playlist(std::string_view id)
{
    return {openapi_base, "playlists/" + std::string{id}, jsonapi_accept, true};
}

inline Route playlist_create()
{
    return {openapi_base, "playlists", jsonapi_accept, true};
}

inline Route folder_items(std::string_view id)
{
    return {openapi_base,
            "userCollectionFolders/" + std::string{id} + "/relationships/items",
            jsonapi_accept, true};
}

inline Route folder_create()
{
    return {openapi_base, "userCollectionFolders", jsonapi_accept, true};
}

inline Route folder(std::string_view id)
{
    return {openapi_base, "userCollectionFolders/" + std::string{id}, jsonapi_accept, true};
}

inline Route user_collection_playlists()
{
    return {openapi_base, "userCollectionPlaylists/me", jsonapi_accept, true};
}

inline Route artwork_create()
{
    return {openapi_base, "artworks", jsonapi_accept, true};
}

inline Route artwork(std::string_view id)
{
    return {openapi_base, "artworks/" + std::string{id}, jsonapi_accept, true};
}

inline Route playlist_cover_art(std::string_view id)
{
    return {openapi_base, "playlists/" + std::string{id} + "/relationships/coverArt",
            jsonapi_accept, true};
}

inline Route playlist_items(std::string_view id)
{
    return {openapi_base, "playlists/" + std::string{id} + "/relationships/items", jsonapi_accept,
            true};
}

inline Route playlist_collaborator_profiles(std::string_view id)
{
    return {openapi_base, "playlists/" + std::string{id} + "/relationships/collaboratorProfiles",
            jsonapi_accept, true};
}

inline Route playlist_collaborators(std::string_view id)
{
    return {openapi_base, "playlists/" + std::string{id} + "/relationships/collaborators",
            jsonapi_accept, true};
}

inline Route playlist_invites()
{
    return {openapi_base, "resourceGrantInvitations", jsonapi_accept, true};
}

inline Route playlist_invite(std::string_view id)
{
    return {openapi_base, "resourceGrantInvitations/" + std::string{id}, jsonapi_accept, true};
}

inline Route collaborator_grants()
{
    return {openapi_base, "resourceGrants", jsonapi_accept, true};
}

inline Route collaborator_grant(std::string_view id)
{
    return {openapi_base, "resourceGrants/" + std::string{id}, jsonapi_accept, true};
}

inline Route album(std::string_view id)
{
    return catalog("albums/" + std::string{id});
}

inline Route artist(std::string_view id)
{
    return catalog("artists/" + std::string{id});
}

inline Route artist_tracks(std::string_view id)
{
    return catalog("artists/" + std::string{id} + "/relationships/tracks");
}

inline Route track_credits(std::string_view id)
{
    return {openapi_base, "tracks/" + std::string{id} + "/relationships/credits", jsonapi_accept, true};
}

inline Route album_items(std::string_view id)
{
    return catalog("albums/" + std::string{id} + "/relationships/items");
}

inline Route album_similar(std::string_view id)
{
    return {openapi_base, "albums/" + std::string{id} + "/relationships/similarAlbums",
            jsonapi_accept, true};
}

inline Route artist_albums(std::string_view id)
{
    return {openapi_base, "artists/" + std::string{id} + "/relationships/albums",
            jsonapi_accept, true};
}

inline Route artist_similar(std::string_view id)
{
    return {openapi_base, "artists/" + std::string{id} + "/relationships/similarArtists",
            jsonapi_accept, true};
}

inline Route dynamic_page_modules(std::string_view page_id)
{
    return catalog("dynamicPages/" + std::string{page_id} + "/relationships/modules");
}

inline Route dynamic_module_items(std::string_view module_id)
{
    return catalog("dynamicModules/" + std::string{module_id} + "/relationships/items");
}

inline Route video(std::string_view id)
{
    return {openapi_base, "videos/" + std::string{id}, jsonapi_accept, true};
}

inline Route video_manifest(std::string_view id)
{
    return {openapi_base, "videoManifests/" + std::string{id}, jsonapi_accept, true};
}

inline Route track_lyrics(std::string_view id)
{
    return {openapi_base,
            "tracks/" + std::string{id} + "/relationships/lyrics",
            jsonapi_accept,
            true};
}

inline Route search_results()
{
    return {openapi_base, "searchResults", jsonapi_accept, true};
}

inline Route search_result_tracks(std::string_view id)
{
    return {openapi_base, "searchResults/" + std::string{id} + "/relationships/tracks",
            jsonapi_accept, true};
}

inline Route dynamic_pages()
{
    return catalog("dynamicPages");
}

inline Route dynamic_module(std::string_view module_id)
{
    return {openapi_base, "dynamicModules/" + std::string{module_id}, jsonapi_accept, true};
}

inline Route search_suggestions()
{
    return {openapi_base, "searchSuggestions", jsonapi_accept, true};
}

inline Route search_history_entry(std::string_view id)
{
    return {openapi_base, "searchHistoryEntries/" + std::string{id}, jsonapi_accept, true};
}

inline Route track(std::string_view id)
{
    return {openapi_base, "tracks/" + std::string{id}, jsonapi_accept, true};
}

inline Route tracks()
{
    return {openapi_base, "tracks", jsonapi_accept, true};
}

inline Route track_radio(std::string_view id)
{
    return {openapi_base,
            "tracks/" + std::string{id} + "/relationships/radio",
            jsonapi_accept,
            true};
}

inline Route artist_radio(std::string_view id)
{
    return catalog("artists/" + std::string{id} + "/relationships/radio");
}

} // namespace routes
} // namespace slidal::tidal
