/**
 * @file src/driver/include/virtual_display/driver/macos_display_backend.h
 * @brief The DisplayBackend over MacVirtualDisplay.
 */
#pragma once

#if defined(__APPLE__)

  #include "virtual_display/driver/display_backend.h"
  #include "virtual_display/driver/macos_display_system.h"
  #include "virtual_display/driver/macos_virtual_display.h"

  #include <memory>

namespace virtual_display::driver {
  /**
   * @brief Make the macOS backend: one CGVirtualDisplay at a time, held by a lease.
   *
   * The process's main thread must run `[NSApp run]` (BackendCapabilities::needs_main_run_loop), or new displays list
   * no modes. While the session is locked or the displays are asleep, acquire and change_mode return
   * TemporarilyUnavailable and a released display stays up until removing it is safe.
   *
   * @param system The display system; tests pass a fake.
   * @param options Timing and diagnostics.
   * @return The backend.
   */
  std::shared_ptr<DisplayBackend> make_macos_display_backend(std::shared_ptr<MacDisplaySystem> system = make_macos_display_system(), MacVirtualDisplayOptions options = {});
}  // namespace virtual_display::driver

#endif
