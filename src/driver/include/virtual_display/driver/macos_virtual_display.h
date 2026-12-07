/**
 * @file src/driver/include/virtual_display/driver/macos_virtual_display.h
 * @brief Declarations for the macOS virtual display.
 */
#pragma once

#if defined(__APPLE__)

  #include "virtual_display/driver/macos_display_system.h"

  #include <chrono>
  #include <condition_variable>
  #include <cstdint>
  #include <deque>
  #include <functional>
  #include <memory>
  #include <mutex>
  #include <optional>
  #include <string>
  #include <thread>
  #include <vector>

namespace virtual_display::driver {
  inline constexpr std::uint32_t kMacMinWidth = 640;  ///< Smallest width CGVirtualDisplay is asked for.
  inline constexpr std::uint32_t kMacMinHeight = 480;  ///< Smallest height CGVirtualDisplay is asked for.
  inline constexpr std::uint32_t kMacMinRefreshRateMilliHz = 24'000;  ///< Lowest refresh rate, 24 Hz.
  inline constexpr std::uint32_t kMacMaxRefreshRateMilliHz = 240'000;  ///< Highest refresh rate, 240 Hz.

  /**
   * @brief Result of MacVirtualDisplay::create_temporary_display.
   */
  enum class MacDisplayStatus {
    Success,  ///< The display is up at the requested mode.
    SessionLocked,  ///< The session is locked, or there is none. Try again after the user unlocks it.
    DisplaysAsleep,  ///< The displays are asleep. Try again after they wake.
    Settling,  ///< A released display is still being removed after an unlock. Try again in a few seconds.
    RemovalPending,  ///< wake_displays only: waking now would remove a display while it isn't safe.
    InvalidRequest,  ///< The mode is out of range, or the display id is missing.
    Unavailable,  ///< CGVirtualDisplay doesn't exist on this version of macOS.
    Failed,  ///< macOS refused the display, or it didn't come up at the mode.
  };

  /**
   * @brief Get a status's name.
   * @param status The status.
   * @return E.g. "session_locked".
   */
  const char *to_string(MacDisplayStatus status);

  /**
   * @brief A temporary display to create.
   */
  struct MacDisplayRequest {
    std::uint64_t display_id {};  ///< Stable identity. The same id gives the same vendor, product and serial, so macOS remembers the display's arrangement. Must not be zero.
    std::uint32_t width {};  ///< Width in pixels.
    std::uint32_t height {};  ///< Height in pixels.
    std::uint32_t refresh_rate_millihz {};  ///< Refresh rate in millihertz.
    std::string display_name {};  ///< Name shown in System Settings. Empty selects kDefaultMonitorName.
    std::uint32_t physical_width_mm {};  ///< Physical width, with physical_height_mm or not at all. Zero claims a 96 ppi panel, which keeps the native mode as macOS's default; a denser size makes macOS default to a smaller mode, which games reset to on fullscreen changes.
    std::uint32_t physical_height_mm {};  ///< Physical height. Zero claims a 96 ppi panel.

    friend bool operator==(const MacDisplayRequest &lhs, const MacDisplayRequest &rhs) = default;
  };

  /**
   * @brief Result of MacVirtualDisplay::create_temporary_display.
   */
  struct MacDisplayResult {
    MacDisplayStatus status {MacDisplayStatus::Success};  ///< What happened.
    std::uint64_t display_id {};  ///< The display's stable identity, on success.
    std::uint32_t os_display_id {};  ///< The display's current CGDirectDisplayID, on success. Changes with each display.
    std::optional<MacDisplayInfo> info {};  ///< The mode and physical size macOS reports, on success, if it could read them.
    std::string detail {};  ///< Why it failed.
    std::uint64_t generation {};  ///< Which display this is, on success: see MacDisplayHandle::generation.

    /**
     * @brief Check for success.
     * @return True if the display is up.
     */
    [[nodiscard]] bool ok() const {
      return status == MacDisplayStatus::Success;
    }
  };

  /**
   * @brief The display that's up: its CGDirectDisplayID, and which of this object's displays it is.
   */
  struct MacDisplayHandle {
    std::uint32_t os_display_id {};  ///< The CGDirectDisplayID.
    std::uint64_t generation {};  ///< Counts the displays this object created, starting at 1. Unlike os_display_id, it changes with each display, since macOS can give a replacement with the same identity the same id.

    friend bool operator==(const MacDisplayHandle &lhs, const MacDisplayHandle &rhs) = default;
  };

  /**
   * @brief How MacVirtualDisplay waits for a safe moment to remove a display, and reports what it does.
   */
  struct MacVirtualDisplayOptions {
    std::chrono::milliseconds unlock_poll_interval {2000};  ///< How often to check for the unlock while a removal is pending.
    std::chrono::milliseconds after_unlock_delay {3000};  ///< How long it must stay safe before the removal, as WindowServer settles after an unlock.
    std::function<void(const std::string &)> diagnostics {};  ///< Called with a line about each display change, in order, on a thread of its own. Exceptions it throws are ignored. Optional.
  };

  /**
   * @brief macOS virtual display backend. Creates one temporary display in this process with CGVirtualDisplay.
   *
   * Never adds or removes a display while the session is locked or the displays are asleep. WindowServer defers
   * the change then, and processing it later has left WindowServer unable to capture any display until a forced
   * restart. So create_temporary_display refuses (except to reuse the display already up), remove_temporary_display
   * keeps the display (letting the Mac sleep) until it has been safe for a few seconds, and a different display
   * waits (Settling) until that removal has run. For the same reason, wake_displays refuses while a removal is
   * pending, and callers must not wake the displays some other way then.
   *
   * Diagnostics are delivered in order on a thread of their own, after the call or removal they describe has
   * moved on, so the callback may call back in, even to create or replace a display. A call that blocks delays
   * later diagnostics but nothing else. The callback must not call in once destruction has begun, and must not
   * hold the last reference to this object.
   *
   * The display goes away with the process, so it needs no lease.
   *
   * @see make_macos_display_system for the main thread requirement.
   */
  class MacVirtualDisplay {
  public:
    /**
     * @brief Constructor.
     * @param system The macOS calls to make. Throws std::invalid_argument on nullptr.
     * @param options How to wait for a safe removal.
     */
    explicit MacVirtualDisplay(std::shared_ptr<MacDisplaySystem> system = make_macos_display_system(), MacVirtualDisplayOptions options = {});

    /**
     * @brief Destructor. Removes the display, waiting for it to go offline, even if that isn't safe. Keep the object
     *        alive while is_removal_pending(); the DisplayBackend over it does.
     */
    ~MacVirtualDisplay();

    MacVirtualDisplay(const MacVirtualDisplay &) = delete;
    MacVirtualDisplay &operator=(const MacVirtualDisplay &) = delete;
    MacVirtualDisplay(MacVirtualDisplay &&) = delete;
    MacVirtualDisplay &operator=(MacVirtualDisplay &&) = delete;

    /**
     * @brief Create the display, or reuse it.
     *
     * Reuses the display for an identical request, including one whose removal is pending, even while locked.
     * Replaces a display made for a different request, or one that went offline, once that's safe; returns Settling while a released one is
     * still waiting for its removal. Keeps the displays awake while the display is up. Blocks until the display is
     * ready, after any earlier removal has finished, without holding the lock other calls need. One creation runs at
     * a time, from before the earlier display's removal until the new display is up; a call that waits for it then
     * decides against the display that creation left. If the session locks or the displays sleep while the earlier
     * display is being removed, the result is Failed, since that display is gone, with the reason in its detail.
     *
     * @param request The display to create.
     * @return The result.
     */
    [[nodiscard]] MacDisplayResult create_temporary_display(const MacDisplayRequest &request);

    /**
     * @brief Remove the display, in the background. Does nothing if there is none.
     *
     * If removing it isn't safe now, the removal is pending until it is, and the Mac may sleep meanwhile.
     */
    void remove_temporary_display();

    /**
     * @brief Wake the displays, unless a removal is pending: waking would then remove a display while it isn't safe.
     * @return Success, RemovalPending, or Failed if macOS refused.
     */
    MacDisplayStatus wake_displays();

    /**
     * @brief Get the display's current CGDirectDisplayID.
     * @return The id, or an empty optional if there is no display or its removal is pending.
     */
    [[nodiscard]] std::optional<std::uint32_t> os_display_id() const;

    /**
     * @brief Get the display that's up, with its generation, in one read.
     * @return The display, or an empty optional if there is no display, its removal is pending, or it went offline.
     */
    [[nodiscard]] std::optional<MacDisplayHandle> current_display() const;

    /**
     * @brief Check whether a removal is waiting for the session to be unlocked and awake.
     * @return True if pending. Don't force-wake the displays while it is.
     */
    [[nodiscard]] bool is_removal_pending() const;

  private:
    struct Removal {
      std::uint32_t os_display_id {};
      std::optional<std::uint32_t> assertion_id {};
    };

    [[nodiscard]] MacDisplayResult create_locked(const MacDisplayRequest &request);
    [[nodiscard]] std::optional<MacDisplayStatus> unsafe_status() const;
    void queue_removal();
    void allow_sleep();
    void queue_report(std::string line);  ///< Hand a line to the reporter thread. Takes reports_mutex_, never mutex_.
    void worker_loop();
    void reporter_loop();

    std::shared_ptr<MacDisplaySystem> system_;
    MacVirtualDisplayOptions options_;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::optional<std::uint32_t> os_display_id_ {};  ///< The display, while up (including while its removal is pending).
    MacDisplayRequest request_ {};  ///< The display's request.
    std::optional<MacDisplayInfo> info_ {};  ///< What macOS reported for the display, if it could be read.
    std::uint64_t generation_ {};  ///< The display's generation; incremented for each display created.
    std::optional<std::uint32_t> assertion_id_ {};  ///< Display sleep assertion held while the display is in use.
    bool pending_ {false};  ///< Removal waits until it is safe.
    std::optional<std::chrono::steady_clock::time_point> safe_since_ {};  ///< When a pending removal was first seen to be safe.
    std::optional<Removal> removal_ {};  ///< Display queued for the worker to remove.
    bool removing_ {false};  ///< The worker is removing a display.
    bool creating_ {false};  ///< A creation is reserved: waiting for an earlier removal, or on macOS without mutex_.
    bool stop_ {false};  ///< Asks the worker to exit.
    std::mutex reports_mutex_;  ///< Guards the reporter's queue. Taken after mutex_, never before it.
    std::condition_variable reports_cv_;
    std::deque<std::string> reports_ {};  ///< Diagnostics waiting for the reporter.
    bool reports_stop_ {false};  ///< Asks the reporter to exit once its queue is empty.
    std::thread reporter_;  ///< Runs reporter_loop, if there's a diagnostics callback.
    std::thread worker_;  ///< Runs worker_loop. Last, so it starts after everything it uses.
  };
}  // namespace virtual_display::driver

#endif
