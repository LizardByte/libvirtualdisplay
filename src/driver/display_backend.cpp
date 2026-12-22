#include "virtual_display/driver/display_backend.h"

#include <mutex>
#include <string>
#include <utility>

#if defined(__APPLE__)
  #include "virtual_display/driver/macos_display_backend.h"
#elif defined(__linux__) && defined(VDD_ENABLE_KWIN_BACKEND)
  #include "virtual_display/driver/kwin_display_backend.h"
#endif

namespace virtual_display::driver {
  const char *to_string(const BackendStatus status) {
    switch (status) {
      case BackendStatus::Success:
        return "success";
      case BackendStatus::TemporarilyUnavailable:
        return "temporarily_unavailable";
      case BackendStatus::InvalidRequest:
        return "invalid_request";
      case BackendStatus::LimitReached:
        return "limit_reached";
      case BackendStatus::AlreadyExists:
        return "already_exists";
      case BackendStatus::PermissionDenied:
        return "permission_denied";
      case BackendStatus::NotInstalled:
        return "not_installed";
      case BackendStatus::Unsupported:
        return "unsupported";
      case BackendStatus::Incompatible:
        return "incompatible";
      case BackendStatus::Failed:
        return "failed";
    }
    return "unknown";
  }

  const char *to_string(const UnavailableReason reason) {
    switch (reason) {
      case UnavailableReason::None:
        return "none";
      case UnavailableReason::SessionLocked:
        return "session_locked";
      case UnavailableReason::DisplaysAsleep:
        return "displays_asleep";
      case UnavailableReason::Settling:
        return "settling";
      case UnavailableReason::RemovalPending:
        return "removal_pending";
      case UnavailableReason::BackendBusy:
        return "backend_busy";
    }
    return "unknown";
  }

  const char *to_string(const IdentityScope scope) {
    switch (scope) {
      case IdentityScope::PerDisplayId:
        return "per_display_id";
      case IdentityScope::PerSlot:
        return "per_slot";
    }
    return "unknown";
  }

  const char *to_string(const HdrSupport hdr) {
    switch (hdr) {
      case HdrSupport::None:
        return "none";
      case HdrSupport::Fixed:
        return "fixed";
      case HdrSupport::Settable:
        return "settable";
    }
    return "unknown";
  }

  std::string validate_request(const TemporaryDisplayRequest &request, const BackendCapabilities &capabilities) {
    if (request.display_id == 0) {
      return "the display id is missing";
    }
    const auto &mode = request.mode;
    const auto &min = capabilities.min_mode;
    const auto &max = capabilities.max_mode;
    if (mode.width < min.width || mode.height < min.height || mode.refresh_rate_millihz < min.refresh_rate_millihz || mode.width > max.width || mode.height > max.height || mode.refresh_rate_millihz > max.refresh_rate_millihz) {
      return "the mode " + describe(mode) + " is out of range";
    }
    if (auto problem = display_name_problem(request.display_name)) {
      return std::move(*problem);
    }
    const auto &size = request.physical_size;
    if ((size.width_mm == 0) != (size.height_mm == 0)) {
      return "the physical size needs both dimensions";
    }
    if (capabilities.sets_physical_size && size.width_mm != 0 && (size.width_mm < kMinPhysicalSizeMillimeters || size.width_mm > kMaxPhysicalSizeMillimeters || size.height_mm < kMinPhysicalSizeMillimeters || size.height_mm > kMaxPhysicalSizeMillimeters)) {
      return "the physical size " + std::to_string(size.width_mm) + "x" + std::to_string(size.height_mm) + " mm is out of range";
    }
    const auto nits = request.hdr_max_luminance_nits;
    if (capabilities.hdr == HdrSupport::Settable && nits != 0 && (nits < capabilities.hdr_min_nits || nits > capabilities.hdr_max_nits)) {
      return "the HDR max luminance " + std::to_string(nits) + " nits is out of range";
    }
    return {};
  }

  std::shared_ptr<DisplayBackend> make_display_backend([[maybe_unused]] DisplayBackendOptions options) {
#if defined(__APPLE__)
    // Made once and never freed, so a removal deferred until it's safe always gets to run.
    static std::once_flag once;
    static std::shared_ptr<DisplayBackend> *backend = nullptr;
    std::call_once(once, [&options]() {
      backend = new std::shared_ptr<DisplayBackend> {make_macos_display_backend(make_macos_display_system(), {.diagnostics = std::move(options.diagnostics)})};
    });
    return *backend;
#elif defined(__linux__) && defined(VDD_ENABLE_KWIN_BACKEND)
    static std::once_flag once;
    static std::shared_ptr<DisplayBackend> *backend = nullptr;
    std::call_once(once, [&options]() {
      backend = new std::shared_ptr<DisplayBackend> {make_kwin_display_backend(make_kwin_output_system(), {.diagnostics = std::move(options.diagnostics)})};
    });
    return *backend;
#else
    return nullptr;
#endif
  }
}  // namespace virtual_display::driver
