#include "core/file_picker.h"

#include <windows.h>
#include <shobjidl.h>

#include <string>

namespace slidal
{

namespace
{

std::string utf8_from_wide(const wchar_t *wide)
{
    const int size = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    if (size <= 0)
        return {};

    std::string result(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, result.data(), size, nullptr, nullptr);
    result.resize(static_cast<std::size_t>(size - 1));
    return result;
}

FilePickResult pick_file(void *owner_window, const wchar_t *title, bool images)
{
    const HRESULT initialized =
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (initialized == RPC_E_CHANGED_MODE)
        return {file_pick_status::failed, {}, images ? "The image picker requires a single-threaded COM apartment." : ""};
    if (FAILED(initialized))
        return {file_pick_status::failed, {}, images ? "Could not initialize the image picker." : ""};

    const auto finish = [initialized](FilePickResult result) {
        if (initialized == S_OK || initialized == S_FALSE)
            CoUninitialize();
        return result;
    };

    IFileOpenDialog *dialog = nullptr;
    const HRESULT created = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                             IID_PPV_ARGS(&dialog));
    if (FAILED(created) || !dialog)
        return finish({file_pick_status::failed, {}, images ? "Could not open the image picker." : ""});

    static const COMDLG_FILTERSPEC filters[] = {
        {L"Images", L"*.png;*.jpg;*.jpeg"},
        {L"All files", L"*.*"},
    };
    dialog->SetTitle(title);
    if (images) {
        dialog->SetFileTypes(2, filters);
        dialog->SetFileTypeIndex(1);
    }

    DWORD options = 0;
    dialog->GetOptions(&options);
    dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR);

    const HRESULT shown = dialog->Show(static_cast<HWND>(owner_window));
    if (shown == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
        dialog->Release();
        return finish({file_pick_status::cancelled, {}, {}});
    }
    if (FAILED(shown)) {
        dialog->Release();
        return finish({file_pick_status::failed, {}, images ? "Could not open the image picker." : ""});
    }

    IShellItem *item = nullptr;
    const HRESULT result = dialog->GetResult(&item);
    if (FAILED(result) || !item) {
        dialog->Release();
        return finish({file_pick_status::failed, {}, images ? "Could not read the selected image." : "", FilePickError::read});
    }

    PWSTR native_path = nullptr;
    const HRESULT path_result = item->GetDisplayName(SIGDN_FILESYSPATH, &native_path);
    std::string path;
    if (SUCCEEDED(path_result) && native_path) {
        path = utf8_from_wide(native_path);
        CoTaskMemFree(native_path);
    }
    item->Release();
    dialog->Release();

    if (path.empty())
        return finish({file_pick_status::failed, {}, images ? "Could not read the selected image." : "", FilePickError::read});
    return finish({file_pick_status::picked, std::move(path), {}});
}

} // namespace

FilePickResult pick_image_file(void *owner_window)
{
    return pick_file(owner_window, L"Choose playlist cover", true);
}

FilePickResult pick_receiver_file(void *owner_window, const char *title)
{
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, title, -1, nullptr, 0);
    if (size <= 0)
        return {file_pick_status::failed, {}, {}};

    std::wstring native_title(static_cast<std::size_t>(size), L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, title, -1, native_title.data(), size))
        return {file_pick_status::failed, {}, {}};
    return pick_file(owner_window, native_title.c_str(), false);
}

} // namespace slidal
