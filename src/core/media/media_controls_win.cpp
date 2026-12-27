#include "core/media/media_controls.h"
#include "core/media/taskbar_toolbar_win.h"

#include <windows.h>
#include <systemmediatransportcontrolsinterop.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.h>
#include <winrt/Windows.Storage.Streams.h>

#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

namespace slidal::media
{
namespace
{

using namespace winrt::Windows::Media;
using namespace winrt::Windows::Storage::Streams;
using namespace std::chrono_literals;

class MediaControlsWin : public MediaControls
{
  public:
    MediaControlsWin(HWND window, const MediaControlsSink &sink) : sink_(sink), toolbar_(window, sink)
    {
        const auto factory = winrt::get_activation_factory<SystemMediaTransportControls>();
        const winrt::com_ptr<::ISystemMediaTransportControlsInterop> interop =
            factory.try_as<::ISystemMediaTransportControlsInterop>();
        if (!interop)
            winrt::throw_hresult(E_NOINTERFACE);
        winrt::check_hresult(
            interop->GetForWindow(window, winrt::guid_of<SystemMediaTransportControls>(),
                                  winrt::put_abi(smtc_)));

        smtc_.IsEnabled(true);
        smtc_.IsPlayEnabled(true);
        smtc_.IsPauseEnabled(true);
        smtc_.IsNextEnabled(true);
        smtc_.IsPreviousEnabled(true);
        smtc_.PlaybackRate(1.0f);

        button_token_ = smtc_.ButtonPressed(
            [this](auto &&, SystemMediaTransportControlsButtonPressedEventArgs args) {
                switch (args.Button()) {
                case SystemMediaTransportControlsButton::Play:
                    if (sink_.play)
                        sink_.play();
                    break;
                case SystemMediaTransportControlsButton::Pause:
                case SystemMediaTransportControlsButton::Stop:
                    if (sink_.pause)
                        sink_.pause();
                    break;
                case SystemMediaTransportControlsButton::Next:
                    if (sink_.next)
                        sink_.next();
                    break;
                case SystemMediaTransportControlsButton::Previous:
                    if (sink_.previous)
                        sink_.previous();
                    break;
                default:
                    break;
                }
            });
        seek_token_ = smtc_.PlaybackPositionChangeRequested(
            [this](auto &&, PlaybackPositionChangeRequestedEventArgs args) {
                if (sink_.seek_ms)
                    sink_.seek_ms(std::chrono::duration_cast<std::chrono::milliseconds>(
                                      args.RequestedPlaybackPosition())
                                      .count(), 0);
            });

        thumbnail_worker_ = std::jthread([this](std::stop_token stop) { thumbnail_loop(stop); });
    }

    ~MediaControlsWin() override
    {
        if (!smtc_)
            return;
        smtc_.ButtonPressed(button_token_);
        smtc_.PlaybackPositionChangeRequested(seek_token_);
        smtc_.IsEnabled(false);
    }

    void set_metadata(const MediaMetadata &metadata) override
    {
        auto updater = smtc_.DisplayUpdater();
        updater.Type(MediaPlaybackType::Music);
        const auto music = updater.MusicProperties();
        music.Title(winrt::to_hstring(metadata.title));
        music.Artist(winrt::to_hstring(metadata.artist));
        music.AlbumTitle(winrt::to_hstring(metadata.album));
        updater.Update();

        if (!metadata.thumbnail.empty()) {
            {
                std::lock_guard lock(thumbnail_mutex_);
                pending_thumbnails_.push_back(metadata.thumbnail);
            }
            thumbnail_cv_.notify_one();
        }
    }

    void set_status(PlaybackStatus status) override
    {
        toolbar_.set_playing(status == PlaybackStatus::playing);
        switch (status) {
        case PlaybackStatus::playing:
            smtc_.PlaybackStatus(MediaPlaybackStatus::Playing);
            break;
        case PlaybackStatus::paused:
            smtc_.PlaybackStatus(MediaPlaybackStatus::Paused);
            break;
        case PlaybackStatus::stopped:
            smtc_.PlaybackStatus(MediaPlaybackStatus::Stopped);
            break;
        }
    }

    void set_position(std::uint64_t position_ms, std::uint64_t duration_ms) override
    {
        SystemMediaTransportControlsTimelineProperties timeline;
        timeline.Position(std::chrono::milliseconds(position_ms));
        timeline.MinSeekTime(0ms);
        timeline.MaxSeekTime(std::chrono::milliseconds(duration_ms));
        timeline.EndTime(std::chrono::milliseconds(duration_ms));
        smtc_.UpdateTimelineProperties(timeline);
    }

  private:
    void thumbnail_loop(std::stop_token stop)
    {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        std::unique_lock lock(thumbnail_mutex_);
        while (true) {
            thumbnail_cv_.wait(lock, stop, [&] { return !pending_thumbnails_.empty() || stop.stop_requested(); });
            if (stop.stop_requested())
                break;
            const std::vector<std::byte> bytes = std::move(pending_thumbnails_.front());
            pending_thumbnails_.pop_front();
            lock.unlock();
            try {
                auto stream = InMemoryRandomAccessStream();
                auto writer = DataWriter(stream.GetOutputStreamAt(0));
                const auto *first = reinterpret_cast<const std::uint8_t *>(bytes.data());
                writer.WriteBytes(
                    winrt::array_view<const std::uint8_t>(first, first + bytes.size()));
                writer.StoreAsync().get();
                writer.FlushAsync().get();
                stream.Seek(0);
                auto updater = smtc_.DisplayUpdater();
                updater.Thumbnail(RandomAccessStreamReference::CreateFromStream(stream));
                updater.Update();
            } catch (const winrt::hresult_error &error) {
                OutputDebugStringA(
                    ("slidal: SMTC thumbnail update failed: " + winrt::to_string(error.message()) + "\n")
                        .c_str());
            }
            lock.lock();
        }
        lock.unlock();
        winrt::uninit_apartment();
    }

    MediaControlsSink sink_;
    TaskbarToolbar toolbar_;
    SystemMediaTransportControls smtc_{nullptr};
    winrt::event_token button_token_{};
    winrt::event_token seek_token_{};
    std::deque<std::vector<std::byte>> pending_thumbnails_;
    std::mutex thumbnail_mutex_;
    std::condition_variable_any thumbnail_cv_;
    std::jthread thumbnail_worker_;
};

} // namespace

std::unique_ptr<MediaControls> MediaControls::create(void *native_window, const MediaControlsSink &sink)
{
    try {
        return std::make_unique<MediaControlsWin>(static_cast<HWND>(native_window), sink);
    } catch (...) {
        return nullptr;
    }
}

} // namespace slidal::media
