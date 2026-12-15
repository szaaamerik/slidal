#include "video_engine.h"

#include "frame_swizzle.h"

#include <windows.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <dxgi.h>
#include <mfapi.h>
#include <mfmediaengine.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <algorithm>
#include <cmath>
#include <mutex>
#include <thread>
#include <utility>

namespace slidal::video
{

namespace
{

using Microsoft::WRL::ComPtr;

constexpr auto k_pull_interval = std::chrono::milliseconds(8);
constexpr std::uint32_t k_max_render_failures = 50;

class EngineNotify : public IMFMediaEngineNotify
{
  public:
    EngineNotify(std::function<void()> on_ended, std::function<void(std::string)> on_error)
        : on_ended_(std::move(on_ended)), on_error_(std::move(on_error))
    {
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **out) override
    {
        if (!out)
            return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEngineNotify)) {
            *out = static_cast<IMFMediaEngineNotify *>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return ++ref_;
    }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG left = --ref_;
        if (left == 0)
            delete this;
        return left;
    }

    HRESULT STDMETHODCALLTYPE EventNotify(DWORD event, DWORD_PTR param1, DWORD param2) override
    {
        (void)param2;
        if (event == MF_MEDIA_ENGINE_EVENT_ENDED) {
            if (auto on_ended = on_ended_)
                on_ended();
        } else if (event == MF_MEDIA_ENGINE_EVENT_ERROR) {
            const auto code = static_cast<MF_MEDIA_ENGINE_ERR>(param1);
            const char *name = "unknown";
            switch (code) {
            case MF_MEDIA_ENGINE_ERR_ABORTED:
                name = "aborted";
                break;
            case MF_MEDIA_ENGINE_ERR_NETWORK:
                name = "network";
                break;
            case MF_MEDIA_ENGINE_ERR_DECODE:
                name = "decode";
                break;
            case MF_MEDIA_ENGINE_ERR_SRC_NOT_SUPPORTED:
                name = "source not supported";
                break;
            case MF_MEDIA_ENGINE_ERR_ENCRYPTED:
                name = "encrypted";
                break;
            default:
                break;
            }
            if (auto on_error = on_error_)
                on_error_(std::string("Video playback failed: ") + name);
        }
        return S_OK;
    }

  private:
    std::atomic<ULONG> ref_{1};
    std::function<void()> on_ended_;
    std::function<void(std::string)> on_error_;
};

} // namespace

struct VideoEngine::Impl {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IMFDXGIDeviceManager> device_manager;
    ComPtr<IMFMediaEngine> engine;
    ComPtr<ID3D11Texture2D> target;
    ComPtr<ID3D11Texture2D> staging;
    UINT frame_width{0};
    UINT frame_height{0};
    bool pending{false};
    std::uint32_t render_failures{0};
    std::atomic<State> state{State::stopped};
    std::atomic<bool> failed{false};
    std::mutex error_mutex;
    std::string error;
    std::function<void()> on_ended;
    UINT reset_token{0};

    std::mutex control_mutex;
    std::uint32_t desired_width{0};
    std::uint32_t desired_height{0};
    bool mf_started{false};
    std::uint64_t sequence{0};
    std::uint64_t delivered_sequence{0};
    std::shared_ptr<std::vector<unsigned char>> published;
    std::uint32_t pub_width{0};
    std::uint32_t pub_height{0};
    std::uint32_t pub_source_width{0};
    std::uint32_t pub_source_height{0};
    std::vector<std::shared_ptr<std::vector<unsigned char>>> pool;
    std::jthread worker;

    void set_error(std::string message)
    {
        {
            std::lock_guard lock(error_mutex);
            error = std::move(message);
        }
        failed = true;
    }

    // Buffers may only be taken out of the pool while their sole owner is the pool
    // itself, so a buffer being swizzled by the worker or held by the UI is never
    // handed out again.
    [[nodiscard]] std::shared_ptr<std::vector<unsigned char>> acquire_buffer(std::size_t size)
    {
        {
            std::lock_guard lock(control_mutex);
            for (std::size_t i = 0; i < pool.size(); ++i) {
                if (pool[i].use_count() != 1)
                    continue;
                auto buffer = std::move(pool[i]);
                pool.erase(pool.begin() + static_cast<std::ptrdiff_t>(i));
                if (buffer->size() == size)
                    return buffer;
                break;
            }
        }
        return std::make_shared<std::vector<unsigned char>>(size);
    }

    void run_worker(std::stop_token stop)
    {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        while (!stop.stop_requested()) {
            const auto next = std::chrono::steady_clock::now() + k_pull_interval;
            pull_step();
            std::this_thread::sleep_until(next);
        }
        if (SUCCEEDED(com))
            CoUninitialize();
    }

    void pull_step()
    {
        if (!engine || failed)
            return;

        std::uint32_t display_width = 0;
        std::uint32_t display_height = 0;
        {
            std::lock_guard lock(control_mutex);
            display_width = desired_width;
            display_height = desired_height;
        }

        DWORD width = 0;
        DWORD height = 0;
        engine->GetNativeVideoSize(&width, &height);
        if (width == 0 || height == 0)
            return;

        const auto target_size = output_size(width, height, display_width, display_height);
        const UINT output_width = target_size.first;
        const UINT output_height = target_size.second;

        if (pending) {
            D3D11_MAPPED_SUBRESOURCE mapped{};
            const HRESULT hr = context->Map(staging.Get(), 0, D3D11_MAP_READ,
                                            D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
                return;
            pending = false;
            if (SUCCEEDED(hr)) {
                publish_frame(mapped, frame_width, frame_height, width, height);
                context->Unmap(staging.Get(), 0);
                render_failures = 0;
            } else if (++render_failures >= k_max_render_failures) {
                set_error("Video rendering stalled (graphics device failure)");
                return;
            }
        }

        if (!target || output_width != frame_width || output_height != frame_height) {
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = output_width;
            desc.Height = output_height;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_RENDER_TARGET;
            if (FAILED(device->CreateTexture2D(&desc, nullptr, &target))) {
                if (++render_failures >= k_max_render_failures)
                    set_error("Video rendering stalled (graphics device failure)");
                return;
            }
            desc.Usage = D3D11_USAGE_STAGING;
            desc.BindFlags = 0;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(device->CreateTexture2D(&desc, nullptr, &staging))) {
                target.Reset();
                if (++render_failures >= k_max_render_failures)
                    set_error("Video rendering stalled (graphics device failure)");
                return;
            }
            frame_width = output_width;
            frame_height = output_height;
        }

        LONGLONG pts = 0;
        if (engine->OnVideoStreamTick(&pts) == S_OK) {
            const RECT dst{0, 0, static_cast<LONG>(output_width),
                           static_cast<LONG>(output_height)};
            const MFARGB border{0, 0, 0, 255};
            if (SUCCEEDED(
                    engine->TransferVideoFrame(target.Get(), nullptr, &dst, &border))) {
                context->CopyResource(staging.Get(), target.Get());
                context->Flush();
                pending = true;
            }
        }
    }

    void publish_frame(const D3D11_MAPPED_SUBRESOURCE &mapped, UINT width, UINT height,
                       UINT source_width, UINT source_height)
    {
        const std::size_t frame_size =
            static_cast<std::size_t>(width) * height * 4;
        auto buffer = acquire_buffer(frame_size);
        swizzle_rows(static_cast<const unsigned char *>(mapped.pData), mapped.RowPitch,
                     buffer->data(), width, height);

        std::lock_guard lock(control_mutex);
        if (published && published.use_count() == 1 && pool.size() < 3)
            pool.push_back(std::move(published));
        published = std::move(buffer);
        pub_width = width;
        pub_height = height;
        pub_source_width = source_width;
        pub_source_height = source_height;
        ++sequence;
    }
};

VideoEngine::VideoEngine()
    : impl_(std::make_unique<Impl>())
{
}

VideoEngine::~VideoEngine()
{
    unload();
}

void VideoEngine::unload()
{
    if (impl_->worker.joinable()) {
        impl_->worker.request_stop();
        impl_->worker.join();
    }
    if (impl_->engine)
        impl_->engine->Shutdown();
    impl_->engine.Reset();
    impl_->device_manager.Reset();
    impl_->target.Reset();
    impl_->staging.Reset();
    if (impl_->context) {
        impl_->context->ClearState();
        impl_->context->Flush();
    }
    impl_->context.Reset();
    impl_->device.Reset();
    impl_->published.reset();
    impl_->pool.clear();
    impl_->desired_width = 0;
    impl_->desired_height = 0;
    impl_->frame_width = 0;
    impl_->frame_height = 0;
    impl_->pending = false;
    impl_->render_failures = 0;
    impl_->state = State::stopped;
    if (std::exchange(impl_->mf_started, false))
        MFShutdown();
}

bool VideoEngine::load(const std::string &url, bool autoplay)
{
    unload();
    impl_->failed = false;
    {
        std::lock_guard lock(impl_->error_mutex);
        impl_->error.clear();
    }

    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(hr)) {
        impl_->set_error("Media Foundation init failed");
        return false;
    }

    impl_->mf_started = true;

    hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                           D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                           nullptr, 0, D3D11_SDK_VERSION, &impl_->device, nullptr,
                           &impl_->context);
    if (FAILED(hr)) {
        impl_->set_error("Direct3D device creation failed");
        unload();
        return false;
    }
    ComPtr<ID3D11Multithread> multithread;
    if (SUCCEEDED(impl_->context.As(&multithread)))
        multithread->SetMultithreadProtected(TRUE);

    hr = MFCreateDXGIDeviceManager(&impl_->reset_token, &impl_->device_manager);
    if (SUCCEEDED(hr))
        hr = impl_->device_manager->ResetDevice(impl_->device.Get(), impl_->reset_token);
    if (FAILED(hr)) {
        impl_->set_error("DXGI device manager failed");
        unload();
        return false;
    }

    ComPtr<IMFAttributes> attributes;
    hr = MFCreateAttributes(&attributes, 4);
    if (FAILED(hr)) {
        impl_->set_error("Media engine attributes creation failed");
        unload();
        return false;
    }
    attributes->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, impl_->device_manager.Get());
    ComPtr<EngineNotify> notify;
    notify.Attach(new EngineNotify(
        [this] {
            std::function<void()> ended;
            {
                std::lock_guard lock(impl_->error_mutex);
                ended = impl_->on_ended;
            }
            impl_->state = State::stopped;
            if (ended)
                ended();
        },
        [this](std::string message) { impl_->set_error(std::move(message)); }));
    attributes->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, notify.Get());
    attributes->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM);

    ComPtr<IMFMediaEngineClassFactory> factory;
    hr = CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER,
                          IID_PPV_ARGS(&factory));
    if (FAILED(hr) || FAILED(factory->CreateInstance(0, attributes.Get(), &impl_->engine))) {
        impl_->set_error("Media engine creation failed");
        unload();
        return false;
    }

    const std::wstring wide_url(url.begin(), url.end());
    const BSTR source = SysAllocString(wide_url.c_str());
    impl_->engine->SetPreload(MF_MEDIA_ENGINE_PRELOAD_AUTOMATIC);
    hr = impl_->engine->SetSource(source);
    SysFreeString(source);
    if (FAILED(hr)) {
        impl_->set_error("Video source rejected");
        unload();
        return false;
    }

    impl_->state = autoplay ? State::playing : State::paused;
    if (autoplay)
        impl_->engine->Play();
    impl_->worker = std::jthread([impl = impl_.get()](std::stop_token stop) {
        impl->run_worker(stop);
    });
    return true;
}

void VideoEngine::play()
{
    if (impl_->engine && impl_->state != State::playing) {
        impl_->engine->Play();
        impl_->state = State::playing;
    }
}

void VideoEngine::pause()
{
    if (impl_->engine && impl_->state == State::playing) {
        impl_->engine->Pause();
        impl_->state = State::paused;
    }
}

bool VideoEngine::seek_ms(std::uint64_t milliseconds)
{
    return impl_->engine && SUCCEEDED(impl_->engine->SetCurrentTime(static_cast<double>(milliseconds) / 1000.0));
}

void VideoEngine::set_volume(float amplitude)
{
    if (impl_->engine)
        impl_->engine->SetVolume(static_cast<double>(std::clamp(amplitude, 0.0f, 1.0f)));
}

void VideoEngine::set_muted(bool muted)
{
    if (impl_->engine)
        impl_->engine->SetMuted(muted ? TRUE : FALSE);
}

std::uint64_t VideoEngine::position_ms() const
{
    if (!impl_->engine)
        return 0;
    const double position = impl_->engine->GetCurrentTime();
    return std::isfinite(position) && position >= 0
        ? static_cast<std::uint64_t>(position * 1000.0) : 0;
}

std::uint64_t VideoEngine::duration_ms() const
{
    if (!impl_->engine)
        return 0;
    const double duration = impl_->engine->GetDuration();
    if (duration < 0 || !std::isfinite(duration))
        return 0;
    return static_cast<std::uint64_t>(duration * 1000.0);
}

VideoEngine::State VideoEngine::state() const
{
    return impl_->state;
}

bool VideoEngine::failed() const
{
    return impl_->failed;
}

std::string VideoEngine::error() const
{
    std::lock_guard lock(impl_->error_mutex);
    return impl_->error;
}

std::optional<VideoEngine::Frame> VideoEngine::render_frame(std::uint32_t display_width,
                                                            std::uint32_t display_height)
{
    if (!impl_->engine || impl_->failed)
        return std::nullopt;

    std::lock_guard lock(impl_->control_mutex);
    impl_->desired_width = display_width;
    impl_->desired_height = display_height;
    if (!impl_->published || impl_->sequence == impl_->delivered_sequence)
        return std::nullopt;
    impl_->delivered_sequence = impl_->sequence;

    Frame frame;
    frame.width = impl_->pub_width;
    frame.height = impl_->pub_height;
    frame.source_width = impl_->pub_source_width;
    frame.source_height = impl_->pub_source_height;
    frame.rgba = impl_->published->data();
    frame.stride = static_cast<std::ptrdiff_t>(frame.width) * 4;
    frame.owner = impl_->published;
    return frame;
}

void VideoEngine::set_on_ended(std::function<void()> on_ended)
{
    std::lock_guard lock(impl_->error_mutex);
    impl_->on_ended = std::move(on_ended);
}

} // namespace slidal::video
