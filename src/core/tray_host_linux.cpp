#include "tray_host_linux.h"

#include <gio/gio.h>

namespace slidal
{

bool has_tray_host()
{
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    if (!bus)
        return false;

    constexpr auto watcher = "org.kde.StatusNotifierWatcher";
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(
        bus, watcher, "/StatusNotifierWatcher", "org.freedesktop.DBus.Properties", "Get",
        g_variant_new("(ss)", watcher, "IsStatusNotifierHostRegistered"), G_VARIANT_TYPE("(v)"),
        G_DBUS_CALL_FLAGS_NO_AUTO_START, 250, nullptr, nullptr);
    if (!reply)
        return false;

    GVariant *property = nullptr;
    g_variant_get(reply, "(v)", &property);
    g_autoptr(GVariant) host_registered = property;
    return g_variant_is_of_type(host_registered, G_VARIANT_TYPE_BOOLEAN)
        && g_variant_get_boolean(host_registered);
}

}
