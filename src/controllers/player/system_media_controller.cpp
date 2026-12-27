#include "system_media_controller.h"
#include "controllers/player_controller.h"
#include "controllers/ui_dispatch.h"
#include <fstream>
#include <cmath>

namespace slidal
{
namespace
{
std::string artist_line(const Track &track)
{
    std::string result;
    for (int i = 0; i < static_cast<int>(track.artists->row_count()); ++i) {
        if (const auto artist = track.artists->row_data(static_cast<std::size_t>(i))) {
            if (!result.empty())
                result += ", ";
            result += std::string{artist->name};
        }
    }
    return result;
}

std::vector<std::byte> file_bytes(const std::string &path)
{
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const std::streamsize size = static_cast<std::streamsize>(file.tellg());
    if (size <= 0)
        return {};
    file.seekg(0, std::ios::beg);
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    file.read(reinterpret_cast<char *>(bytes.data()), size);
    if (!file)
        return {};
    return bytes;
}

}

void SystemMediaController::ensure_media_controls()
{
    if (media_controls_)
        return;
#ifdef _WIN32
    if (!window_->window().win32_hwnd())
        return;
#endif

    media::MediaControlsSink sink;

    sink.play = [this] {
        dispatch_to_ui([this] { player_.play(); });
    };
    sink.pause = [this] {
        dispatch_to_ui([this] { player_.pause(); });
    };
    sink.toggle = [this] {
        dispatch_to_ui([this] { player_.toggle_playback(); });
    };
    sink.next = [this] {
        dispatch_to_ui([this] { player_.skip_forward(); });
    };
    sink.previous = [this] {
        dispatch_to_ui([this] { player_.go_back(); });
    };
    sink.seek_ms = [this](std::int64_t position, std::uint64_t track_token) {
        dispatch_to_ui([this, position, track_token] {
            if (position < 0 || (track_token && track_token != player_.playback_generation()))
                return;
            player_.seek_playback(static_cast<std::uint64_t>(position));
        });
    };

#ifdef _WIN32
    media_controls_ = media::MediaControls::create(window_->window().win32_hwnd(), sink);
#elif defined(__linux__)

    sink.stop = [this] {
        dispatch_to_ui([this] { player_.stop(); });
    };
    sink.volume = [this](double level) {
        dispatch_to_ui([this, level] {
            if (!player_.volume_available())
                return;
            player_.set_player_volume(static_cast<int>(std::lround(level * 100)), true);
        });
    };
    media_controls_ = media::MediaControls::create(nullptr, sink);
    if (media_controls_)
        media_controls_->set_volume(player_.volume_level());
#endif
}

void SystemMediaController::update_media_metadata(const Track &track)
{
    ensure_media_controls();
    media_metadata_.title = std::string{window_->global<Player>().get_title_line()};
    media_metadata_.artist = artist_line(track);
    media_metadata_.album = std::string{track.album};
    media_metadata_.duration_ms = static_cast<std::uint64_t>(track.duration) * 1000;
    media_metadata_.track_token = track.id ? player_.playback_generation() : 0;
    media_metadata_.art_url = std::string{track.cover_url};
    media_metadata_.thumbnail.clear();
    if (media_controls_)
        media_controls_->set_metadata(media_metadata_);
    media_status_.reset();
}

void SystemMediaController::push_media_metadata(std::vector<std::byte> thumbnail)
{
    if (!media_controls_)
        return;
    media_metadata_.thumbnail = std::move(thumbnail);
    media_controls_->set_metadata(media_metadata_);
}

void SystemMediaController::update(const playback::PlaybackStatus &state)
{
    if (!media_controls_)
        return;
    using media::PlaybackStatus;
    using playback::PlaybackState;
    const auto status =
        state.state == PlaybackState::playing || (state.state == PlaybackState::buffering && state.requested)
            ? PlaybackStatus::playing
        : state.state == PlaybackState::idle || state.state == PlaybackState::failed ? PlaybackStatus::stopped
                                                                                     : PlaybackStatus::paused;
    if (media_status_ == status)
        return;
    media_status_ = status;
    media_controls_->set_status(status);
    position(state);
}

void SystemMediaController::position(const playback::PlaybackStatus &state)
{
    if (media_controls_ && state.state != playback::PlaybackState::buffering)
        media_controls_->set_position(state.position_ms, state.duration_ms);
}

void SystemMediaController::stopped()
{
    media_status_ = media::PlaybackStatus::stopped;
    if (!media_controls_)
        return;
    media_controls_->set_status(*media_status_);
    media_controls_->set_position(0, 0);
}

void SystemMediaController::reset()
{
    stopped();
    media_metadata_ = {};
    if (media_controls_)
        media_controls_->set_metadata(media_metadata_);
    media_status_.reset();
}

void SystemMediaController::thumbnail(const std::string &path)
{
    if (media_controls_)
        push_media_metadata(file_bytes(path));
}

}
