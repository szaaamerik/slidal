#include "core/text_initials.h"

#include <windows.h>

namespace slidal
{

namespace
{

bool is_letter_or_digit(std::wstring_view character)
{
    if (IS_HIGH_SURROGATE(character.front()))
        return true;
    WORD type{};
    return GetStringTypeW(CT_CTYPE1, character.data(), 1, &type) && (type & (C1_ALPHA | C1_DIGIT)) != 0;
}

} // namespace

std::string text_initials(std::string_view name)
{
    const int length = MultiByteToWideChar(CP_UTF8, 0, name.data(), static_cast<int>(name.size()), nullptr, 0);
    if (length <= 0)
        return {};
    std::wstring wide(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, name.data(), static_cast<int>(name.size()), wide.data(), length);

    std::wstring initials;
    int count = 0;
    bool starts_word = true;
    for (const wchar_t *current = wide.c_str(); *current != L'\0' && count < 2;) {
        const wchar_t *next = IS_SURROGATE_PAIR(current[0], current[1]) ? current + 2 : CharNextW(current);
        const std::wstring_view character{current, static_cast<std::size_t>(next - current)};
        const bool in_word = is_letter_or_digit(character);
        if (in_word && starts_word) {
            initials += character;
            ++count;
        }
        starts_word = !in_word && character.front() != L'\'' && character.front() != L'\u2019';
        current = next;
    }
    if (initials.empty())
        return {};

    std::wstring upper(initials.size(), L'\0');
    if (LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE | LCMAP_LINGUISTIC_CASING, initials.data(),
                      static_cast<int>(initials.size()), upper.data(), static_cast<int>(upper.size()),
                      nullptr, nullptr, 0) == 0)
        upper = initials;

    const int bytes = WideCharToMultiByte(CP_UTF8, 0, upper.data(), static_cast<int>(upper.size()), nullptr, 0,
                                          nullptr, nullptr);
    std::string utf8(static_cast<std::size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, upper.data(), static_cast<int>(upper.size()), utf8.data(), bytes, nullptr,
                        nullptr);
    return utf8;
}

} // namespace slidal
