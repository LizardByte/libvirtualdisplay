/**
 * @file src/driver/include/virtual_display/driver/display_types.h
 * @brief Display types and limits shared by the platform-neutral API and the platform protocols.
 */
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace virtual_display::driver {
  inline constexpr std::uint32_t kDisplayNameChars = 32;  ///< Display name buffer size, including the terminator.

  inline constexpr std::uint32_t kMinWidth = 320;  ///< Smallest width the Windows driver accepts. BackendCapabilities has the limits of each backend.
  inline constexpr std::uint32_t kMinHeight = 200;  ///< Smallest height any platform accepts.
  inline constexpr std::uint32_t kMaxWidth = 7680;  ///< Largest width on Windows and macOS.
  inline constexpr std::uint32_t kMaxHeight = 4320;  ///< Largest height on Windows and macOS.

  inline constexpr std::uint32_t kDefaultPhysicalWidthMillimeters = 600;  ///< Physical width used when none is given (Windows).
  inline constexpr std::uint32_t kDefaultPhysicalHeightMillimeters = 340;  ///< Physical height used when none is given (Windows).
  inline constexpr std::uint32_t kMinPhysicalSizeMillimeters = 10;  ///< Smallest physical dimension.
  inline constexpr std::uint32_t kMaxPhysicalSizeMillimeters = 2550;  ///< Largest physical dimension, the most an EDID can say.

  inline constexpr std::uint32_t kDefaultHdrMaxLuminanceNits = 1000;  ///< HDR max luminance used when none is given.
  inline constexpr std::uint32_t kMinHdrMaxLuminanceNits = 400;  ///< Lowest HDR max luminance.
  inline constexpr std::uint32_t kMaxHdrMaxLuminanceNits = 2000;  ///< Highest HDR max luminance.

  /**
   * @brief A display mode.
   */
  struct DisplayMode {
    std::uint32_t width {};  ///< Width in pixels.
    std::uint32_t height {};  ///< Height in pixels.
    std::uint32_t refresh_rate_millihz {};  ///< Refresh rate in millihertz.

    friend constexpr bool operator==(const DisplayMode &lhs, const DisplayMode &rhs) = default;
  };

  /**
   * @brief A Windows adapter LUID.
   */
  struct AdapterLuid {
    std::uint32_t low_part {};  ///< Low 32 bits.
    std::int32_t high_part {};  ///< High 32 bits.

    friend constexpr bool operator==(const AdapterLuid &lhs, const AdapterLuid &rhs) = default;
  };

  /**
   * @brief Format a mode for logs.
   * @param mode The mode.
   * @return E.g. "1920x1080@59.94".
   */
  std::string describe(const DisplayMode &mode);

  /**
   * @brief Check a display name the way the Windows driver does: printable ASCII, not only spaces, shorter than
   *        kDisplayNameChars. An empty name is valid and selects kDefaultMonitorName.
   * @param name The name.
   * @return Why the name is invalid, or nullopt.
   */
  std::optional<std::string> display_name_problem(std::string_view name);
}  // namespace virtual_display::driver
