#include "video_frame.h"
#include "video_playback.h"
#include "playback_error.h"
#include "controllers/ui_error.h"

#include "controllers/song_rows.h"
#include "controllers/ui_dispatch.h"
#include "core/tidal/json.h"
#include "core/tidal/json_api.h"
#include "core/tidal/playback.h"
#include "core/tidal/radio.h"
#include "core/tidal/routes.h"
#include "core/tidal/url_policy.h"
#include "core/video/video_engine.h"
#include <charconv>
#include <cmath>
#include <cstring>

namespace slidal
{
namespace
{
constexpr int k_preview_cover_size = 1280;
constexpr std::uint32_t k_pip_display_width = 160;
constexpr std::uint32_t k_pip_display_height = 90;
constexpr auto k_pip_frame_interval = std::chrono::milliseconds(80);

std::optional<long> video_quality_target_for(VideoQualityTier quality)
{
    switch (quality) {
    case VideoQualityTier::medium:
        return 3125000L;
    case VideoQualityTier::data_saver:
        return 1565000L;
    case VideoQualityTier::best:
        break;
    }
    return std::nullopt;
}

}

int VideoPlayback::video_numeric_id(std::string_view id)
{
    int value = 0;
    const auto result = std::from_chars(id.data(), id.data() + id.size(), value);
    return result.ec == std::errc{} ? value : 0;
}

void VideoPlayback::start(std::string video_id, const Track &track, PlaybackStart start, float gain,
                          bool metadata_required)
{
    const auto generation = ++generation_;
    requested_ = start.autoplay;
    ended_ = false;
    gain_ = gain;
    metadata_required_ = metadata_required;
    pending_seek_ = start.position_ms ? std::optional{start.position_ms} : std::nullopt;
    video_loading_ = true;
    video_seek_deadline_.reset();
    video_frame_timer_.stop();
    video_engine_.unload();
    video_engine_.set_on_ended([this, generation] {
        dispatch_to_ui([this, generation] {
            if (video_active_ && generation_ == generation) {
                ended_ = true;
                requested_ = false;
                events_.finished();
            }
        });
    });

    last_pip_frame_ = {};
    video_active_ = true;

    current_video_id_ = video_id;

    auto &player = window_->global<Player>();
    if (player.get_video_preview_id() == video_numeric_id(current_video_id_))
        clear_preview();
    player.set_is_video(true);
    player.set_video_chrome_hidden(false);
    player.set_video_frame(slint::Image());
    player.set_video_error(slint::SharedString{});
    player.set_quality_label(slint::SharedString{});
    player.set_is_playing(false);
    events_.metadata(track);
    if (!settings_.get().audio_output.empty() && settings_.get().bit_perfect && settings_.get().bit_perfect_strict &&
        !start.use_processing) {
        end_video({});
        events_.blocked(window_->global<UiMessages>().invoke_bit_perfect_video_blocked());
        return;
    }

    client_.get_raw(
        tidal::routes::video_manifest(video_id), tidal::Params{{"uriScheme", "HTTPS"}, {"usage", "PLAYBACK"}},
        [this, generation, video_id](std::string body) { on_video_manifest(video_id, std::move(body), generation); },
        [this, generation](tidal::Error error) {
            if (generation_ == generation)
                fail(window_->global<UiMessages>().invoke_couldnt_reach_the_video_stream(),
                     playback_failure_kind(error));
        });

    fetch_video_info(video_id, generation_);
}

void VideoPlayback::show_video_page(const std::string &video_id)
{
    if (video_active_ && video_id == current_video_id_)
        clear_preview();
    else
        show_preview(video_id);
    window_->global<Navigation>().set_page(NavPage::Video);
}

void VideoPlayback::clear_preview()
{
    auto &player = window_->global<Player>();
    player.set_video_preview_id(0);
    player.set_video_preview_title({});
    player.set_video_preview_cover({});
}

void VideoPlayback::show_preview(const std::string &video_id)
{
    const int preview_id = video_numeric_id(video_id);
    auto &player = window_->global<Player>();
    if (player.get_video_preview_id() == preview_id && !player.get_video_preview_title().empty())
        return;
    clear_preview();
    player.set_video_preview_id(preview_id);
    client_.get_json<tidal::MediaCard>(
        tidal::routes::video(video_id), {{"include", "thumbnailArt"}}, tidal::parse_media_card,
        [this, preview_id](tidal::MediaCard card) {
            auto &player = window_->global<Player>();
            if (player.get_video_preview_id() != preview_id)
                return;
            player.set_video_preview_title(slint::SharedString{card.title});
            const std::string url = tidal::cover_url(card.cover, k_preview_cover_size);
            if (url.empty())
                return;
            player.set_video_preview_cover(covers_.get(url));
            covers_.when_ready(url, [this, preview_id](slint::Image image) {
                auto &player = window_->global<Player>();
                if (player.get_video_preview_id() == preview_id)
                    player.set_video_preview_cover(image);
            });
        },
        [](tidal::Error) {});
}

void VideoPlayback::fetch_video_info(const std::string &video_id, std::uint64_t generation)
{
    client_.get_raw(
        tidal::routes::video(video_id), {{"include", "artists, thumbnailArt"}},
        [this, generation, video_id](std::string body) {
            if (generation_ != generation || video_id != current_video_id_ || !video_active_)
                return;
            simdjson::dom::parser parser;
            simdjson::dom::element root;
            if (parser.parse(body).get(root) != simdjson::SUCCESS) {
                if (metadata_required_)
                    fail(window_->global<UiMessages>().invoke_couldnt_load_this_video());
                return;
            }
            const auto included = tidal::build_included_map(root);
            tidal::Track track;
            track.is_video = true;
            const auto data = tidal::json::field(root, "data");
            if (!data) {
                if (metadata_required_)
                    fail(window_->global<UiMessages>().invoke_couldnt_load_this_video());
                return;
            }
            track.id = video_numeric_id(video_id);
            if (const auto attributes = tidal::json::field(*data, "attributes")) {
                track.title = tidal::json::str(*attributes, "title");
                track.duration = tidal::iso_duration_seconds(tidal::json::str(*attributes, "duration"));
            }
            track.cover = tidal::artwork_files(*data, "thumbnailArt", included);
            if (const auto artist_refs = tidal::json::field(*data, "relationships")) {
                if (const auto entries = tidal::json::field(*artist_refs, "artists")) {
                    if (const auto refs = tidal::json::array(*entries, "data")) {
                        for (auto ref : *refs) {
                            const auto artist =
                                tidal::resolve(included, tidal::json::str(ref, "type"), tidal::json::str(ref, "id"));
                            if (!artist)
                                continue;
                            if (const auto artist_attributes = tidal::json::field(*artist, "attributes")) {
                                tidal::TrackArtist artist_entry;
                                artist_entry.id = video_numeric_id(tidal::json::str(*artist, "id"));
                                artist_entry.name = tidal::json::str(*artist_attributes, "name");
                                if (!artist_entry.name.empty())
                                    track.artists.push_back(std::move(artist_entry));
                            }
                        }
                    }
                }
            }
            events_.metadata(to_track(track));
        },
        [this, generation](tidal::Error) {
            if (generation_ == generation && metadata_required_)
                fail(window_->global<UiMessages>().invoke_couldnt_load_this_video());
        });

    const tidal::Route thumbnail_route{tidal::routes::openapi_base,
                                       "videos/" + video_id + "/relationships/thumbnailArt",
                                       tidal::routes::jsonapi_accept, true};
    client_.get_raw(
        thumbnail_route, {{"include", "thumbnailArt"}},
        [this, generation, video_id](std::string body) {
            if (generation_ != generation || video_id != current_video_id_)
                return;
            simdjson::dom::parser parser;
            simdjson::dom::element root;
            if (parser.parse(body).get(root) != simdjson::SUCCESS)
                return;
            std::vector<tidal::ArtworkFile> files;
            const auto data = tidal::json::array(root, "data");
            if (!data || data->size() == 0)
                return;
            if (const auto attributes = tidal::json::field((*data).at(0), "attributes")) {
                if (const auto entries = tidal::json::array(*attributes, "files")) {
                    for (auto entry : *entries) {
                        tidal::ArtworkFile file;
                        file.href = tidal::json::str(entry, "href");
                        if (file.href.empty())
                            continue;
                        if (const auto meta = tidal::json::field(entry, "meta"))
                            file.width = static_cast<int>(tidal::json::integer(*meta, "width"));
                        files.push_back(std::move(file));
                    }
                }
            }
            const std::string thumb = tidal::cover_url(files, 640);
            if (thumb.empty())
                return;
            window_->global<Player>().set_cover(covers_.get(thumb));
            covers_.when_ready(thumb, [this, generation](slint::Image image) {
                if (generation_ == generation)
                    window_->global<Player>().set_cover(image);
            });
            covers_.when_path_ready(thumb, [this, generation](const std::string &path) {
                if (generation_ == generation)
                    events_.thumbnail(path);
            });
        },
        [](tidal::Error) {});
}

void VideoPlayback::on_video_manifest(const std::string &video_id, std::string body, std::uint64_t generation)
{
    if (generation_ != generation || video_id != current_video_id_ || !video_active_)
        return;

    const auto manifest = tidal::parse_video_manifest(body);
    if (!manifest) {
        fail(window_->global<UiMessages>().invoke_video_unavailable());
        return;
    }
    if (manifest->encrypted) {
        fail(window_->global<UiMessages>().invoke_video_protected());
        return;
    }

    const std::string master_url = manifest->url;
    client_.get_raw(
        tidal::Route{"", master_url, "*/*", false}, {},
        [this, generation, video_id, master_url](std::string master) {
            if (generation_ != generation || video_id != current_video_id_ || !video_active_)
                return;
            const auto variant =
                tidal::pick_hls_variant(master, video_quality_target_for(settings_.get().video_quality));
            std::string stream_url = master_url;
            if (variant) {
                stream_url = variant->starts_with("https://") || variant->starts_with("http://")
                                 ? *variant
                                 : tidal::resolve_media_url(master_url, *variant).value_or(*variant);
            }
            const bool needs_seek = pending_seek_.has_value();
            if (!video_engine_.load(stream_url, requested_ && !needs_seek)) {
                fail(ui_error(window_, video_engine_.error(),
                              window_->global<UiMessages>().invoke_couldnt_load_this_video()));
                return;
            }
            video_loading_ = needs_seek;
            if (needs_seek)
                video_seek_deadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(8);
            video_engine_.set_volume(gain_);
            video_frame_timer_.start(slint::TimerMode::Repeated, std::chrono::milliseconds(33),
                                     [this] { apply_video_frame(); });
        },
        [this, generation](tidal::Error) {
            if (generation_ == generation)
                fail(window_->global<UiMessages>().invoke_couldnt_reach_the_video_stream());
        });
}

void VideoPlayback::apply_video_frame()
{
    if (!video_active_)
        return;

    const bool on_video_page = window_->global<Navigation>().get_page() == NavPage::Video;
    if (!on_video_page) {
        const auto now = std::chrono::steady_clock::now();
        if (now - last_pip_frame_ < k_pip_frame_interval)
            return;
        last_pip_frame_ = now;
    }

    std::uint32_t display_width = k_pip_display_width;
    std::uint32_t display_height = k_pip_display_height;
    if (on_video_page) {
        const auto &player = window_->global<Player>();
        const float scale = window_->window().scale_factor();
        const auto area_width = static_cast<std::uint32_t>(std::lround(player.get_video_area_width() * scale));
        const auto area_height = static_cast<std::uint32_t>(std::lround(player.get_video_area_height() * scale));
        if (area_width > 0 && area_height > 0) {
            display_width = area_width;
            display_height = area_height;
        } else {
            const auto window_size = window_->window().size();
            display_width = window_size.width;
            display_height = window_size.height;
        }
    }

    auto frame = video_engine_.render_frame(display_width, display_height);
    if (!frame || !frame->rgba || frame->width == 0 || frame->height == 0)
        return;

    auto &player = window_->global<Player>();
    player.set_video_frame(video_frame_image(*frame));
    if (player.get_quality_label().empty())
        player.set_quality_label(slint::SharedString{video_quality_label(frame->source_height)});
}

std::string VideoPlayback::video_quality_label(std::uint32_t height) const
{
    if (height >= 2160)
        return "4K";
    if (height >= 1440)
        return "1440p";
    if (height >= 1080)
        return "1080p";
    if (height >= 720)
        return "720p";
    return std::to_string(height) + "p";
}

void VideoPlayback::end_video(std::string_view error_message)
{
    ++generation_;
    pending_seek_.reset();
    ended_ = false;
    const bool was_active = video_active_;
    video_active_ = false;
    video_loading_ = false;
    video_seek_deadline_.reset();
    video_frame_timer_.stop();
    video_engine_.unload();
    auto &player = window_->global<Player>();
    player.set_is_video(false);
    player.set_video_chrome_hidden(false);
    player.set_video_frame(slint::Image());
    player.set_is_playing(false);
    player.set_progress(0);
    player.set_quality_label(slint::SharedString{});
    if (!error_message.empty()) {
        player.set_video_error(slint::SharedString{error_message});
        window_->global<Notifier>().invoke_show(slint::SharedString{error_message}, NotificationSeverity::Error);
    } else if (was_active) {
        auto &navigation = window_->global<Navigation>();
        if (navigation.get_page() == NavPage::Video && !player.get_has_video_preview() && navigation.get_can_go_back())
            navigation.invoke_back();
    }
}

void VideoPlayback::set_playing(bool play)
{
    requested_ = play;
    if (play && ended_)
        seek(0);
    if (video_loading_)
        return;
    if (play)
        video_engine_.play();
    else
        video_engine_.pause();
}

void VideoPlayback::seek(std::uint64_t target_ms)
{
    ended_ = false;
    if (video_loading_) {
        pending_seek_ = target_ms;
        return;
    }
    if (video_engine_.seek_ms(target_ms))
        return;
    pending_seek_ = target_ms;
    video_loading_ = true;
    video_seek_deadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    video_engine_.pause();
}

void VideoPlayback::tick()
{
    if (video_engine_.failed()) {
        video_frame_timer_.stop();
        fail(ui_error(window_, video_engine_.error(), window_->global<UiMessages>().invoke_couldnt_load_this_video()));
        return;
    }
    if (!pending_seek_ || !video_seek_deadline_)
        return;
    const auto duration = video_engine_.duration_ms();
    if ((*pending_seek_ == 0 || duration != 0) && video_engine_.seek_ms(std::min(*pending_seek_, duration))) {
        pending_seek_.reset();
        video_loading_ = false;
        video_seek_deadline_.reset();
        if (requested_)
            video_engine_.play();
    } else if (std::chrono::steady_clock::now() >= *video_seek_deadline_) {
        fail(window_->global<UiMessages>().invoke_audio_seek_failed());
    }
}

playback::PlaybackStatus VideoPlayback::status() const
{
    using playback::PlaybackState;
    playback::PlaybackStatus result;
    result.requested = requested_;
    if (video_loading_) {
        result.state = PlaybackState::buffering;
        result.position_ms = pending_seek_.value_or(0);
        return result;
    }
    result.duration_ms = video_engine_.duration_ms();
    result.position_ms = ended_ ? result.duration_ms : video_engine_.position_ms();
    const auto state = video_engine_.state();
    result.state = ended_                                        ? PlaybackState::ended
                   : state == video::VideoEngine::State::playing ? PlaybackState::playing
                   : state == video::VideoEngine::State::paused  ? PlaybackState::paused
                                                                 : PlaybackState::idle;
    return result;
}
}
