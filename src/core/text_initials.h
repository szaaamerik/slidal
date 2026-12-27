#pragma once

#include <string>
#include <string_view>

namespace slidal
{

[[nodiscard]] std::string text_initials(std::string_view name);

} // namespace slidal
