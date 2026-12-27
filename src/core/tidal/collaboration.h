#pragma once

#include "client.h"
#include "models.h"

#include <simdjson.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace slidal::tidal
{

inline constexpr int k_invite_max_uses = 10;
inline constexpr int k_invite_days = 7;

struct PlaylistInvite {
    std::string id;
    std::string code;
    std::string role;
    std::int64_t expires_at{0};
    std::optional<int> max_uses;
    int use_count{0};

    [[nodiscard]] bool expired(std::int64_t now) const { return expires_at > 0 && expires_at <= now; }
    [[nodiscard]] bool used_up() const { return max_uses && use_count >= *max_uses; }
};

struct PlaylistInvitePage {
    std::vector<PlaylistInvite> invites;
    std::string next_cursor;
};

struct PlaylistInvitePreview {
    PlaylistInvite invite;
    Playlist playlist;
};

struct CollaboratorGrant {
    std::string id;
    std::string user_id;
};

struct CollaboratorGrantPage {
    std::vector<CollaboratorGrant> grants;
    std::string next_cursor;
};

enum class CollaborationAction { load,
                                 create_invite,
                                 turn_off_invite,
                                 open_invite,
                                 join,
                                 remove_person,
                                 leave };

enum class CollaborationError { unknown,
                                offline,
                                enter_invite,
                                not_an_invite,
                                invite_unavailable,
                                invite_expired,
                                invite_used_up,
                                own_invite,
                                playlist_full,
                                too_many_invites,
                                not_allowed,
                                person_gone,
                                rate_limited };

[[nodiscard]] CollaborationError collaboration_error(CollaborationAction action, const Error &error);

[[nodiscard]] std::string create_invite_body(std::string_view playlist_id, std::string_view expires_at);
[[nodiscard]] std::string redeem_invite_body(std::string_view invite_id);
[[nodiscard]] std::string remove_collaborator_profile_body(int artist_id);
[[nodiscard]] std::string invite_expiry_iso(int days);
[[nodiscard]] std::string playlist_invite_link(std::string_view playlist_id, std::string_view code);
[[nodiscard]] std::variant<std::string, CollaborationError> parse_invite_code(std::string_view text);

[[nodiscard]] std::optional<PlaylistInvite> parse_created_invite(simdjson::dom::element root);
[[nodiscard]] std::optional<PlaylistInvitePage> parse_invite_page(simdjson::dom::element root);
[[nodiscard]] std::optional<PlaylistInvitePreview> parse_invite_preview(simdjson::dom::element root);
[[nodiscard]] std::optional<CollaboratorGrantPage> parse_grant_page(simdjson::dom::element root);

} // namespace slidal::tidal
