#pragma once

#include <string_view>

namespace virtual_display::driver {
  /**
   * @brief Default monitor label advertised in EDID.
   *
   * The name fits in the 13-byte EDID display product name field.
   */
  inline constexpr std::string_view kDefaultMonitorName {"LizardByte VD"};
}  // namespace virtual_display::driver
