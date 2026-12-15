#include "core/file_picker.h"
#include "core/portal_request.h"

namespace slidal
{

namespace
{

FilePickResult pick_file(const char *title, bool images)
{
    g_auto(GVariantBuilder) arguments = G_VARIANT_BUILDER_INIT(G_VARIANT_TYPE_TUPLE);
    // Slint's C++ Window API does not expose an X11 or Wayland portal parent identifier.
    g_variant_builder_add(&arguments, "s", "");
    g_variant_builder_add(&arguments, "s", title);

    g_auto(GVariantBuilder) options = G_VARIANT_BUILDER_INIT(G_VARIANT_TYPE_VARDICT);
    if (images) {
        GVariantBuilder filters;
        g_variant_builder_init(&filters, G_VARIANT_TYPE("a(sa(us))"));
        g_variant_builder_open(&filters, G_VARIANT_TYPE("(sa(us))"));
        g_variant_builder_add(&filters, "s", "PNG and JPEG images");
        g_variant_builder_open(&filters, G_VARIANT_TYPE("a(us)"));
        g_variant_builder_add(&filters, "(us)", 1u, "image/png");
        g_variant_builder_add(&filters, "(us)", 1u, "image/jpeg");
        g_variant_builder_close(&filters);
        g_variant_builder_close(&filters);
        g_variant_builder_add(&options, "{sv}", "filters", g_variant_builder_end(&filters));
    }

    auto reply = portal::request("org.freedesktop.portal.FileChooser", "OpenFile",
                                 arguments, options, 300);
    if (!reply)
        return {file_pick_status::failed, {}, "Could not open the system file picker. Check that your desktop has a File Chooser portal."};
    if (reply->response == 1)
        return {};
    if (reply->response != 0)
        return {file_pick_status::failed, {}, images ? "The system file picker could not select an image." : ""};

    g_autoptr(GVariant) uris = g_variant_lookup_value(reply->results.get(), "uris",
                                                      G_VARIANT_TYPE_STRING_ARRAY);
    if (!uris || g_variant_n_children(uris) != 1)
        return {file_pick_status::failed, {}, images ? "Could not read the selected image." : "", FilePickError::read};

    const gchar *uri = nullptr;
    g_variant_get_child(uris, 0, "&s", &uri);
    g_autoptr(GFile) file = g_file_new_for_uri(uri);
    g_autofree gchar *path = g_file_get_path(file);
    if (!path || !g_utf8_validate(path, -1, nullptr))
        return {file_pick_status::failed, {}, images ? "Choose a PNG or JPEG image stored on this computer." : "", FilePickError::local_file_required};
    return {file_pick_status::picked, path, {}};
}

} // namespace

FilePickResult pick_image_file(void *)
{
    return pick_file("Choose playlist cover", true);
}

FilePickResult pick_receiver_file(void *, const char *title)
{
    return pick_file(title, false);
}

} // namespace slidal
