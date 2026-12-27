#include "core/text_initials.h"

#include <glib.h>

#include <memory>

namespace slidal
{

std::string text_initials(std::string_view name)
{
    if (name.empty() || !g_utf8_validate(name.data(), static_cast<gssize>(name.size()), nullptr))
        return {};

    std::string initials;
    int count = 0;
    bool starts_word = true;
    const char *const end = name.data() + name.size();
    for (const char *current = name.data(); current < end && count < 2;) {
        const gunichar character = g_utf8_get_char(current);
        const char *next = g_utf8_next_char(current);
        while (next < end && g_unichar_ismark(g_utf8_get_char(next)))
            next = g_utf8_next_char(next);

        const bool in_word = g_unichar_isalnum(character) || character > 0xFFFF;
        if (in_word && starts_word) {
            initials.append(current, next);
            ++count;
        }
        starts_word = !in_word && character != '\'' && character != 0x2019;
        current = next;
    }

    const std::unique_ptr<gchar, decltype(&g_free)> upper{
        g_utf8_strup(initials.data(), static_cast<gssize>(initials.size())), g_free};
    return upper.get();
}

} // namespace slidal
