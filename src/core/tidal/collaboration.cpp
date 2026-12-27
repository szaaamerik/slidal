#include "collaboration.h"

#include "../uuid.h"
#include "json.h"
#include "json_api.h"
#include "share_link.h"

#include <algorithm>
#include <chrono>
#include <format>

namespace slidal::tidal
{

namespace
{

PlaylistInvite invite_from(simdjson::dom::element resource)
{
    PlaylistInvite invite;
    invite.id = json::str(resource, "id");
    if (const auto attributes = json::field(resource, "attributes")) {
        invite.code = json::str(*attributes, "code");
        invite.role = json::str(*attributes, "role");
        invite.expires_at = iso_timestamp_seconds(json::str(*attributes, "expiresAt"));
        if (json::field(*attributes, "maxUses"))
            invite.max_uses = static_cast<int>(json::integer(*attributes, "maxUses"));
        invite.use_count = static_cast<int>(json::integer(*attributes, "useCount"));
    }
    return invite;
}

} // namespace

CollaborationError collaboration_error(CollaborationAction action, const Error &error)
{
    if (error.code == "TOO_MANY_COLLABORATORS")
        return CollaborationError::playlist_full;
    if (error.code == "QUOTA_EXCEEDED")
        return CollaborationError::too_many_invites;

    switch (error.status) {
    case 0:
        return error.code.empty() ? CollaborationError::offline : CollaborationError::unknown;
    case 403:
        return CollaborationError::not_allowed;
    case 404:
        if (action == CollaborationAction::join || action == CollaborationAction::open_invite)
            return CollaborationError::invite_unavailable;
        if (action == CollaborationAction::remove_person || action == CollaborationAction::leave)
            return CollaborationError::person_gone;
        return CollaborationError::unknown;
    case 429:
        return CollaborationError::rate_limited;
    default:
        return CollaborationError::unknown;
    }
}

std::string create_invite_body(std::string_view playlist_id, std::string_view expires_at)
{
    return json::emit([&](json::Writer &writer) {
        writer.obj("data", [&](json::Writer &data) {
            data.kv("type", "resourceGrantInvitations");
            data.obj("attributes", [&](json::Writer &attributes) {
                attributes.kv("role", "COLLABORATOR");
                attributes.kv("expiresAt", expires_at);
                attributes.kv("maxUses", k_invite_max_uses);
            });
            data.obj("relationships", [&](json::Writer &relationships) {
                relationships.obj("subject", [&](json::Writer &subject) {
                    subject.obj("data", [&](json::Writer &reference) {
                        reference.kv("type", "playlists");
                        reference.kv("id", playlist_id);
                    });
                });
            });
        });
    });
}

std::string redeem_invite_body(std::string_view invite_id)
{
    return json::emit([&](json::Writer &writer) {
        writer.obj("data", [&](json::Writer &data) {
            data.kv("type", "resourceGrants");
            data.obj("relationships", [&](json::Writer &relationships) {
                relationships.obj("invitation", [&](json::Writer &invitation) {
                    invitation.obj("data", [&](json::Writer &reference) {
                        reference.kv("type", "resourceGrantInvitations");
                        reference.kv("id", invite_id);
                    });
                });
            });
        });
    });
}

std::string remove_collaborator_profile_body(int artist_id)
{
    return json::emit([&](json::Writer &writer) {
        writer.arr("data", [&](json::Writer &data) {
            data.obj_item([&](json::Writer &reference) {
                reference.kv("type", "artists");
                reference.kv("id", std::to_string(artist_id));
            });
        });
    });
}

std::string invite_expiry_iso(int days)
{
    const auto expiry = std::chrono::floor<std::chrono::seconds>(
        std::chrono::system_clock::now() + std::chrono::hours{24 * std::clamp(days, 1, 365)});
    return std::format("{:%Y-%m-%dT%H:%M:%SZ}", expiry);
}

std::string playlist_invite_link(std::string_view playlist_id, std::string_view code)
{
    return "https://tidal.com/playlist/" + std::string{playlist_id} + "/invite?code=" + std::string{code};
}

std::variant<std::string, CollaborationError> parse_invite_code(std::string_view text)
{
    constexpr std::string_view whitespace = " \t\r\n";
    const auto first = text.find_first_not_of(whitespace);
    if (first == std::string_view::npos)
        return CollaborationError::enter_invite;
    text = text.substr(first, text.find_last_not_of(whitespace) - first + 1);

    if (is_uuid(text))
        return std::string{text};

    constexpr std::string_view code_prefix = "code=";
    if (const auto prefix = text.find(code_prefix); prefix != std::string_view::npos) {
        const auto code = text.substr(prefix + code_prefix.size(), uuid_text_length);
        if (is_uuid(code))
            return std::string{code};
    }

    return parse_share_link(text) ? CollaborationError::not_an_invite : CollaborationError::invite_unavailable;
}

std::optional<PlaylistInvite> parse_created_invite(simdjson::dom::element root)
{
    const auto data = json::field(root, "data");
    if (!data)
        return std::nullopt;
    auto invite = invite_from(*data);
    if (invite.id.empty() || invite.code.empty())
        return std::nullopt;
    return invite;
}

std::optional<PlaylistInvitePage> parse_invite_page(simdjson::dom::element root)
{
    const auto data = json::array(root, "data");
    if (!data)
        return std::nullopt;

    PlaylistInvitePage page;
    page.next_cursor = next_page_cursor(root);
    for (auto resource : *data) {
        auto invite = invite_from(resource);
        if (!invite.id.empty() && !invite.code.empty() && invite.role == "COLLABORATOR")
            page.invites.push_back(std::move(invite));
    }
    return page;
}

std::optional<PlaylistInvitePreview> parse_invite_preview(simdjson::dom::element root)
{
    const auto data = json::array(root, "data");
    if (!data)
        return std::nullopt;

    PlaylistInvitePreview preview;
    const auto resource = json::first(*data);
    if (!resource)
        return preview;

    const IncludedMap included = build_included_map(root);
    const auto playlist = relationship_first(*resource, "subject", included);
    if (!playlist || json::str(*playlist, "type") != "playlists")
        return preview;

    preview.invite = invite_from(*resource);
    preview.playlist = Playlist::from_v2(*playlist, included);
    preview.playlist.owner_id = relationship_reference_id(*resource, "owners");
    if (const auto owner = relationship_first(*resource, "owners", included)) {
        if (const auto profile = relationship_first(*owner, "artist", included)) {
            if (const auto attributes = json::field(*profile, "attributes"))
                preview.playlist.owner_name = json::str(*attributes, "name");
            preview.playlist.owner_photo = artwork_files(*profile, "profileArt", included);
        }
    }
    return preview;
}

std::optional<CollaboratorGrantPage> parse_grant_page(simdjson::dom::element root)
{
    const auto data = json::array(root, "data");
    if (!data)
        return std::nullopt;

    CollaboratorGrantPage page;
    page.next_cursor = next_page_cursor(root);
    for (auto resource : *data) {
        CollaboratorGrant grant;
        grant.id = json::str(resource, "id");
        if (const auto relationships = json::field(resource, "relationships")) {
            if (const auto grantee = json::field(*relationships, "grantee")) {
                if (const auto reference = json::field(*grantee, "data"))
                    grant.user_id = json::str(*reference, "id");
            }
        }
        if (!grant.id.empty())
            page.grants.push_back(std::move(grant));
    }
    return page;
}

} // namespace slidal::tidal
