#include "collaboration_controller.h"

#include "controllers/cover_loader.h"
#include "controllers/song_rows.h"
#include "controllers/ui_error.h"
#include "core/text_initials.h"
#include "core/tidal/routes.h"

#include <algorithm>
#include <chrono>
#include <optional>
#include <utility>
#include <variant>

namespace slidal
{

namespace
{

using tidal::CollaborationAction;
using tidal::CollaborationError;

constexpr int k_avatar_size = 80;
constexpr int k_preview_cover_size = 160;

std::optional<bool> parse_ok(simdjson::dom::element)
{
    return true;
}

std::int64_t now_seconds()
{
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

slint::SharedString initials_of(std::string_view name)
{
    const std::string initials = text_initials(name);
    return initials.empty() ? slint::SharedString{"?"} : slint::SharedString{initials};
}

InviteRef invite_row(const tidal::PlaylistInvite &invite, std::string_view playlist_id)
{
    return InviteRef{
        slint::SharedString{invite.id},
        slint::SharedString{tidal::playlist_invite_link(playlist_id, invite.code)},
        invite.use_count,
        invite.max_uses.value_or(0),
        slint::SharedString{format_added_date(invite.expires_at)},
    };
}

} // namespace

CollaborationController::CollaborationController(tidal::TidalClient &client, CoverLoader &covers,
                                                 slint::ComponentHandle<AppWindow> window)
    : client_(client), covers_(covers), window_(std::move(window)),
      people_(std::make_shared<slint::VectorModel<CollaboratorRef>>()),
      invites_(std::make_shared<slint::VectorModel<InviteRef>>())
{
    auto &state = window_->global<Collaboration>();
    state.set_people(people_);
    state.set_invites(invites_);
    state.on_opened([this] {
        if (window_->global<PlaylistView>().get_is_owned())
            load_invites();
    });
    state.on_retry_invites([this] { load_invites(); });
    state.on_retry_people([this] {
        if (!playlist_.collaborators_cursor.empty())
            fetch_people_page(playlist_.collaborators_cursor);
    });
    state.on_create_invite([this] { create_invite(); });
    state.on_turn_off_invite([this](const slint::SharedString &id) { turn_off_invite(std::string{id}); });
    state.on_remove_person([this](const slint::SharedString &id, const slint::SharedString &name) {
        ask_to_remove(std::string{id}, name);
    });
    state.on_leave([this] { ask_to_leave(); });

    auto &dialog = window_->global<JoinPlaylistDialog>();
    dialog.on_open_requested([this] { open_join_dialog(); });
    dialog.on_look_up([this](const slint::SharedString &text) { look_up_invite(text); });
    dialog.on_join([this] { join(); });
    dialog.on_canceled([this] { reset_join_dialog(); });
    dialog.on_open_joined([this] {
        const slint::SharedString id{join_playlist_id_};
        reset_join_dialog();
        window_->global<Navigation>().invoke_open_playlist(id);
    });
}

void CollaborationController::set_on_membership_changed(std::function<void()> listener)
{
    on_membership_changed_ = std::move(listener);
}

void CollaborationController::set_user_id(std::string_view user_id)
{
    if (user_id_ == user_id)
        return;
    user_id_ = user_id;
    for (std::size_t row = 0; row < people_->row_count(); ++row) {
        auto person = people_->row_data(row).value();
        person.is_you = !user_id_.empty() && std::string_view(person.id) == user_id_;
        people_->set_row_data(row, person);
    }
    refresh_membership();
}

void CollaborationController::select(std::string_view playlist_id)
{
    ++people_generation_;
    ++invites_generation_;
    playlist_id_ = playlist_id;
    playlist_ = {};
    people_->clear();
    invites_->clear();

    auto &state = window_->global<Collaboration>();
    state.set_people_loading(false);
    state.set_people_error(false);
    state.set_invites_loading(false);
    state.set_creating(false);
    state.set_pending_invite(slint::SharedString{});
    state.set_error(slint::SharedString{});
    refresh_membership();
}

void CollaborationController::show(const tidal::Playlist &playlist)
{
    if (!playlist.collaborators_visible || playlist.id != playlist_id_)
        return;

    ++people_generation_;
    playlist_ = playlist;
    window_->global<Collaboration>().set_people_error(false);
    publish_people();
    if (playlist_.collaborators_cursor.empty())
        window_->global<Collaboration>().set_people_loading(false);
    else
        fetch_people_page(playlist_.collaborators_cursor);
}

void CollaborationController::show_unverified()
{
    notify(window_->global<UiMessages>().invoke_could_not_check_playlist_access(), NotificationSeverity::Warning);
}

void CollaborationController::publish_people()
{
    people_->clear();
    if (!playlist_.owner_id.empty() || !playlist_.owner_name.empty())
        append_person({playlist_.owner_id, playlist_.owner_name, playlist_.owner_artist_id, playlist_.owner_photo},
                      true);
    for (const auto &person : playlist_.collaborators)
        append_person(person, false);
    refresh_membership();
}

void CollaborationController::append_person(const tidal::PlaylistCollaborator &person, bool is_owner)
{
    const slint::SharedString name = person.name.empty() ? window_->global<UiMessages>().invoke_unnamed_person()
                                                         : slint::SharedString{person.name};
    const std::string url = tidal::cover_url(person.photo, k_avatar_size);
    auto photo = url.empty() ? slint::Image{} : covers_.get(url);
    const bool needs_photo = !url.empty() && photo.size().width == 0;
    const auto row = people_->row_count();

    people_->push_back(CollaboratorRef{
        slint::SharedString{person.id},
        person.artist_id,
        name,
        initials_of(name),
        std::move(photo),
        is_owner,
        !user_id_.empty() && person.id == user_id_,
    });

    if (needs_photo) {
        covers_.when_ready(url, [this, generation = people_generation_, id = person.id, is_owner](slint::Image image) {
            if (generation != people_generation_)
                return;
            for (std::size_t index = 0; index < people_->row_count(); ++index) {
                auto person = people_->row_data(index).value();
                if (std::string_view(person.id) != id || person.is_owner != is_owner)
                    continue;
                person.photo = std::move(image);
                people_->set_row_data(index, person);
                return;
            }
        });
    }
}

void CollaborationController::refresh_membership()
{
    int collaborators = 0;
    bool is_member = false;
    for (std::size_t row = 0; row < people_->row_count(); ++row) {
        const auto person = people_->row_data(row).value();
        collaborators += !person.is_owner;
        is_member = is_member || (person.is_you && !person.is_owner);
    }
    window_->global<Collaboration>().set_collaborator_count(collaborators);
    window_->global<PlaylistView>().set_is_collaborator(is_member);
}

void CollaborationController::fetch_people_page(std::string cursor)
{
    auto &state = window_->global<Collaboration>();
    state.set_people_loading(true);
    state.set_people_error(false);
    client_.get_json<tidal::PlaylistCollaboratorPage>(
        tidal::routes::playlist_collaborators(playlist_id_),
        {{"include", "collaborators.artist.profileArt"}, {"page[cursor]", std::move(cursor)}},
        tidal::parse_collaborators,
        [this, generation = people_generation_](tidal::PlaylistCollaboratorPage page) {
            if (generation != people_generation_)
                return;
            for (auto &person : page.collaborators) {
                append_person(person, false);
                playlist_.collaborators.push_back(std::move(person));
            }
            refresh_membership();
            playlist_.collaborators_cursor = std::move(page.next_cursor);
            if (playlist_.collaborators_cursor.empty())
                window_->global<Collaboration>().set_people_loading(false);
            else
                fetch_people_page(playlist_.collaborators_cursor);
        },
        [this, generation = people_generation_](const tidal::Error &) {
            if (generation != people_generation_)
                return;
            auto &state = window_->global<Collaboration>();
            state.set_people_loading(false);
            state.set_people_error(true);
        });
}

void CollaborationController::drop_person(const std::string &user_id)
{
    std::erase_if(playlist_.collaborators, [&](const auto &person) { return person.id == user_id; });
    for (std::size_t row = 0; row < people_->row_count(); ++row) {
        const auto person = people_->row_data(row).value();
        if (!person.is_owner && std::string_view(person.id) == user_id) {
            people_->erase(row);
            break;
        }
    }
    refresh_membership();
}

int CollaborationController::collaborator_artist_id(std::string_view user_id) const
{
    const auto person = std::ranges::find(playlist_.collaborators, user_id, &tidal::PlaylistCollaborator::id);
    return person == playlist_.collaborators.end() ? 0 : person->artist_id;
}

void CollaborationController::load_invites()
{
    if (playlist_id_.empty())
        return;
    auto &state = window_->global<Collaboration>();
    state.set_error(slint::SharedString{});
    state.set_invites_failed(false);
    state.set_invites_loading(true);
    fetch_invite_page(++invites_generation_, {}, std::make_shared<slint::VectorModel<InviteRef>>());
}

void CollaborationController::fetch_invite_page(std::uint64_t generation, std::string cursor,
                                                std::shared_ptr<slint::VectorModel<InviteRef>> rows)
{
    tidal::Params params = {{"filter[subject]", "playlists:" + playlist_id_}};
    if (!cursor.empty())
        params.emplace_back("page[cursor]", std::move(cursor));

    client_.get_json<tidal::PlaylistInvitePage>(
        tidal::routes::playlist_invites(), std::move(params), tidal::parse_invite_page,
        [this, generation, rows](tidal::PlaylistInvitePage page) {
            if (generation != invites_generation_)
                return;
            const auto now = now_seconds();
            for (const auto &invite : page.invites)
                if (!invite.expired(now) && !invite.used_up())
                    rows->push_back(invite_row(invite, playlist_id_));

            if (!page.next_cursor.empty()) {
                fetch_invite_page(generation, std::move(page.next_cursor), rows);
                return;
            }
            invites_ = rows;
            auto &state = window_->global<Collaboration>();
            state.set_invites(invites_);
            state.set_invites_loading(false);
        },
        [this, generation](const tidal::Error &error) {
            if (generation != invites_generation_)
                return;
            auto &state = window_->global<Collaboration>();
            state.set_invites_loading(false);
            state.set_invites_failed(true);
            state.set_error(describe(CollaborationAction::load,
                                     tidal::collaboration_error(CollaborationAction::load, error)));
        });
}

void CollaborationController::create_invite()
{
    auto &state = window_->global<Collaboration>();
    if (playlist_id_.empty() || state.get_creating())
        return;
    state.set_creating(true);
    state.set_error(slint::SharedString{});

    client_.mutate_json<tidal::PlaylistInvite>(
        tidal::http_method::post, tidal::routes::playlist_invites(), {},
        tidal::create_invite_body(playlist_id_, tidal::invite_expiry_iso(tidal::k_invite_days)),
        tidal::parse_created_invite,
        [this, playlist_id = playlist_id_](const tidal::PlaylistInvite &invite) {
            if (playlist_id != playlist_id_)
                return;
            auto &state = window_->global<Collaboration>();
            const auto row = invite_row(invite, playlist_id_);
            invites_->insert(0, row);
            state.set_creating(false);
            if (window_->global<LinkClipboard>().invoke_copy(row.link))
                notify(window_->global<UiMessages>().invoke_invite_link_copied(), NotificationSeverity::Success);
        },
        [this, playlist_id = playlist_id_](const tidal::Error &error) {
            if (playlist_id != playlist_id_)
                return;
            auto &state = window_->global<Collaboration>();
            state.set_creating(false);
            state.set_error(describe(CollaborationAction::create_invite,
                                     tidal::collaboration_error(CollaborationAction::create_invite, error)));
        });
}

void CollaborationController::turn_off_invite(std::string invite_id)
{
    auto &state = window_->global<Collaboration>();
    if (invite_id.empty() || !state.get_pending_invite().empty())
        return;
    state.set_pending_invite(slint::SharedString{invite_id});
    state.set_error(slint::SharedString{});

    const auto finish = [this, invite_id, playlist_id = playlist_id_] {
        if (playlist_id == playlist_id_) {
            window_->global<Collaboration>().set_pending_invite(slint::SharedString{});
            drop_invite(invite_id);
        }
        notify(window_->global<UiMessages>().invoke_invite_link_revoked(), NotificationSeverity::Success);
    };
    client_.mutate_json<bool>(
        tidal::http_method::del, tidal::routes::playlist_invite(invite_id), {}, "", parse_ok,
        [finish](bool) { finish(); },
        [this, finish, playlist_id = playlist_id_](const tidal::Error &error) {
            if (error.status == 404) {
                finish();
                return;
            }
            const auto message = describe(CollaborationAction::turn_off_invite,
                                          tidal::collaboration_error(CollaborationAction::turn_off_invite, error));
            if (playlist_id != playlist_id_) {
                notify(message, NotificationSeverity::Error);
                return;
            }
            auto &state = window_->global<Collaboration>();
            state.set_pending_invite(slint::SharedString{});
            state.set_error(message);
        });
}

void CollaborationController::drop_invite(const std::string &invite_id)
{
    for (std::size_t row = 0; row < invites_->row_count(); ++row) {
        if (std::string_view(invites_->row_data(row)->id) == invite_id) {
            invites_->erase(row);
            return;
        }
    }
}

void CollaborationController::ask_to_remove(std::string user_id, slint::SharedString name)
{
    if (user_id.empty() || revoking_)
        return;
    auto &messages = window_->global<UiMessages>();
    auto &confirm = window_->global<ConfirmDialog>();
    const int artist_id = collaborator_artist_id(user_id);
    removal_ = {playlist_id_, std::move(user_id), artist_id, name};
    confirm.set_action(ConfirmAction::RemoveCollaborator);
    confirm.set_title(messages.invoke_remove_person_title(name));
    confirm.set_message(invites_->row_count() > 0 ? messages.invoke_remove_person_with_link_message()
                                            : messages.invoke_remove_person_message());
    confirm.set_confirm_label(messages.invoke_remove());
    confirm.set_destructive(true);
    confirm.set_visible(true);
}

void CollaborationController::ask_to_leave()
{
    if (user_id_.empty() || revoking_)
        return;
    auto &messages = window_->global<UiMessages>();
    auto &confirm = window_->global<ConfirmDialog>();
    const auto title = window_->global<PlaylistView>().get_title();
    removal_ = {playlist_id_, user_id_, collaborator_artist_id(user_id_), title};
    confirm.set_action(ConfirmAction::LeavePlaylist);
    confirm.set_title(messages.invoke_leave_playlist_title(title));
    confirm.set_message(messages.invoke_leave_playlist_message());
    confirm.set_confirm_label(messages.invoke_leave());
    confirm.set_destructive(true);
    confirm.set_visible(true);
}

void CollaborationController::handle_confirm(ConfirmAction action)
{
    if (action == ConfirmAction::RemoveCollaborator)
        revoke_access(CollaborationAction::remove_person);
    else if (action == ConfirmAction::LeavePlaylist)
        revoke_access(CollaborationAction::leave);
}

void CollaborationController::revoke_access(CollaborationAction action)
{
    if (removal_.user_id.empty() || revoking_)
        return;
    revoking_ = true;
    window_->global<Collaboration>().set_revoking_id(slint::SharedString{removal_.user_id});
    find_grant(action, {}, [this, action](const std::string &grant_id) {
        if (grant_id.empty())
            fail_revoke(action, {.status = 404});
        else
            delete_grant(action, grant_id);
    });
}

void CollaborationController::find_grant(CollaborationAction action, std::string cursor,
                                         std::function<void(std::string)> on_searched)
{
    tidal::Params params = {{"filter[subject]", "playlists:" + removal_.playlist_id}, {"include", "grantee"}};
    if (!cursor.empty())
        params.emplace_back("page[cursor]", std::move(cursor));

    client_.get_json<tidal::CollaboratorGrantPage>(
        tidal::routes::collaborator_grants(), std::move(params), tidal::parse_grant_page,
        [this, action, generation = account_generation_, on_searched](tidal::CollaboratorGrantPage page) {
            if (generation != account_generation_)
                return;
            const auto grant = std::ranges::find(page.grants, removal_.user_id, &tidal::CollaboratorGrant::user_id);
            if (grant != page.grants.end())
                on_searched(grant->id);
            else if (!page.next_cursor.empty())
                find_grant(action, std::move(page.next_cursor), on_searched);
            else
                on_searched({});
        },
        [this, action, generation = account_generation_](const tidal::Error &error) {
            if (generation == account_generation_)
                fail_revoke(action, error);
        });
}

void CollaborationController::delete_grant(CollaborationAction action, const std::string &grant_id)
{
    client_.mutate_json<bool>(
        tidal::http_method::del, tidal::routes::collaborator_grant(grant_id), {}, "", parse_ok,
        [this, action, generation = account_generation_](bool) {
            if (generation == account_generation_)
                finish_revoke(action);
        },
        [this, action, generation = account_generation_](const tidal::Error &error) {
            if (generation != account_generation_)
                return;
            const bool refused = error.status >= 400 && error.status != 429;
            if (refused && removal_.artist_id != 0)
                remove_profile(action, error);
            else
                fail_revoke(action, error);
        });
}

void CollaborationController::remove_profile(CollaborationAction action, const tidal::Error &refusal)
{
    client_.mutate_json<bool>(
        tidal::http_method::del, tidal::routes::playlist_collaborator_profiles(removal_.playlist_id), {},
        tidal::remove_collaborator_profile_body(removal_.artist_id), parse_ok,
        [this, action, refusal, generation = account_generation_](bool) {
            if (generation != account_generation_)
                return;
            // TIDAL answers 200 here even when nobody was removed, so confirm the grant is gone.
            find_grant(action, {}, [this, action, refusal](const std::string &grant_id) {
                if (grant_id.empty())
                    finish_revoke(action);
                else
                    fail_revoke(action, refusal);
            });
        },
        [this, action, generation = account_generation_](const tidal::Error &error) {
            if (generation == account_generation_)
                fail_revoke(action, error);
        });
}

void CollaborationController::finish_revoke(CollaborationAction action)
{
    const auto removal = std::exchange(removal_, {});
    revoking_ = false;
    window_->global<Collaboration>().set_revoking_id(slint::SharedString{});
    if (removal.playlist_id == playlist_id_)
        drop_person(removal.user_id);

    auto &messages = window_->global<UiMessages>();
    notify(action == CollaborationAction::leave ? messages.invoke_left_playlist(removal.name)
                                                : messages.invoke_removed_person(removal.name),
           NotificationSeverity::Success);
    if (action == CollaborationAction::leave && on_membership_changed_)
        on_membership_changed_();
}

void CollaborationController::fail_revoke(CollaborationAction action, const tidal::Error &error)
{
    const auto reason = tidal::collaboration_error(action, error);
    const auto removal = std::exchange(removal_, {});
    revoking_ = false;
    window_->global<Collaboration>().set_revoking_id(slint::SharedString{});
    if (reason == CollaborationError::person_gone && removal.playlist_id == playlist_id_)
        drop_person(removal.user_id);
    const auto message = describe(action, reason);
    notify(reason == CollaborationError::unknown ? ui_error(window_, error.message, message) : message,
           NotificationSeverity::Error);
}

void CollaborationController::reset_join_dialog()
{
    ++join_generation_;
    join_invite_id_.clear();
    join_playlist_id_.clear();
    auto &dialog = window_->global<JoinPlaylistDialog>();
    dialog.set_visible(false);
    dialog.set_checking(false);
    dialog.set_joining(false);
    dialog.set_has_preview(false);
    dialog.set_already_member(false);
    dialog.set_error(slint::SharedString{});
    dialog.set_code(slint::SharedString{});
    dialog.set_playlist_title(slint::SharedString{});
    dialog.set_cover(slint::Image{});
    dialog.set_owner_photo(slint::Image{});
}

void CollaborationController::open_join_dialog()
{
    reset_join_dialog();
    window_->global<JoinPlaylistDialog>().set_visible(true);
}

void CollaborationController::open_invite(std::string_view code)
{
    open_join_dialog();
    window_->global<JoinPlaylistDialog>().set_code(slint::SharedString{code});
    look_up_invite(code);
}

void CollaborationController::look_up_invite(std::string_view text)
{
    auto &dialog = window_->global<JoinPlaylistDialog>();
    if (dialog.get_checking() || dialog.get_joining())
        return;

    const auto code = tidal::parse_invite_code(text);
    if (const auto *error = std::get_if<CollaborationError>(&code)) {
        fail_join(*error, CollaborationAction::open_invite);
        return;
    }

    dialog.set_checking(true);
    dialog.set_error(slint::SharedString{});
    const auto generation = ++join_generation_;
    client_.get_json<tidal::PlaylistInvitePreview>(
        tidal::routes::playlist_invites(),
        {{"filter[code]", std::get<std::string>(code)}, {"include", "subject.coverArt,owners.artist.profileArt"}},
        tidal::parse_invite_preview,
        [this, generation](tidal::PlaylistInvitePreview preview) {
            if (generation != join_generation_)
                return;
            const auto &invite = preview.invite;
            if (invite.id.empty() || preview.playlist.id.empty() || invite.role != "COLLABORATOR")
                fail_join(CollaborationError::invite_unavailable, CollaborationAction::open_invite);
            else if (!user_id_.empty() && preview.playlist.owner_id == user_id_)
                fail_join(CollaborationError::own_invite, CollaborationAction::open_invite);
            else
                check_membership(std::move(preview), generation);
        },
        [this, generation](const tidal::Error &error) {
            if (generation == join_generation_)
                fail_join(tidal::collaboration_error(CollaborationAction::open_invite, error),
                          CollaborationAction::open_invite);
        });
}

void CollaborationController::check_membership(tidal::PlaylistInvitePreview preview, std::uint64_t generation)
{
    const auto decide = [this, generation, preview = std::move(preview)](bool already_member) {
        if (generation != join_generation_)
            return;
        if (already_member)
            show_preview(preview, true);
        else if (preview.invite.expired(now_seconds()))
            fail_join(CollaborationError::invite_expired, CollaborationAction::open_invite);
        else if (preview.invite.used_up())
            fail_join(CollaborationError::invite_used_up, CollaborationAction::open_invite);
        else
            show_preview(preview, false);
    };
    client_.get_json<tidal::CollaboratorGrantPage>(
        tidal::routes::collaborator_grants(),
        {{"filter[subject]", "playlists:" + preview.playlist.id}, {"filter[grantee]", "users:me"}},
        tidal::parse_grant_page,
        [decide](const tidal::CollaboratorGrantPage &page) { decide(!page.grants.empty()); },
        [decide](const tidal::Error &) { decide(false); });
}

void CollaborationController::show_preview(const tidal::PlaylistInvitePreview &preview, bool already_member)
{
    const auto &playlist = preview.playlist;
    join_invite_id_ = preview.invite.id;
    join_playlist_id_ = playlist.id;

    auto &dialog = window_->global<JoinPlaylistDialog>();
    dialog.set_checking(false);
    dialog.set_already_member(already_member);
    dialog.set_playlist_title(slint::SharedString{playlist.title});
    dialog.set_item_count(playlist.number_of_items);
    dialog.set_owner_name(slint::SharedString{playlist.owner_name});
    dialog.set_owner_initials(initials_of(playlist.owner_name));
    dialog.set_cover(slint::Image{});
    dialog.set_owner_photo(slint::Image{});
    dialog.set_has_preview(true);

    const auto load_image = [this](const std::vector<tidal::ArtworkFile> &files, int size, auto apply) {
        const std::string url = tidal::cover_url(files, size);
        if (url.empty())
            return;
        if (auto image = covers_.get(url); image.size().width > 0) {
            apply(std::move(image));
            return;
        }
        covers_.when_ready(url, [this, generation = join_generation_, apply](slint::Image image) {
            if (generation == join_generation_)
                apply(std::move(image));
        });
    };
    load_image(playlist.cover, k_preview_cover_size, [this](slint::Image image) {
        window_->global<JoinPlaylistDialog>().set_cover(std::move(image));
    });
    load_image(playlist.owner_photo, k_avatar_size, [this](slint::Image image) {
        window_->global<JoinPlaylistDialog>().set_owner_photo(std::move(image));
    });
}

void CollaborationController::join()
{
    auto &dialog = window_->global<JoinPlaylistDialog>();
    if (join_invite_id_.empty() || dialog.get_joining())
        return;
    dialog.set_joining(true);
    dialog.set_error(slint::SharedString{});

    client_.mutate_json<std::string>(
        tidal::http_method::post, tidal::routes::collaborator_grants(), {},
        tidal::redeem_invite_body(join_invite_id_), [](simdjson::dom::element) { return std::optional{std::string{}}; },
        [this, playlist_id = join_playlist_id_, generation = join_generation_](const std::string &) {
            if (generation != join_generation_)
                return;
            reset_join_dialog();
            notify(window_->global<UiMessages>().invoke_joined_playlist(), NotificationSeverity::Success);
            if (on_membership_changed_)
                on_membership_changed_();
            window_->global<Navigation>().invoke_open_playlist(slint::SharedString{playlist_id});
        },
        [this, generation = join_generation_](const tidal::Error &error) {
            if (generation == join_generation_)
                fail_join(tidal::collaboration_error(CollaborationAction::join, error), CollaborationAction::join);
        });
}

void CollaborationController::fail_join(CollaborationError error, CollaborationAction action)
{
    auto &dialog = window_->global<JoinPlaylistDialog>();
    dialog.set_checking(false);
    dialog.set_joining(false);
    dialog.set_error(describe(action, error));
}

slint::SharedString CollaborationController::describe(CollaborationAction action, CollaborationError error) const
{
    auto &messages = window_->global<UiMessages>();
    switch (error) {
    case CollaborationError::offline:
        return messages.invoke_check_connection_and_retry();
    case CollaborationError::enter_invite:
        return messages.invoke_enter_an_invite_link();
    case CollaborationError::not_an_invite:
        return messages.invoke_link_is_not_an_invite();
    case CollaborationError::invite_unavailable:
        return messages.invoke_invite_unavailable();
    case CollaborationError::invite_expired:
        return messages.invoke_invite_expired();
    case CollaborationError::invite_used_up:
        return messages.invoke_invite_used_up();
    case CollaborationError::own_invite:
        return messages.invoke_own_invite();
    case CollaborationError::playlist_full:
        return messages.invoke_playlist_is_full();
    case CollaborationError::too_many_invites:
        return messages.invoke_too_many_invites();
    case CollaborationError::not_allowed:
        return action == CollaborationAction::leave ? messages.invoke_leave_not_allowed()
                                                    : messages.invoke_collaboration_not_allowed();
    case CollaborationError::person_gone:
        return action == CollaborationAction::leave ? messages.invoke_already_left_playlist()
                                                    : messages.invoke_person_already_removed();
    case CollaborationError::rate_limited:
        return messages.invoke_too_many_attempts();
    case CollaborationError::unknown:
        break;
    }

    switch (action) {
    case CollaborationAction::load:
        return messages.invoke_could_not_load_invites();
    case CollaborationAction::create_invite:
        return messages.invoke_could_not_create_invite();
    case CollaborationAction::turn_off_invite:
        return messages.invoke_could_not_revoke_invite();
    case CollaborationAction::open_invite:
        return messages.invoke_could_not_resolve_invite();
    case CollaborationAction::join:
        return messages.invoke_could_not_join_playlist();
    case CollaborationAction::remove_person:
        return messages.invoke_could_not_remove_person();
    case CollaborationAction::leave:
        return messages.invoke_could_not_leave_playlist();
    }
    return {};
}

void CollaborationController::notify(slint::SharedString message, NotificationSeverity severity)
{
    window_->global<Notifier>().invoke_show(message, severity);
}

void CollaborationController::clear()
{
    ++account_generation_;
    revoking_ = false;
    removal_ = {};
    window_->global<Collaboration>().set_revoking_id(slint::SharedString{});
    user_id_.clear();
    select({});
    reset_join_dialog();
}

} // namespace slidal
