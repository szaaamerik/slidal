#pragma once

#include "app-window.h"

#include "core/tidal/client.h"
#include "core/tidal/collaboration.h"
#include "core/tidal/models.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace slidal
{

class CoverLoader;

class CollaborationController
{
  public:
    CollaborationController(tidal::TidalClient &client, CoverLoader &covers,
                            slint::ComponentHandle<AppWindow> window);

    void set_on_membership_changed(std::function<void()> listener);
    void select(std::string_view playlist_id);
    void show(const tidal::Playlist &playlist);
    void show_unverified();
    void set_user_id(std::string_view user_id);
    void open_invite(std::string_view code);
    void handle_confirm(ConfirmAction action);
    void clear();

  private:
    void publish_people();
    void append_person(const tidal::PlaylistCollaborator &person, bool is_owner);
    void refresh_membership();
    void fetch_people_page(std::string cursor);
    void drop_person(const std::string &user_id);
    [[nodiscard]] int collaborator_artist_id(std::string_view user_id) const;

    void load_invites();
    void fetch_invite_page(std::uint64_t generation, std::string cursor,
                           std::shared_ptr<slint::VectorModel<InviteRef>> rows);
    void create_invite();
    void turn_off_invite(std::string invite_id);
    void drop_invite(const std::string &invite_id);

    void ask_to_remove(std::string user_id, slint::SharedString name);
    void ask_to_leave();
    void revoke_access(tidal::CollaborationAction action);
    void find_grant(tidal::CollaborationAction action, std::string cursor,
                    std::function<void(std::string)> on_searched);
    void delete_grant(tidal::CollaborationAction action, const std::string &grant_id);
    void remove_profile(tidal::CollaborationAction action, const tidal::Error &refusal);
    void finish_revoke(tidal::CollaborationAction action);
    void fail_revoke(tidal::CollaborationAction action, const tidal::Error &error);

    void open_join_dialog();
    void look_up_invite(std::string_view text);
    void check_membership(tidal::PlaylistInvitePreview preview, std::uint64_t generation);
    void show_preview(const tidal::PlaylistInvitePreview &preview, bool already_member);
    void join();
    void fail_join(tidal::CollaborationError error, tidal::CollaborationAction action);
    void reset_join_dialog();

    [[nodiscard]] slint::SharedString describe(tidal::CollaborationAction action,
                                               tidal::CollaborationError error) const;
    void notify(slint::SharedString message, NotificationSeverity severity);

    struct Removal {
        std::string playlist_id;
        std::string user_id;
        int artist_id{0};
        slint::SharedString name;
    };

    tidal::TidalClient &client_;
    CoverLoader &covers_;
    slint::ComponentHandle<AppWindow> window_;
    std::function<void()> on_membership_changed_;

    std::string user_id_;
    std::string playlist_id_;
    tidal::Playlist playlist_;
    std::uint64_t people_generation_{0};
    std::uint64_t invites_generation_{0};
    std::uint64_t join_generation_{0};
    std::uint64_t account_generation_{0};
    std::shared_ptr<slint::VectorModel<CollaboratorRef>> people_;
    std::shared_ptr<slint::VectorModel<InviteRef>> invites_;

    Removal removal_;
    bool revoking_{false};
    std::string join_invite_id_;
    std::string join_playlist_id_;
};

} // namespace slidal
