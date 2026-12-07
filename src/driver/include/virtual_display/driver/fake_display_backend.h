/**
 * @file src/driver/include/virtual_display/driver/fake_display_backend.h
 * @brief An in-memory DisplayBackend for tests, in this library and in host applications.
 */
#pragma once

#include "virtual_display/driver/display_backend.h"

#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace virtual_display::driver {
  /**
   * @brief The simulated OS behind FakeDisplayBackend: its displays, lock state and scripted failures.
   *
   * Outlives the backend when a test holds it, the way a real OS keeps a display whose removal is pending after the
   * process lets go of the backend.
   */
  class FakeDisplayHost {
  public:
    /**
     * @brief Lock the session or put the displays to sleep, or undo it. Becoming available removes displays whose
     *        removal was pending, at once or (with set_settles_manually) on complete_pending_removals.
     * @param reason SessionLocked, DisplaysAsleep, or None.
     */
    void set_unavailable(UnavailableReason reason);

    /**
     * @brief Keep pending removals waiting after the host becomes available, as macOS does while it settles after an
     *        unlock, until complete_pending_removals.
     * @param manual True to settle manually.
     */
    void set_settles_manually(bool manual);

    /**
     * @brief Remove displays whose removal is pending, if the host is available.
     */
    void complete_pending_removals();

    /**
     * @brief Make the next display creation (in acquire or change_mode) fail.
     * @param status The status to return.
     * @param detail The detail to return.
     */
    void fail_next(BackendStatus status, std::string detail = "scripted failure");

    /**
     * @brief Make a failed change_mode lose the display, as on platforms that replace it (macOS); by default it keeps
     *        it. Like macOS, the lease keeps the display id until it's released, and its next change_mode creates
     *        the display again.
     * @param loses True to lose it.
     */
    void set_failed_change_mode_loses_display(bool loses);

    /**
     * @brief Count the displays that are up, including ones whose removal is pending.
     * @return The count.
     */
    [[nodiscard]] std::size_t live_display_count() const;

    /**
     * @brief Get every display created, in order. Reused and replaced displays show how the backend got there.
     * @return The requests, with the mode each display was created at.
     */
    [[nodiscard]] std::vector<TemporaryDisplayRequest> created() const;

    /**
     * @brief Count the displays removed so far.
     * @return The count.
     */
    [[nodiscard]] std::size_t removed_count() const;

    /**
     * @brief Check whether a display's removal is pending.
     * @return True if one is.
     */
    [[nodiscard]] bool is_removal_pending() const;

  private:
    friend class FakeDisplayBackend;

    struct Display {
      TemporaryDisplayRequest request {};
      std::uint64_t os_display_id {};
      bool leased {};
      bool pending {};
      bool lost {};  ///< Removed by a failed change_mode, but its lease still holds the display id.
    };

    void remove_pending_unlocked();
    void create_unlocked(const TemporaryDisplayRequest &request);
    void remove_unlocked(std::uint64_t display_id);
    [[nodiscard]] bool any_pending_unlocked() const;

    mutable std::mutex mutex_;
    UnavailableReason unavailable_ {UnavailableReason::None};
    bool settles_manually_ {false};
    bool failed_change_mode_loses_display_ {false};
    std::optional<std::pair<BackendStatus, std::string>> next_failure_ {};
    std::map<std::uint64_t, Display> displays_ {};
    std::vector<TemporaryDisplayRequest> created_ {};
    std::size_t removed_ {};
    std::uint64_t next_os_display_id_ {1000};
  };

  /**
   * @brief A DisplayBackend that keeps its displays in a FakeDisplayHost and does everything synchronously.
   *
   * Follows the backend contract, including deferred removal while unavailable, and can be scripted to fail through
   * its host.
   */
  class FakeDisplayBackend final: public DisplayBackend, public std::enable_shared_from_this<FakeDisplayBackend> {
  public:
    /**
     * @brief Capabilities the fake reports unless told otherwise: one display, 640x480@24 to 7680x4320@240, identity
     *        per display id, settable physical size and HDR (400 - 2000 nits), deferred removal, removed with the
     *        process.
     * @return The capabilities.
     */
    static BackendCapabilities default_capabilities();

    /**
     * @brief Capabilities like the Windows driver's: several displays, settable size and HDR, displays that outlive
     *        the process until their lease times out, no deferred removal.
     * @return The capabilities.
     */
    static BackendCapabilities windows_like();

    /**
     * @brief Capabilities like Linux's connector pool: eight displays, identity per slot, fixed size and HDR,
     *        displays that outlive the process, no deferred removal.
     * @return The capabilities.
     */
    static BackendCapabilities linux_like();

    /**
     * @brief Capabilities like macOS's: one display, settable size, no HDR, removed with the process, deferred
     *        removal, a main run loop. Pair with FakeDisplayHost::set_settles_manually and
     *        set_failed_change_mode_loses_display for the full behavior.
     * @return The capabilities.
     */
    static BackendCapabilities macos_like();

    /**
     * @brief Make a fake backend.
     * @param capabilities What it reports. Its limits are enforced.
     * @param host The simulated OS; tests keep it to script it and to see displays outlive the backend.
     * @return The backend.
     */
    static std::shared_ptr<FakeDisplayBackend> create(BackendCapabilities capabilities = default_capabilities(), std::shared_ptr<FakeDisplayHost> host = std::make_shared<FakeDisplayHost>());

    /**
     * @brief Get the simulated OS.
     * @return The host.
     */
    [[nodiscard]] const std::shared_ptr<FakeDisplayHost> &host() const;

    [[nodiscard]] BackendCapabilities capabilities() const override;
    [[nodiscard]] AcquireResult acquire(const TemporaryDisplayRequest &request) override;
    [[nodiscard]] bool is_removal_pending() const override;
    [[nodiscard]] OperationResult wake_displays() override;

  private:
    class Lease;

    FakeDisplayBackend(BackendCapabilities capabilities, std::shared_ptr<FakeDisplayHost> host);

    [[nodiscard]] TemporaryDisplay display_of(std::uint64_t display_id) const;
    [[nodiscard]] OperationResult change_mode(std::uint64_t display_id, const DisplayMode &mode);
    void release(std::uint64_t display_id);

    BackendCapabilities capabilities_;
    std::shared_ptr<FakeDisplayHost> host_;
  };
}  // namespace virtual_display::driver
