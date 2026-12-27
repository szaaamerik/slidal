#pragma once

#include "core/media/media_controls.h"

#include <windows.h>
#include <shobjidl.h>

#include <winrt/base.h>

#include <array>

namespace slidal::media
{

class TaskbarToolbar
{
  public:
    TaskbarToolbar(HWND window, const MediaControlsSink &sink);
    ~TaskbarToolbar();
    TaskbarToolbar(const TaskbarToolbar &) = delete;
    TaskbarToolbar &operator=(const TaskbarToolbar &) = delete;

    void set_playing(bool playing);

  private:
    enum Button : UINT { previous, play_pause, next, count };

    static LRESULT CALLBACK subclass(HWND window, UINT message, WPARAM wparam, LPARAM lparam,
                                     UINT_PTR id, DWORD_PTR self);

    void add_buttons();
    void update_buttons();
    void load_icons();
    void destroy_icons();
    std::array<THUMBBUTTON, Button::count> buttons() const;
    void click(UINT button) const;

    HWND window_;
    MediaControlsSink sink_;
    UINT button_created_message_;
    winrt::com_ptr<ITaskbarList3> taskbar_;
    HICON previous_icon_{};
    HICON play_icon_{};
    HICON pause_icon_{};
    HICON next_icon_{};
    bool playing_{false};
};

} // namespace slidal::media
