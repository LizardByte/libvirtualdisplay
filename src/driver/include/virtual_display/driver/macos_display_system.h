/**
 * @file src/driver/include/virtual_display/driver/macos_display_system.h
 * @brief Declarations for the macOS display system calls behind MacVirtualDisplay.
 */
#pragma once

#if defined(__APPLE__)

  #include <cstdint>
  #include <memory>
  #include <optional>
  #include <string>

namespace virtual_display::driver {
  /**
   * @brief A display for MacDisplaySystem::create_display to create.
   */
  struct MacDisplayParams {
    std::uint32_t width {};  ///< Width in pixels.
    std::uint32_t height {};  ///< Height in pixels.
    std::uint32_t refresh_rate_millihz {};  ///< Refresh rate in millihertz.
    std::uint32_t vendor_id {};  ///< Vendor id, part of the display's identity.
    std::uint32_t product_id {};  ///< Product id, part of the display's identity.
    std::uint32_t serial_number {};  ///< Serial number, part of the display's identity.
    std::string display_name {};  ///< Name shown in System Settings.
    std::uint32_t physical_width_mm {};  ///< Physical width; zero claims a 96 ppi panel.
    std::uint32_t physical_height_mm {};  ///< Physical height; zero claims a 96 ppi panel.
  };

  /**
   * @brief What macOS reports for a display, which can differ from what MacDisplayParams asked for.
   */
  struct MacDisplayInfo {
    std::uint32_t width {};  ///< Width of the current mode in pixels.
    std::uint32_t height {};  ///< Height of the current mode in pixels.
    std::uint32_t refresh_rate_millihz {};  ///< Refresh rate of the current mode, or zero if macOS doesn't report one.
    std::uint32_t physical_width_mm {};  ///< Physical width, or zero if unknown.
    std::uint32_t physical_height_mm {};  ///< Physical height, or zero if unknown.

    friend bool operator==(const MacDisplayInfo &lhs, const MacDisplayInfo &rhs) = default;
  };

  /**
   * @brief The macOS calls MacVirtualDisplay makes, so the logic around them can be tested.
   */
  class MacDisplaySystem {
  public:
    virtual ~MacDisplaySystem() = default;

    /**
     * @brief Check whether CGVirtualDisplay exists on this version of macOS.
     * @return True if displays can be created.
     */
    [[nodiscard]] virtual bool is_available() const = 0;

    /**
     * @brief Check whether the console session is locked, or there is none (the login window).
     * @return True if locked.
     */
    [[nodiscard]] virtual bool is_session_locked() const = 0;

    /**
     * @brief Check whether the displays are asleep.
     * @return True if the main display is asleep.
     */
    [[nodiscard]] virtual bool are_displays_asleep() const = 0;

    /**
     * @brief Create a display, wait for it to come online, and select its mode.
     *
     * Blocks until the display is ready or creating it failed, which can take a few seconds.
     *
     * @param params The display to create.
     * @param detail Set to the reason when it fails.
     * @return The new display's CGDirectDisplayID, or an empty optional if it failed (and was removed again).
     */
    [[nodiscard]] virtual std::optional<std::uint32_t> create_display(const MacDisplayParams &params, std::string &detail) = 0;

    /**
     * @brief Read a display's current mode and physical size. macOS picks the closest refresh rate it offers at the
     *        requested size, and rounds the physical size.
     * @param os_display_id A display made by create_display.
     * @return What macOS reports, or an empty optional if it can't be read.
     */
    [[nodiscard]] virtual std::optional<MacDisplayInfo> display_info(std::uint32_t os_display_id) const = 0;

    /**
     * @brief Check whether a display is still online. macOS or another app can take a display offline, for example by
     *        disabling it, while this library still holds it.
     * @param os_display_id A display made by create_display.
     * @return True if the display is in the online display list.
     */
    [[nodiscard]] virtual bool is_display_online(std::uint32_t os_display_id) const = 0;

    /**
     * @brief Remove a display made by create_display, and wait for it to go offline.
     *
     * Blocks for up to about 10 seconds.
     *
     * @param os_display_id The display's CGDirectDisplayID.
     * @return True if it went offline in time.
     */
    virtual bool remove_display(std::uint32_t os_display_id) = 0;

    /**
     * @brief Keep the displays awake.
     * @return The IOPMAssertionID to release, or an empty optional if it failed.
     */
    [[nodiscard]] virtual std::optional<std::uint32_t> prevent_display_sleep() = 0;

    /**
     * @brief Release an assertion from prevent_display_sleep.
     * @param assertion_id The assertion.
     */
    virtual void allow_display_sleep(std::uint32_t assertion_id) = 0;

    /**
     * @brief Wake the displays, as user activity would.
     * @return True if macOS accepted it.
     */
    virtual bool wake_displays() = 0;
  };

  /**
   * @brief Make the MacDisplaySystem that uses CoreGraphics' private CGVirtualDisplay API (macOS 11 and later).
   *
   * Each display exists while the returned object holds it, and goes away with the process.
   *
   * @warning CoreGraphics only updates a process's view of the displays from window server events delivered to
   *          the main run loop of an app. The process's main thread must run an NSApplication event loop
   *          (`[NSApp run]`; a bare CFRunLoop isn't enough), otherwise a display added after the process first
   *          used CoreGraphics lists no modes and create_display fails.
   * @return The display system.
   */
  std::shared_ptr<MacDisplaySystem> make_macos_display_system();
}  // namespace virtual_display::driver

#endif
