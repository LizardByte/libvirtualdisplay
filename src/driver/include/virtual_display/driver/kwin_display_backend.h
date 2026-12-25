/**
 * @file src/driver/include/virtual_display/driver/kwin_display_backend.h
 * @brief The DisplayBackend over KWin Wayland virtual outputs.
 */
#pragma once

#if defined(VDD_ENABLE_KWIN_BACKEND)

  #include "virtual_display/driver/display_backend.h"
  #include "virtual_display/driver/kwin_output_system.h"

  #include <cstdint>
  #include <memory>

namespace virtual_display::driver {
  inline constexpr std::uint32_t kKwinMinWidth = 200;  ///< Smallest width KWin's stream range accepts.
  inline constexpr std::uint32_t kKwinMinHeight = 200;  ///< Smallest height KWin's stream range accepts.
  inline constexpr std::uint32_t kKwinMaxWidth = 8192;  ///< Largest width this backend accepts.
  inline constexpr std::uint32_t kKwinMaxHeight = 8192;  ///< Largest height this backend accepts.
  inline constexpr std::uint32_t kKwinMinRefreshRateMilliHz = 24'000;  ///< Lowest refresh rate, 24 Hz.
  inline constexpr std::uint32_t kKwinMaxRefreshRateMilliHz = 240'000;  ///< Highest refresh rate, 240 Hz.

  /**
   * @brief Make the KWin backend: one virtual output at a time, held by a lease.
   *
   * @param system The KWin output seam. Tests pass a fake.
   * @param options Backend options, such as diagnostics callback.
   * @return The backend.
   */
  std::shared_ptr<DisplayBackend> make_kwin_display_backend(std::shared_ptr<KwinOutputSystem> system, DisplayBackendOptions options = {});
}  // namespace virtual_display::driver

#endif
