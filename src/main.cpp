#include "controllers/app-window-controller.h"
#include "app-window.h"
#include "core/autostart.h"

#include <string>
#include <vector>

namespace
{

int run_app(std::vector<std::string> args)
{
    slidal::SettingsStore settings;
    if (!settings.get().hardware_acceleration)
        slint::select_backend({.backend = "winit", .renderer = "skia-software"});

#ifdef __linux__
    slint::set_xdg_app_id("io.github.szaaamerik.slidal");
#endif

    auto ui = AppWindow::create();
    ui->set_build_version(SLIDAL_BUILD_VERSION);
    ui->set_release_build(SLIDAL_RELEASE_BUILD);
    slidal::AppWindowController logic(ui, std::move(args), std::move(settings));
    if (logic.is_primary()) {
#ifdef __linux__
        slidal::autostart::repair_appimage_registration();
#endif
        logic.run();
    }
    return 0;
}

} // namespace

int main(int argc, char **argv)
{
    return run_app({argv, argv + argc});
}

#ifdef _WIN32
#include <shellapi.h>
#include <windows.h>

int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int)
{
    int wide_argc = 0;
    wchar_t **wide_argv = CommandLineToArgvW(GetCommandLineW(), &wide_argc);
    std::vector<std::string> args;
    if (wide_argv) {
        args.reserve(wide_argc);
        for (int i = 0; i < wide_argc; ++i) {
            const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide_argv[i], -1, nullptr, 0, nullptr, nullptr);
            std::string arg(size_t(bytes - 1), '\0');
            WideCharToMultiByte(CP_UTF8, 0, wide_argv[i], -1, arg.data(), bytes, nullptr, nullptr);
            args.push_back(std::move(arg));
        }
        LocalFree(wide_argv);
    }
    return run_app(std::move(args));
}
#endif
