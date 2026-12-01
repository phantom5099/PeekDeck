#pragma once

#include <string>
#include <string_view>

namespace peek::platform {

[[nodiscard]] std::wstring Utf8ToWide(std::string_view utf8);
[[nodiscard]] std::string WideToUtf8(std::wstring_view wide);

} // namespace peek::platform
