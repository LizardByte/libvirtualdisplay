/**
 * @file src/driver/include/virtual_display/driver/kwin_output_system.h
 * @brief Declarations for the KWin Wayland calls behind KwinDisplayBackend.
 */
#pragma once

#if defined(VDD_ENABLE_KWIN_BACKEND)

  #include "virtual_display/driver/display_backend.h"

  #include <chrono>
  #include <cstdint>
  #include <functional>
  #include <memory>
  #include <optional>
  #include <string>
  #include <string_view>
  #include <vector>

namespace virtual_display::driver {
  /**
   * @brief Permanent availability reported by KWin Wayland probing.
   */
  struct KwinAvailability {
    BackendStatus status {BackendStatus::Unsupported};  ///< Success if KWin protocols are usable, otherwise Unsupported, NotInstalled, Incompatible, or PermissionDenied.
    std::string detail {};  ///< Why KWin cannot be used, if status is not Success.

    friend bool operator==(const KwinAvailability &lhs, const KwinAvailability &rhs) = default;
  };

  /**
   * @brief Raw CVT timings matching kde_mode_list_v2.add_cvt, kde_output_device_mode_v2.cvt, and KWin CvtModeline.
   */
  struct KwinModeTimings {
    std::uint32_t dot_clock_khz {};  ///< Pixel clock in kHz.
    std::uint16_t hdisplay {};  ///< Horizontal active pixels.
    std::uint16_t hsync_start {};  ///< Horizontal sync start.
    std::uint16_t hsync_end {};  ///< Horizontal sync end.
    std::uint16_t htotal {};  ///< Horizontal total pixels, never zero.
    std::uint16_t hskew {};  ///< Horizontal skew.
    std::uint16_t vdisplay {};  ///< Vertical active lines.
    std::uint16_t vsync_start {};  ///< Vertical sync start.
    std::uint16_t vsync_end {};  ///< Vertical sync end.
    std::uint16_t vtotal {};  ///< Vertical total lines, never zero.
    std::uint16_t vscan {};  ///< Vertical scan count.
    std::uint32_t flags {};  ///< Mode flags (DRM_MODE_FLAG_*).

    friend constexpr bool operator==(const KwinModeTimings &lhs, const KwinModeTimings &rhs) = default;
  };

  /**
   * @brief A custom mode entry on a KWin output device.
   */
  struct KwinCustomMode {
    DisplayMode mode {};  ///< Mode size and refresh rate reported by KWin.
    std::optional<KwinModeTimings> timings {};  ///< CVT timings from kde_output_device_mode_v2.cvt, if reported.

    friend constexpr bool operator==(const KwinCustomMode &lhs, const KwinCustomMode &rhs) = default;
  };

  /**
   * @brief Snapshot of a KWin output device's current state.
   */
  struct KwinOutputState {
    bool enabled {false};  ///< Whether the output device is enabled.
    std::optional<DisplayMode> current_mode {};  ///< Current active mode, if reported.
    std::vector<KwinCustomMode> custom_modes {};  ///< Custom modes that KWin has for the output, also while a capture resize hides them.
    PhysicalSize physical_size {};  ///< Size KWin gives to applications.

    friend bool operator==(const KwinOutputState &lhs, const KwinOutputState &rhs) = default;
  };

  using KwinDeadline = std::chrono::steady_clock::time_point;  ///< When an operation, with all its Wayland calls, must be done.

  /**
   * @brief Seam between KwinDisplayBackend and the KWin Wayland protocols.
   *
   * Output names are full KWin names, such as "Virtual-vd-1". Thread-safe. If a change started but is not done by its
   * deadline, the system removes the outputs that it made, because their state is unknown. The functions report failures
   * in their results and do not throw.
   */
  class KwinOutputSystem {
  public:
    virtual ~KwinOutputSystem() = default;

    /**
     * @brief Check whether this host has KWin with the required protocol versions.
     * @param deadline When to stop waiting.
     * @return Success, or why KWin can never be used here. A session that is not running is not a reason.
     */
    [[nodiscard]] virtual KwinAvailability availability(KwinDeadline deadline) const = 0;

    /**
     * @brief Check whether outputs can be made now.
     * @param deadline When to stop waiting.
     * @return None, or why not, such as SessionLocked without a Wayland session.
     */
    [[nodiscard]] virtual UnavailableReason unavailable_reason(KwinDeadline deadline) const = 0;

    /**
     * @brief Create a virtual output and wait until KWin lists it. Connects again if the connection was lost.
     *
     * KWin restores the mode and custom modes it saved for the name, so the output can start at another size.
     *
     * @param name Output name.
     * @param description Name to show to the user.
     * @param width Width in pixels.
     * @param height Height in pixels.
     * @param deadline When to stop waiting.
     * @return The result, AlreadyExists if any output has the name. No output is left behind after a failure.
     */
    [[nodiscard]] virtual OperationResult create_output(std::string_view name, std::string_view description, std::uint32_t width, std::uint32_t height, KwinDeadline deadline) = 0;

    /**
     * @brief Replace the output's custom modes, then select one of them.
     *
     * After Success, output() reports the mode that KWin selected.
     *
     * @param name Output name.
     * @param custom_modes All custom modes the output should have.
     * @param target_timings Timings of the custom mode to select.
     * @param deadline When to stop waiting.
     * @return The result.
     */
    [[nodiscard]] virtual OperationResult set_mode(std::string_view name, const std::vector<KwinCustomMode> &custom_modes, const KwinModeTimings &target_timings, KwinDeadline deadline) = 0;

    /**
     * @brief Replace the output's custom modes.
     * @param name Output name.
     * @param custom_modes All custom modes the output should have.
     * @param deadline When to stop waiting.
     * @return The result.
     */
    [[nodiscard]] virtual OperationResult set_custom_modes(std::string_view name, const std::vector<KwinCustomMode> &custom_modes, KwinDeadline deadline) = 0;

    /**
     * @brief Get the last state KWin reported for an output made by create_output(). Does not wait.
     * @param name Output name.
     * @return The state, or empty if this system has no such output or lost the connection. Never another client's output.
     */
    [[nodiscard]] virtual std::optional<KwinOutputState> output(std::string_view name) const = 0;

    /**
     * @brief Remove an output made by create_output(). Does nothing if it is gone.
     *
     * The output also goes away if the deadline passes.
     *
     * @param name Output name.
     * @param deadline When to stop waiting.
     */
    virtual void close_output(std::string_view name, KwinDeadline deadline) = 0;
  };

  /**
   * @brief Make the KwinOutputSystem that talks to KWin over Wayland, in the session of the environment.
   * @param is_session_active Tells whether the graphical session is on the screen. KWin cannot change outputs while it
   *        is not. It must not throw. Empty asks logind.
   * @return The output system. It connects on first use.
   */
  std::shared_ptr<KwinOutputSystem> make_kwin_output_system(std::function<bool()> is_session_active = {});
}  // namespace virtual_display::driver

#endif
