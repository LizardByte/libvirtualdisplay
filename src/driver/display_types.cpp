#include "virtual_display/driver/display_types.h"

namespace virtual_display::driver {
  std::string describe(const DisplayMode &mode) {
    const auto hz = mode.refresh_rate_millihz / 1000;
    const auto millihz = mode.refresh_rate_millihz % 1000;
    auto text = std::to_string(mode.width) + "x" + std::to_string(mode.height) + "@" + std::to_string(hz);
    if (millihz != 0) {
      auto fraction = std::to_string(millihz + 1000).substr(1);
      fraction.erase(fraction.find_last_not_of('0') + 1);
      text += "." + fraction;
    }
    return text;
  }

  std::optional<std::string> display_name_problem(const std::string_view name) {
    if (name.size() >= kDisplayNameChars) {
      return "the display name is too long";
    }
    if (!name.empty() && name.find_first_not_of(' ') == std::string_view::npos) {
      return "the display name is blank";
    }
    for (const auto ch : name) {
      const auto byte = static_cast<unsigned char>(ch);
      if (byte < 0x20 || byte > 0x7e) {
        return "the display name has a character outside printable ASCII";
      }
    }
    return std::nullopt;
  }
}  // namespace virtual_display::driver
