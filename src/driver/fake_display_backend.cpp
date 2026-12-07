#include "virtual_display/driver/fake_display_backend.h"

#include <algorithm>
#include <utility>

namespace virtual_display::driver {
  void FakeDisplayHost::set_unavailable(const UnavailableReason reason) {
    std::lock_guard lock {mutex_};
    unavailable_ = reason;
    if (reason == UnavailableReason::None && !settles_manually_) {
      remove_pending_unlocked();
    }
  }

  void FakeDisplayHost::set_settles_manually(const bool manual) {
    std::lock_guard lock {mutex_};
    settles_manually_ = manual;
  }

  void FakeDisplayHost::complete_pending_removals() {
    std::lock_guard lock {mutex_};
    if (unavailable_ == UnavailableReason::None) {
      remove_pending_unlocked();
    }
  }

  void FakeDisplayHost::fail_next(const BackendStatus status, std::string detail) {
    std::lock_guard lock {mutex_};
    next_failure_ = std::make_pair(status, std::move(detail));
  }

  void FakeDisplayHost::set_failed_change_mode_loses_display(const bool loses) {
    std::lock_guard lock {mutex_};
    failed_change_mode_loses_display_ = loses;
  }

  std::size_t FakeDisplayHost::live_display_count() const {
    std::lock_guard lock {mutex_};
    return static_cast<std::size_t>(std::count_if(displays_.begin(), displays_.end(), [](const auto &entry) {
      return !entry.second.lost;
    }));
  }

  std::vector<TemporaryDisplayRequest> FakeDisplayHost::created() const {
    std::lock_guard lock {mutex_};
    return created_;
  }

  std::size_t FakeDisplayHost::removed_count() const {
    std::lock_guard lock {mutex_};
    return removed_;
  }

  bool FakeDisplayHost::is_removal_pending() const {
    std::lock_guard lock {mutex_};
    return any_pending_unlocked();
  }

  void FakeDisplayHost::remove_pending_unlocked() {
    std::vector<std::uint64_t> pending;
    for (const auto &[display_id, display] : displays_) {
      if (display.pending) {
        pending.push_back(display_id);
      }
    }
    for (const auto display_id : pending) {
      remove_unlocked(display_id);
    }
  }

  void FakeDisplayHost::create_unlocked(const TemporaryDisplayRequest &request) {
    displays_[request.display_id] = Display {.request = request, .os_display_id = next_os_display_id_++, .leased = true, .pending = false};
    created_.push_back(request);
  }

  void FakeDisplayHost::remove_unlocked(const std::uint64_t display_id) {
    if (displays_.erase(display_id) > 0) {
      ++removed_;
    }
  }

  bool FakeDisplayHost::any_pending_unlocked() const {
    return std::any_of(displays_.begin(), displays_.end(), [](const auto &entry) {
      return entry.second.pending;
    });
  }

  /**
   * @brief The fake's lease. Holds the backend, so it can outlive the caller's pointer.
   */
  class FakeDisplayBackend::Lease final: public DisplayLease {
  public:
    Lease(std::shared_ptr<FakeDisplayBackend> backend, const std::uint64_t display_id):
        backend_ {std::move(backend)},
        display_id_ {display_id} {
    }

    ~Lease() override {
      release();
    }

    Lease(const Lease &) = delete;
    Lease &operator=(const Lease &) = delete;

    TemporaryDisplay display() const override {
      std::lock_guard lock {mutex_};
      return released_ ? TemporaryDisplay {} : backend_->display_of(display_id_);
    }

    OperationResult change_mode(const DisplayMode &mode) override {
      std::lock_guard lock {mutex_};
      if (released_) {
        return {.status = BackendStatus::InvalidRequest, .reason = UnavailableReason::None, .detail = "the lease was released"};
      }
      return backend_->change_mode(display_id_, mode);
    }

    void release() override {
      std::lock_guard lock {mutex_};
      if (!std::exchange(released_, true)) {
        backend_->release(display_id_);
      }
    }

  private:
    std::shared_ptr<FakeDisplayBackend> backend_;
    std::uint64_t display_id_;
    mutable std::mutex mutex_;
    bool released_ {false};
  };

  BackendCapabilities FakeDisplayBackend::default_capabilities() {
    return {
      .availability = BackendStatus::Success,
      .max_displays = 1,
      .min_mode = {640, 480, 24'000},
      .max_mode = {kMaxWidth, kMaxHeight, 240'000},
      .identity = IdentityScope::PerDisplayId,
      .sets_physical_size = true,
      .hdr = HdrSupport::Settable,
      .hdr_min_nits = kMinHdrMaxLuminanceNits,
      .hdr_max_nits = kMaxHdrMaxLuminanceNits,
      .hdr_default_nits = kDefaultHdrMaxLuminanceNits,
      .removed_with_process = true,
      .may_defer_removal = true,
      .needs_main_run_loop = false,
      .detail = {},
    };
  }

  BackendCapabilities FakeDisplayBackend::windows_like() {
    auto capabilities = default_capabilities();
    capabilities.max_displays = 4;
    capabilities.min_mode = {kMinWidth, kMinHeight, 1'000};
    capabilities.max_mode = {kMaxWidth, kMaxHeight, 1'000'000};
    capabilities.removed_with_process = false;
    capabilities.may_defer_removal = false;
    return capabilities;
  }

  BackendCapabilities FakeDisplayBackend::linux_like() {
    auto capabilities = default_capabilities();
    capabilities.max_displays = 8;
    capabilities.min_mode = {64, 64, 1'000};
    capabilities.max_mode = {8192, 8192, 1'000'000};
    capabilities.identity = IdentityScope::PerSlot;
    capabilities.sets_physical_size = false;
    capabilities.hdr = HdrSupport::Fixed;
    capabilities.hdr_min_nits = 0;
    capabilities.hdr_max_nits = 0;
    capabilities.removed_with_process = false;
    capabilities.may_defer_removal = false;
    return capabilities;
  }

  BackendCapabilities FakeDisplayBackend::macos_like() {
    auto capabilities = default_capabilities();
    capabilities.hdr = HdrSupport::None;
    capabilities.hdr_min_nits = 0;
    capabilities.hdr_max_nits = 0;
    capabilities.hdr_default_nits = 0;
    capabilities.needs_main_run_loop = true;
    return capabilities;
  }

  std::shared_ptr<FakeDisplayBackend> FakeDisplayBackend::create(BackendCapabilities capabilities, std::shared_ptr<FakeDisplayHost> host) {
    return std::shared_ptr<FakeDisplayBackend> {new FakeDisplayBackend {std::move(capabilities), std::move(host)}};
  }

  FakeDisplayBackend::FakeDisplayBackend(BackendCapabilities capabilities, std::shared_ptr<FakeDisplayHost> host):
      capabilities_ {std::move(capabilities)},
      host_ {std::move(host)} {
  }

  const std::shared_ptr<FakeDisplayHost> &FakeDisplayBackend::host() const {
    return host_;
  }

  BackendCapabilities FakeDisplayBackend::capabilities() const {
    return capabilities_;
  }

  AcquireResult FakeDisplayBackend::acquire(const TemporaryDisplayRequest &request) {
    const auto refuse = [](const BackendStatus status, const UnavailableReason reason, std::string detail) {
      return AcquireResult {.status = status, .reason = reason, .lease = nullptr, .detail = std::move(detail)};
    };
    const auto lease = [&]() {
      return AcquireResult {.status = BackendStatus::Success, .reason = UnavailableReason::None, .lease = std::make_unique<Lease>(shared_from_this(), request.display_id), .detail = {}};
    };

    std::lock_guard lock {host_->mutex_};
    if (!capabilities_.available()) {
      return refuse(capabilities_.availability, UnavailableReason::None, capabilities_.detail);
    }
    if (auto reason = validate_request(request, capabilities_); !reason.empty()) {
      return refuse(BackendStatus::InvalidRequest, UnavailableReason::None, std::move(reason));
    }

    auto &displays = host_->displays_;
    if (const auto existing = displays.find(request.display_id); existing != displays.end()) {
      if (existing->second.leased) {
        return refuse(BackendStatus::AlreadyExists, UnavailableReason::None, "the display id is leased");
      }
      if (existing->second.request == request) {
        // Reusing a display adds and removes nothing, so it's fine while unavailable.
        existing->second.leased = true;
        existing->second.pending = false;
        return lease();
      }
    }
    if (host_->unavailable_ != UnavailableReason::None) {
      return refuse(BackendStatus::TemporarilyUnavailable, host_->unavailable_, to_string(host_->unavailable_));
    }
    if (host_->any_pending_unlocked()) {
      return refuse(BackendStatus::TemporarilyUnavailable, UnavailableReason::Settling, "a released display is still being removed");
    }
    if (host_->next_failure_) {
      auto [status, detail] = *std::exchange(host_->next_failure_, std::nullopt);
      return refuse(status, UnavailableReason::None, std::move(detail));
    }
    const auto leased = std::count_if(displays.begin(), displays.end(), [](const auto &entry) {
      return entry.second.leased;
    });
    if (static_cast<std::uint32_t>(leased) >= capabilities_.max_displays) {
      return refuse(BackendStatus::LimitReached, UnavailableReason::None, "the backend holds as many displays as it supports");
    }

    host_->create_unlocked(request);
    return lease();
  }

  bool FakeDisplayBackend::is_removal_pending() const {
    return host_->is_removal_pending();
  }

  OperationResult FakeDisplayBackend::wake_displays() {
    std::lock_guard lock {host_->mutex_};
    if (host_->any_pending_unlocked()) {
      return {.status = BackendStatus::TemporarilyUnavailable, .reason = UnavailableReason::RemovalPending, .detail = "a display's removal is pending"};
    }
    if (host_->unavailable_ == UnavailableReason::DisplaysAsleep) {
      host_->unavailable_ = UnavailableReason::None;
    }
    return {.status = BackendStatus::Success, .reason = UnavailableReason::None, .detail = {}};
  }

  TemporaryDisplay FakeDisplayBackend::display_of(const std::uint64_t display_id) const {
    std::lock_guard lock {host_->mutex_};
    const auto display = host_->displays_.find(display_id);
    if (display == host_->displays_.end() || !display->second.leased || display->second.lost) {
      return {};
    }
    const auto &request = display->second.request;
    const auto &size = request.physical_size;
    std::uint32_t nits = 0;
    if (capabilities_.hdr == HdrSupport::Settable && request.hdr_max_luminance_nits != 0) {
      nits = request.hdr_max_luminance_nits;
    } else if (capabilities_.hdr != HdrSupport::None) {
      nits = capabilities_.hdr_default_nits;
    }
    return {
      .display_id = display_id,
      .mode = request.mode,
      .active_mode = request.mode,
      .physical_size = capabilities_.sets_physical_size && size.width_mm != 0 ? size : PhysicalSize {kDefaultPhysicalWidthMillimeters, kDefaultPhysicalHeightMillimeters},
      .hdr_max_luminance_nits = nits,
      .target = {.name = std::to_string(display->second.os_display_id), .device = {}, .os_display_id = display->second.os_display_id, .adapter_luid = {}, .target_id = 0},
    };
  }

  OperationResult FakeDisplayBackend::change_mode(const std::uint64_t display_id, const DisplayMode &mode) {
    const auto result = [](const BackendStatus status, const UnavailableReason reason, std::string detail) {
      return OperationResult {.status = status, .reason = reason, .detail = std::move(detail)};
    };

    std::lock_guard lock {host_->mutex_};
    const auto display = host_->displays_.find(display_id);
    if (display == host_->displays_.end()) {
      return result(BackendStatus::Failed, UnavailableReason::None, "the display is gone");
    }
    auto request = display->second.request;
    const auto lost = display->second.lost;
    if (request.mode == mode && !lost) {
      return result(BackendStatus::Success, UnavailableReason::None, {});
    }
    request.mode = mode;
    if (auto reason = validate_request(request, capabilities_); !reason.empty()) {
      return result(BackendStatus::InvalidRequest, UnavailableReason::None, std::move(reason));
    }
    if (host_->unavailable_ != UnavailableReason::None) {
      return result(BackendStatus::TemporarilyUnavailable, host_->unavailable_, to_string(host_->unavailable_));
    }
    if (lost && host_->any_pending_unlocked()) {
      return result(BackendStatus::TemporarilyUnavailable, UnavailableReason::Settling, "a released display is still being removed");
    }
    if (host_->next_failure_) {
      auto [status, detail] = *std::exchange(host_->next_failure_, std::nullopt);
      if (host_->failed_change_mode_loses_display_ && !lost) {
        // Gone, but the lease keeps the display id, like macOS.
        display->second.lost = true;
        ++host_->removed_;
      }
      return result(status, UnavailableReason::None, std::move(detail));
    }
    // Replace it, like a platform that can't change a display's mode in place.
    if (!lost) {
      host_->remove_unlocked(display_id);
    }
    host_->create_unlocked(request);
    return result(BackendStatus::Success, UnavailableReason::None, {});
  }

  void FakeDisplayBackend::release(const std::uint64_t display_id) {
    std::lock_guard lock {host_->mutex_};
    const auto display = host_->displays_.find(display_id);
    if (display == host_->displays_.end() || !display->second.leased) {
      return;
    }
    if (display->second.lost) {
      // Already removed; this frees its display id.
      host_->displays_.erase(display);
      return;
    }
    display->second.leased = false;
    if (host_->unavailable_ != UnavailableReason::None && capabilities_.may_defer_removal) {
      display->second.pending = true;
      return;
    }
    host_->remove_unlocked(display_id);
  }
}  // namespace virtual_display::driver
