#include "core/media/taskbar_toolbar_win.h"

#include <commctrl.h>

#include <algorithm>
#include <cstdint>
#include <cwchar>
#include <string_view>
#include <vector>

namespace slidal::media
{
namespace
{

constexpr wchar_t k_previous_glyph = L'\xE892';
constexpr wchar_t k_play_glyph = L'\xE768';
constexpr wchar_t k_pause_glyph = L'\xE769';
constexpr wchar_t k_next_glyph = L'\xE893';

bool system_uses_light_theme()
{
    DWORD light = 0;
    DWORD size = sizeof(light);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                 L"SystemUsesLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size);
    return light != 0;
}

HICON glyph_icon(wchar_t glyph, int size, bool dark)
{
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = size;
    info.bmiHeader.biHeight = -size;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;

    const HDC context = CreateCompatibleDC(nullptr);
    void *bits = nullptr;
    const HBITMAP color = CreateDIBSection(context, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!color) {
        DeleteDC(context);
        return nullptr;
    }
    const HFONT font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                   OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                   DEFAULT_PITCH, L"Segoe MDL2 Assets");
    const HGDIOBJ previous_bitmap = SelectObject(context, color);
    const HGDIOBJ previous_font = SelectObject(context, font);
    SetBkMode(context, TRANSPARENT);
    SetTextColor(context, RGB(255, 255, 255));
    RECT bounds{0, 0, size, size};
    DrawTextW(context, &glyph, 1, &bounds, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOCLIP);
    GdiFlush();

    const std::uint32_t tone = dark ? 0x00 : 0xFF;
    auto *pixels = static_cast<std::uint32_t *>(bits);
    std::for_each(pixels, pixels + size * size, [tone](std::uint32_t &pixel) {
        const std::uint32_t coverage = pixel & 0xFF;
        const std::uint32_t channel = tone * coverage / 0xFF;
        pixel = coverage << 24 | channel << 16 | channel << 8 | channel;
    });

    SelectObject(context, previous_font);
    SelectObject(context, previous_bitmap);
    const std::vector<std::uint8_t> mask_bits(static_cast<std::size_t>((size + 15) / 16 * 2 * size));
    const HBITMAP mask = CreateBitmap(size, size, 1, 1, mask_bits.data());
    ICONINFO icon_info{TRUE, 0, 0, mask, color};
    const HICON icon = CreateIconIndirect(&icon_info);

    DeleteObject(mask);
    DeleteObject(font);
    DeleteObject(color);
    DeleteDC(context);
    return icon;
}

} // namespace

TaskbarToolbar::TaskbarToolbar(HWND window, const MediaControlsSink &sink)
    : window_(window), sink_(sink), button_created_message_(RegisterWindowMessageW(L"TaskbarButtonCreated"))
{
    taskbar_ = winrt::try_create_instance<ITaskbarList3>(CLSID_TaskbarList);
    if (!taskbar_ || FAILED(taskbar_->HrInit())) {
        taskbar_ = nullptr;
        return;
    }
    ChangeWindowMessageFilterEx(window_, button_created_message_, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(window_, WM_COMMAND, MSGFLT_ALLOW, nullptr);
    SetWindowSubclass(window_, subclass, reinterpret_cast<UINT_PTR>(this), reinterpret_cast<DWORD_PTR>(this));
    load_icons();
    add_buttons();
}

TaskbarToolbar::~TaskbarToolbar()
{
    RemoveWindowSubclass(window_, subclass, reinterpret_cast<UINT_PTR>(this));
    destroy_icons();
}

void TaskbarToolbar::set_playing(bool playing)
{
    if (playing_ == playing)
        return;
    playing_ = playing;
    update_buttons();
}

LRESULT CALLBACK TaskbarToolbar::subclass(HWND window, UINT message, WPARAM wparam, LPARAM lparam,
                                          UINT_PTR id, DWORD_PTR self)
{
    auto &toolbar = *reinterpret_cast<TaskbarToolbar *>(self);
    if (message == toolbar.button_created_message_) {
        toolbar.add_buttons();
    } else if (message == WM_COMMAND && HIWORD(wparam) == THBN_CLICKED) {
        toolbar.click(LOWORD(wparam));
        return 0;
    } else if (message == WM_DPICHANGED
               || (message == WM_SETTINGCHANGE && lparam
                   && std::wstring_view(reinterpret_cast<const wchar_t *>(lparam)) == L"ImmersiveColorSet")) {
        const LRESULT result = DefSubclassProc(window, message, wparam, lparam);
        toolbar.load_icons();
        toolbar.update_buttons();
        return result;
    } else if (message == WM_NCDESTROY) {
        RemoveWindowSubclass(window, subclass, id);
    }
    return DefSubclassProc(window, message, wparam, lparam);
}

void TaskbarToolbar::add_buttons()
{
    if (!taskbar_)
        return;
    auto items = buttons();
    taskbar_->ThumbBarAddButtons(window_, static_cast<UINT>(items.size()), items.data());
}

void TaskbarToolbar::update_buttons()
{
    if (!taskbar_)
        return;
    auto items = buttons();
    taskbar_->ThumbBarUpdateButtons(window_, static_cast<UINT>(items.size()), items.data());
}

void TaskbarToolbar::load_icons()
{
    destroy_icons();
    const int size = GetSystemMetricsForDpi(SM_CXSMICON, GetDpiForWindow(window_));
    const bool dark = system_uses_light_theme();
    previous_icon_ = glyph_icon(k_previous_glyph, size, dark);
    play_icon_ = glyph_icon(k_play_glyph, size, dark);
    pause_icon_ = glyph_icon(k_pause_glyph, size, dark);
    next_icon_ = glyph_icon(k_next_glyph, size, dark);
}

void TaskbarToolbar::destroy_icons()
{
    for (HICON *icon : {&previous_icon_, &play_icon_, &pause_icon_, &next_icon_}) {
        if (*icon)
            DestroyIcon(*icon);
        *icon = nullptr;
    }
}

std::array<THUMBBUTTON, TaskbarToolbar::Button::count> TaskbarToolbar::buttons() const
{
    const auto button = [](Button id, HICON icon, const wchar_t *tooltip) {
        THUMBBUTTON item{};
        item.dwMask = THB_ICON | THB_TOOLTIP | THB_FLAGS;
        item.iId = id;
        item.hIcon = icon;
        item.dwFlags = THBF_ENABLED;
        wcscpy_s(item.szTip, tooltip);
        return item;
    };
    return {button(Button::previous, previous_icon_, L"Previous"),
            button(Button::play_pause, playing_ ? pause_icon_ : play_icon_, playing_ ? L"Pause" : L"Play"),
            button(Button::next, next_icon_, L"Next")};
}

void TaskbarToolbar::click(UINT button) const
{
    const auto &action = button == Button::previous     ? sink_.previous
                         : button == Button::play_pause ? sink_.toggle
                                                        : sink_.next;
    if (action)
        action();
}

} // namespace slidal::media
