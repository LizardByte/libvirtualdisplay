/**
 * @file src/driver/include/virtual_display/driver/display_backend.h
 * @brief Platform-neutral API for temporary virtual displays.
 *
 * A host application asks a DisplayBackend for a temporary display at a mode and gets a DisplayLease. The display
 * exists while the lease is held; dropping or releasing the lease removes it. Each platform implements the backend
 * over its own mechanism (the Windows driver, the KWin Wayland backend or Linux connector broker, CGVirtualDisplay on
 * macOS), and keeps its transport and protocol versions behind it.
 *
 * Evolving this API: new struct fields go at the end, with defaults that keep the old behavior; new virtual functions
 * get default bodies; callers treat a status or reason they don't know as Failed. kDisplayBackendApiVersion changes
 * with every addition.
 */
#pragma once

#include "virtual_display/driver/display_defaults.h"
#include "virtual_display/driver/display_types.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace virtual_display::driver {
  /**
   * @brief Version of this API, for hosts that pin the library. Bumped with every addition.
   */
  inline constexpr std::uint32_t kDisplayBackendApiVersion = 1;

  /**
   * @brief Result of a backend call, and whether a backend is available.
   */
  enum class BackendStatus {
    Success,  ///< Done.
    TemporarilyUnavailable,  ///< Can't add or remove displays right now; see UnavailableReason. Try again later.
    InvalidRequest,  ///< The request is malformed or outside BackendCapabilities, or the lease was released.
    LimitReached,  ///< The backend holds as many displays as it supports.
    AlreadyExists,  ///< This display id is in use: leased, or left behind by an earlier process that hasn't timed out.
    PermissionDenied,  ///< The platform refused this process, e.g. the Linux connector belongs to another user.
    NotInstalled,  ///< The platform could do it, but the driver or connector pool isn't installed or is disabled.
    Unsupported,  ///< This platform or OS version can't do it.
    Incompatible,  ///< The installed driver or broker speaks a protocol version this library doesn't.
    Failed,  ///< The platform refused the display, or it didn't become capturable in time.
  };

  /**
   * @brief Why a backend is temporarily unavailable. Set exactly when the status is TemporarilyUnavailable.
   */
  enum class UnavailableReason {
    None,  ///< Not unavailable.
    SessionLocked,  ///< The user session is locked, or there is none (a login screen).
    DisplaysAsleep,  ///< The displays are asleep. The host is up, but its displays are powered down; see DisplayBackend::wake_displays.
    Settling,  ///< A released display is still being removed, e.g. while the OS settles after an unlock. Seconds at most.
    RemovalPending,  ///< Waking the displays now would remove a display while it isn't safe (wake_displays only).
    BackendBusy,  ///< The driver or broker is busy with another request. Retry shortly.
  };

  /**
   * @brief How a backend ties a display's EDID identity (vendor, product, serial) to the request.
   */
  enum class IdentityScope {
    PerDisplayId,  ///< Derived from TemporaryDisplayRequest::display_id: the same id gives the same identity, so the OS keeps the display's settings and arrangement (Windows, macOS).
    PerSlot,  ///< Fixed per output slot. The backend maps a display id to a slot where it can, but two ids can share an identity (Linux's VKMS connector pool, and KWin, whose virtual outputs have no EDID).
  };

  /**
   * @brief How a backend handles HDR.
   */
  enum class HdrSupport {
    None,  ///< The display is SDR only (macOS, KWin).
    Fixed,  ///< The display always advertises HDR at hdr_default_nits (Linux VKMS).
    Settable,  ///< The request's hdr_max_luminance_nits is honored within [hdr_min_nits, hdr_max_nits] (Windows).
  };

  /**
   * @brief Get a status's name.
   * @param status The status.
   * @return E.g. "temporarily_unavailable".
   */
  const char *to_string(BackendStatus status);

  /**
   * @brief Get a reason's name.
   * @param reason The reason.
   * @return E.g. "session_locked".
   */
  const char *to_string(UnavailableReason reason);

  /**
   * @brief Get an identity scope's name.
   * @param scope The scope.
   * @return E.g. "per_display_id".
   */
  const char *to_string(IdentityScope scope);

  /**
   * @brief Get an HDR support level's name.
   * @param hdr The level.
   * @return E.g. "settable".
   */
  const char *to_string(HdrSupport hdr);

  /**
   * @brief A display's physical size, which sets its DPI.
   */
  struct PhysicalSize {
    std::uint32_t width_mm {};  ///< Width in millimeters.
    std::uint32_t height_mm {};  ///< Height in millimeters.

    friend constexpr bool operator==(const PhysicalSize &lhs, const PhysicalSize &rhs) = default;
  };

  /**
   * @brief What a backend can do on this host.
   *
   * Computing these can do I/O on Windows and Linux (opening the driver or broker), so cache them per stream rather
   * than per frame.
   */
  struct BackendCapabilities {
    BackendStatus availability {BackendStatus::Unsupported};  ///< Success if displays can be created here; otherwise Unsupported, NotInstalled, Incompatible or PermissionDenied, with detail saying why.
    std::uint32_t max_displays {};  ///< Most temporary displays held at once.
    DisplayMode min_mode {};  ///< Smallest width, height and refresh rate accepted.
    DisplayMode max_mode {};  ///< Largest width, height and refresh rate accepted.
    IdentityScope identity {IdentityScope::PerDisplayId};  ///< How display ids map to EDID identity.
    bool sets_physical_size {};  ///< The request's physical_size is honored. If false, it's ignored and the platform picks the size.
    HdrSupport hdr {HdrSupport::None};  ///< HDR handling.
    std::uint32_t hdr_min_nits {};  ///< Lowest max luminance accepted (Settable only).
    std::uint32_t hdr_max_nits {};  ///< Highest max luminance accepted (Settable only).
    std::uint32_t hdr_default_nits {};  ///< Max luminance a zero request selects (Settable), or the fixed one (Fixed). Zero for None.
    bool removed_with_process {};  ///< Displays go away when the process exits. If false they can outlive a crash (Windows until its lease times out, Linux until the connector is disconnected); this API doesn't reclaim them yet.
    bool may_defer_removal {};  ///< Releasing a lease can leave the display up until removing it is safe; see DisplayBackend::is_removal_pending.
    bool needs_main_run_loop {};  ///< The process's main thread must run the platform's app event loop (macOS: `[NSApp run]`), and acquire and change_mode must not be called on it: they wait on events that loop delivers.
    std::string detail {};  ///< Why the backend is unavailable, if it is.

    /**
     * @brief Check whether displays can be created here.
     * @return True if availability is Success.
     */
    [[nodiscard]] bool available() const {
      return availability == BackendStatus::Success;
    }
  };

  /**
   * @brief A temporary display to create.
   */
  struct TemporaryDisplayRequest {
    std::uint64_t display_id {};  ///< Stable identity, chosen by the caller and never zero. See BackendCapabilities::identity for how far the platform keeps it.
    DisplayMode mode {};  ///< Requested mode.
    std::string display_name {};  ///< Name the OS shows: printable ASCII, shorter than kDisplayNameChars. Empty selects kDefaultMonitorName.
    PhysicalSize physical_size {};  ///< Physical size, both dimensions or neither; zero selects the platform default. Ignored unless BackendCapabilities::sets_physical_size.
    std::uint32_t hdr_max_luminance_nits {};  ///< HDR max luminance; zero selects hdr_default_nits. Ignored unless BackendCapabilities::hdr is Settable.

    friend bool operator==(const TemporaryDisplayRequest &lhs, const TemporaryDisplayRequest &rhs) = default;
  };

  /**
   * @brief Where a host application's capture code finds a display.
   *
   * Separate from the stable display id: it can change every time the display is created. Each platform fills the
   * fields its capture code needs; at least one of name, os_display_id or target_id is set.
   */
  struct CaptureTarget {
    std::string name {};  ///< The platform's display name: the CGDirectDisplayID in decimal on macOS, the compositor output name (e.g. "Virtual-vd-1") on KWin or DRM connector name (e.g. "Virtual-1") on VKMS, the GDI device name (e.g. "\\\\.\\DISPLAY3") on Windows. Windows only has one once the display is active in the desktop topology, so it can be empty there.
    std::string device {};  ///< The device the display is on, where names alone are ambiguous: the DRM card path (e.g. "/dev/dri/card1") for Linux VKMS, where "Virtual-1" can also be a virtio-gpu connector. Empty elsewhere (including KWin).
    std::uint64_t os_display_id {};  ///< The platform's numeric id for the display, where it has one (CGDirectDisplayID on macOS); zero otherwise.
    AdapterLuid adapter_luid {};  ///< Windows: the adapter the display's target is on. Zero elsewhere.
    std::uint32_t target_id {};  ///< Windows: the display's target id on that adapter, as QueryDisplayConfig reports it. Zero elsewhere.

    friend bool operator==(const CaptureTarget &lhs, const CaptureTarget &rhs) = default;
  };

  /**
   * @brief A display that is up and capturable, as the platform made it.
   */
  struct TemporaryDisplay {
    std::uint64_t display_id {};  ///< The request's stable identity.
    DisplayMode mode {};  ///< The requested mode. The display advertises it as preferred, except on KWin.
    std::optional<DisplayMode> active_mode {};  ///< The mode the display is at, where the backend knows it. On Linux VKMS the compositor picks it, so it can differ from mode or be unknown.
    PhysicalSize physical_size {};  ///< The physical size in effect, whether requested or the platform's default.
    std::uint32_t hdr_max_luminance_nits {};  ///< The HDR max luminance in effect; zero for an SDR display.
    CaptureTarget target {};  ///< Where to capture it.
  };

  class DisplayLease;

  /**
   * @brief Result of DisplayBackend::acquire.
   */
  struct AcquireResult {
    BackendStatus status {BackendStatus::Failed};  ///< What happened. After a failure no display is left behind for this request.
    UnavailableReason reason {UnavailableReason::None};  ///< Why, for TemporarilyUnavailable.
    std::unique_ptr<DisplayLease> lease {};  ///< The display's lease, on success.
    std::string detail {};  ///< Why it failed, for the log.

    /**
     * @brief Check for success.
     * @return True if the lease is held.
     */
    [[nodiscard]] bool ok() const {
      return status == BackendStatus::Success && lease != nullptr;
    }
  };

  /**
   * @brief Result of a call that returns no value: DisplayLease::change_mode and DisplayBackend::wake_displays.
   */
  struct OperationResult {
    BackendStatus status {BackendStatus::Failed};  ///< What happened.
    UnavailableReason reason {UnavailableReason::None};  ///< Why, for TemporarilyUnavailable.
    std::string detail {};  ///< Why it failed, for the log.

    /**
     * @brief Check for success.
     * @return True if the call did what was asked.
     */
    [[nodiscard]] bool ok() const {
      return status == BackendStatus::Success;
    }
  };

  /**
   * @brief Ownership of one temporary display.
   *
   * Destroying the lease releases it. A lease keeps its backend alive, so it may outlive the DisplayBackend pointer
   * it came from. Thread-safe: its calls may come from any thread.
   */
  class DisplayLease {
  public:
    virtual ~DisplayLease() = default;

    /**
     * @brief Get the display.
     * @return The display as it is now: empty after release(), after a change_mode() that Failed and lost it, or once
     *         the display went away outside the library, such as being disabled. change_mode() creates it again.
     */
    [[nodiscard]] virtual TemporaryDisplay display() const = 0;

    /**
     * @brief Change the display's mode, e.g. when a client resumes at another resolution.
     *
     * The platform may change the display in place (Linux) or replace it (Windows, macOS). Replacing it changes its
     * capture target but not its display id. Start the capture again after a change even if the target is the same,
     * because a KWin screencast keeps its frame size. The current mode succeeds without touching the display, even while
     * the backend is unavailable. After TemporarilyUnavailable or InvalidRequest the display is unchanged; after
     * Failed it may be gone. A lease whose display is gone still holds its display id until release(), so no other
     * lease can take it over, and a later change_mode() creates the display again.
     *
     * @param mode The new mode.
     * @return The result.
     */
    [[nodiscard]] virtual OperationResult change_mode(const DisplayMode &mode) = 0;

    /**
     * @brief Give the display back. Idempotent; later calls and the destructor do nothing.
     *
     * Returns without waiting for the display to go away, except on KWin, where it waits up to two seconds so that the
     * display id can be used again at once. Until then, DisplayBackend::acquire() on KWin is TemporarilyUnavailable with
     * UnavailableReason::Settling. If change_mode() is in progress on macOS or KWin, that call gives
     * the display back before returning. If removing a display isn't safe now, the backend removes it once it is
     * (see BackendCapabilities::may_defer_removal), even if the backend and lease are gone by then.
     */
    virtual void release() = 0;
  };

  /**
   * @brief A platform's temporary displays.
   *
   * Thread-safe. Hold one backend for the life of the process; make_display_backend returns the same one each time.
   *
   * Blocking and cancellation: acquire() and DisplayLease::change_mode() are synchronous. They can wait for another
   * operation or for the platform to create or remove a display. Calls have no cancellation token or guaranteed
   * completion deadline. If a display change is needed while the session is locked, the displays are asleep, or a
   * deferred removal is settling, the backend can return TemporarilyUnavailable without waiting for that condition
   * to clear.
   *
   * A host can stop waiting while the operation continues. Release any lease returned by an abandoned acquire(), and
   * keep an existing lease alive until its in-flight change_mode() returns.
   *
   * When removal isn't safe, a backend with BackendCapabilities::may_defer_removal can defer it.
   * is_removal_pending() reports this state, and wake_displays() returns RemovalPending while it persists.
   */
  class DisplayBackend {
  public:
    virtual ~DisplayBackend() = default;

    /**
     * @brief Get what the backend can do on this host.
     * @return The capabilities.
     */
    [[nodiscard]] virtual BackendCapabilities capabilities() const = 0;

    /**
     * @brief Create a temporary display.
     *
     * An identical request reuses a display whose removal is pending, even while the backend is unavailable, since
     * that adds and removes nothing.
     *
     * @param request The display to create.
     * @return The result, with the lease on success.
     */
    [[nodiscard]] virtual AcquireResult acquire(const TemporaryDisplayRequest &request) = 0;

    /**
     * @brief Check whether a released display is still up because removing it isn't safe yet.
     * @return True while a removal is pending. Callers must not wake the displays some other way while it is.
     */
    [[nodiscard]] virtual bool is_removal_pending() const = 0;

    /**
     * @brief Wake the host's displays, e.g. after acquire returned DisplaysAsleep, so a retry can succeed.
     *
     * Waking doesn't unlock a locked session.
     *
     * @return Success; TemporarilyUnavailable with RemovalPending while is_removal_pending(), since waking then
     *         would remove a display while it isn't safe; or Unsupported where the backend can't wake displays.
     */
    [[nodiscard]] virtual OperationResult wake_displays() {
      return {BackendStatus::Unsupported, UnavailableReason::None, "this backend can't wake displays"};
    }
  };

  /**
   * @brief Options for make_display_backend.
   */
  struct DisplayBackendOptions {
    std::function<void(const std::string &)> diagnostics {};  ///< Called with a line about each display change, from any thread and never under the backend's locks. Optional.
  };

  /**
   * @brief Get this platform's backend, made on the first call.
   *
   * The backend lives until the process exits, so a removal deferred until it's safe always gets to run.
   *
   * @param options Options. Only the first call's are used.
   * @return The backend (macOS: CGVirtualDisplay, Linux: KWin if built), or nullptr where no backend is implemented yet.
   */
  std::shared_ptr<DisplayBackend> make_display_backend(DisplayBackendOptions options = {});

  /**
   * @brief Check a request against a backend's capabilities.
   * @param request The request.
   * @param capabilities The backend's capabilities.
   * @return An empty string if the request is valid, else why it isn't.
   */
  std::string validate_request(const TemporaryDisplayRequest &request, const BackendCapabilities &capabilities);
}  // namespace virtual_display::driver
