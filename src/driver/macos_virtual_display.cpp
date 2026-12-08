#include "virtual_display/driver/macos_virtual_display.h"

#if defined(__APPLE__)

  #include "virtual_display/driver/control_protocol.h"
  #include "virtual_display/driver/display_defaults.h"
  #include "virtual_display/driver/display_identity.h"

  #include <algorithm>
  #include <stdexcept>
  #include <utility>

namespace virtual_display::driver {
  namespace {
    constexpr std::uint32_t encode_vendor_id(const std::array<char, 3> &manufacturer_id) {
      std::uint32_t vendor_id = 0;
      for (const auto letter : manufacturer_id) {
        vendor_id = (vendor_id << 5) | static_cast<std::uint32_t>(letter - 'A' + 1);
      }
      return vendor_id;
    }

    /**
     * @brief Vendor id for every display: the EDID manufacturer id the other platforms use, PNP-encoded.
     */
    constexpr std::uint32_t kMacVendorId = encode_vendor_id(kVirtualDisplayManufacturerId);

    std::string describe(const MacDisplayRequest &request) {
      return driver::describe(DisplayMode {request.width, request.height, request.refresh_rate_millihz});
    }

    std::optional<std::string> invalid_reason(const MacDisplayRequest &request) {
      if (request.display_id == 0) {
        return "the display id is missing";
      }
      if (request.width < kMacMinWidth || request.height < kMacMinHeight || request.width > kMaxWidth || request.height > kMaxHeight || request.refresh_rate_millihz < kMacMinRefreshRateMilliHz || request.refresh_rate_millihz > kMacMaxRefreshRateMilliHz) {
        return "the mode " + describe(request) + " is out of range";
      }
      if (auto problem = display_name_problem(request.display_name)) {
        return problem;
      }
      if ((request.physical_width_mm == 0) != (request.physical_height_mm == 0)) {
        return "the physical size needs both dimensions";
      }
      if (request.physical_width_mm != 0 && (request.physical_width_mm < kMinPhysicalSizeMillimeters || request.physical_width_mm > kMaxPhysicalSizeMillimeters || request.physical_height_mm < kMinPhysicalSizeMillimeters || request.physical_height_mm > kMaxPhysicalSizeMillimeters)) {
        return "the physical size is out of range";
      }
      return std::nullopt;
    }
  }  // namespace

  const char *to_string(const MacDisplayStatus status) {
    switch (status) {
      case MacDisplayStatus::Success:
        return "success";
      case MacDisplayStatus::SessionLocked:
        return "session_locked";
      case MacDisplayStatus::DisplaysAsleep:
        return "displays_asleep";
      case MacDisplayStatus::Settling:
        return "settling";
      case MacDisplayStatus::RemovalPending:
        return "removal_pending";
      case MacDisplayStatus::InvalidRequest:
        return "invalid_request";
      case MacDisplayStatus::Unavailable:
        return "unavailable";
      case MacDisplayStatus::Failed:
        return "failed";
    }
    return "unknown";
  }

  MacVirtualDisplay::MacVirtualDisplay(std::shared_ptr<MacDisplaySystem> system, MacVirtualDisplayOptions options):
      system_ {std::move(system)},
      options_ {std::move(options)} {
    if (!system_) {
      throw std::invalid_argument {"MacVirtualDisplay needs a MacDisplaySystem"};
    }
    if (options_.diagnostics) {
      reporter_ = std::thread {[this]() {
        reporter_loop();
      }};
    }
    worker_ = std::thread {[this]() {
      worker_loop();
    }};
  }

  MacVirtualDisplay::~MacVirtualDisplay() {
    {
      std::lock_guard lock {mutex_};
      stop_ = true;
    }
    cv_.notify_all();
    worker_.join();

    // The worker is gone; finish whatever it didn't.
    if (os_display_id_) {
      if (pending_) {
        queue_report("Removing virtual display " + std::to_string(*os_display_id_) + " while its removal is pending.");
      }
      queue_removal();
    }
    if (removal_) {
      const auto offline = system_->remove_display(removal_->os_display_id);
      if (removal_->assertion_id) {
        system_->allow_display_sleep(*removal_->assertion_id);
      }
      queue_report("Virtual display " + std::to_string(removal_->os_display_id) + (offline ? " removed." : " is still online after its removal."));
    }

    // Deliver what's left, then stop the reporter.
    if (reporter_.joinable()) {
      {
        std::lock_guard lock {reports_mutex_};
        reports_stop_ = true;
      }
      reports_cv_.notify_all();
      reporter_.join();
    }
  }

  MacDisplayResult MacVirtualDisplay::create_temporary_display(const MacDisplayRequest &request) {
    return create_locked(request);
  }

  MacDisplayResult MacVirtualDisplay::create_locked(const MacDisplayRequest &request) {
    std::unique_lock lock {mutex_};
    // One creation at a time, reserved from before an earlier display's removal until the new display is up. A caller
    // that waited here decides against whatever display that creation left.
    cv_.wait(lock, [this]() {
      return !creating_;
    });

    if (!system_->is_available()) {
      return {MacDisplayStatus::Unavailable, {}, {}, {}, "CGVirtualDisplay isn't available on this version of macOS"};
    }
    if (const auto reason = invalid_reason(request)) {
      return {MacDisplayStatus::InvalidRequest, {}, {}, {}, *reason};
    }

    // The display already up adds and removes nothing, so it's fine even while locked. One that went offline is
    // replaced below.
    const bool offline = os_display_id_ && !system_->is_display_online(*os_display_id_);
    if (offline) {
      queue_report("Virtual display " + std::to_string(*os_display_id_) + " went offline; replacing it.");
    }
    if (os_display_id_ && request_ == request && !offline) {
      if (pending_) {
        queue_report("Keeping virtual display " + std::to_string(*os_display_id_) + " that was waiting for removal.");
        pending_ = false;
        safe_since_.reset();
        cv_.notify_all();
      }
      if (!assertion_id_) {
        assertion_id_ = system_->prevent_display_sleep();
      }
      return {MacDisplayStatus::Success, request.display_id, *os_display_id_, info_, {}, generation_};
    }

    const auto refuse_unsafe = [](const MacDisplayStatus status) -> MacDisplayResult {
      return {status, {}, {}, {}, status == MacDisplayStatus::SessionLocked ? "the session is locked" : "the displays are asleep"};
    };
    if (const auto status = unsafe_status()) {
      return refuse_unsafe(*status);
    }
    if (pending_) {
      // WindowServer needs a few seconds after an unlock; the worker removes the display once they've passed.
      return {MacDisplayStatus::Settling, {}, {}, {}, "virtual display " + std::to_string(*os_display_id_) + " is still being removed"};
    }
    const bool replacing = os_display_id_.has_value();
    if (replacing) {
      // Safe now (checked above), so it can go.
      queue_removal();
    }

    // A display with the same serial is refused while an earlier one is still online.
    creating_ = true;
    cv_.wait(lock, [this]() {
      return !removal_ && !removing_;
    });
    // The session can lock or the displays sleep while that removal runs.
    if (const auto status = unsafe_status()) {
      creating_ = false;
      cv_.notify_all();
      auto result = refuse_unsafe(*status);
      if (replacing) {
        // The earlier display is gone, so this isn't a refusal that leaves it in place.
        result.status = MacDisplayStatus::Failed;
      }
      return result;
    }

    // Display sleep is global, and usually locks the session.
    assertion_id_ = system_->prevent_display_sleep();
    const MacDisplayParams params {
      .width = request.width,
      .height = request.height,
      .refresh_rate_millihz = request.refresh_rate_millihz,
      .vendor_id = kMacVendorId,
      .product_id = product_code_from_display_id(request.display_id),
      .serial_number = serial_number_from_display_id(request.display_id),
      .display_name = request.display_name.empty() ? std::string {kDefaultMonitorName} : request.display_name,
      .physical_width_mm = request.physical_width_mm,
      .physical_height_mm = request.physical_height_mm,
    };
    lock.unlock();
    std::string detail;
    const auto os_display_id = system_->create_display(params, detail);
    const auto info = os_display_id ? system_->display_info(*os_display_id) : std::nullopt;
    lock.lock();
    creating_ = false;
    cv_.notify_all();

    if (!os_display_id) {
      allow_sleep();
      return {MacDisplayStatus::Failed, {}, {}, {}, detail};
    }

    os_display_id_ = os_display_id;
    request_ = request;
    info_ = info;
    ++generation_;
    queue_report("Virtual display " + std::to_string(*os_display_id) + " ready at " + describe(request) + ".");
    return {MacDisplayStatus::Success, request.display_id, *os_display_id, info, {}, generation_};
  }

  void MacVirtualDisplay::remove_temporary_display() {
    {
      std::lock_guard lock {mutex_};
      if (os_display_id_ && !pending_) {
        if (unsafe_status()) {
          // Keep it until removing it is safe, and let the Mac sleep meanwhile.
          queue_report("Keeping virtual display " + std::to_string(*os_display_id_) + " until the session is unlocked and awake.");
          pending_ = true;
          safe_since_.reset();
          allow_sleep();
        } else {
          queue_removal();
        }
        cv_.notify_all();
      }
    }
  }

  MacDisplayStatus MacVirtualDisplay::wake_displays() {
    // Held across the wake, so a release can't make a removal pending between the check and the wake.
    std::lock_guard lock {mutex_};
    if (pending_) {
      return MacDisplayStatus::RemovalPending;
    }
    return system_->wake_displays() ? MacDisplayStatus::Success : MacDisplayStatus::Failed;
  }

  std::optional<std::uint32_t> MacVirtualDisplay::os_display_id() const {
    std::lock_guard lock {mutex_};
    if (pending_) {
      return std::nullopt;
    }
    return os_display_id_;
  }

  std::optional<MacDisplayHandle> MacVirtualDisplay::current_display() const {
    MacDisplayHandle handle;
    {
      std::lock_guard lock {mutex_};
      if (pending_ || !os_display_id_) {
        return std::nullopt;
      }
      handle = {.os_display_id = *os_display_id_, .generation = generation_};
    }
    // Checked without the lock: it asks WindowServer.
    if (!system_->is_display_online(handle.os_display_id)) {
      return std::nullopt;
    }
    // A replacement can reuse the id while WindowServer is asked, so the display that was online may not be this one.
    std::lock_guard lock {mutex_};
    if (pending_ || os_display_id_ != handle.os_display_id || generation_ != handle.generation) {
      return std::nullopt;
    }
    return handle;
  }

  bool MacVirtualDisplay::is_removal_pending() const {
    std::lock_guard lock {mutex_};
    return pending_;
  }

  std::optional<MacDisplayStatus> MacVirtualDisplay::unsafe_status() const {
    if (system_->is_session_locked()) {
      return MacDisplayStatus::SessionLocked;
    }
    if (system_->are_displays_asleep()) {
      return MacDisplayStatus::DisplaysAsleep;
    }
    return std::nullopt;
  }

  void MacVirtualDisplay::queue_removal() {
    removal_ = Removal {.os_display_id = *os_display_id_, .assertion_id = std::exchange(assertion_id_, std::nullopt)};
    os_display_id_.reset();
    request_ = {};
    info_.reset();
    pending_ = false;
    safe_since_.reset();
    cv_.notify_all();
  }

  void MacVirtualDisplay::allow_sleep() {
    if (assertion_id_) {
      system_->allow_display_sleep(*assertion_id_);
      assertion_id_.reset();
    }
  }

  void MacVirtualDisplay::queue_report(std::string line) {
    if (!options_.diagnostics) {
      return;
    }
    {
      std::lock_guard lock {reports_mutex_};
      reports_.push_back(std::move(line));
    }
    reports_cv_.notify_one();
  }

  void MacVirtualDisplay::reporter_loop() {
    std::unique_lock lock {reports_mutex_};
    while (true) {
      reports_cv_.wait(lock, [this]() {
        return reports_stop_ || !reports_.empty();
      });
      if (reports_.empty()) {
        return;  // Stopping, with nothing left to deliver.
      }
      auto reports = std::exchange(reports_, {});
      lock.unlock();
      // No lock held, so the callback may call back in.
      for (const auto &line : reports) {
        try {
          options_.diagnostics(line);
        } catch (...) {
          // A throwing callback mustn't end the process or stop later reports; this is the thread's entry point.
        }
      }
      lock.lock();
    }
  }

  void MacVirtualDisplay::worker_loop() {
    std::unique_lock lock {mutex_};
    while (!stop_) {
      if (removal_) {
        const auto removal = *std::exchange(removal_, std::nullopt);
        removing_ = true;
        lock.unlock();

        queue_report("Removing virtual display " + std::to_string(removal.os_display_id) + ".");
        const auto offline = system_->remove_display(removal.os_display_id);
        // Display sleep stays off until it's gone.
        if (removal.assertion_id) {
          system_->allow_display_sleep(*removal.assertion_id);
        }
        queue_report("Virtual display " + std::to_string(removal.os_display_id) + (offline ? " removed." : " is still online after its removal."));

        lock.lock();
        removing_ = false;
        cv_.notify_all();
        continue;
      }

      if (pending_) {
        auto wait = options_.unlock_poll_interval;
        const auto now = std::chrono::steady_clock::now();
        if (unsafe_status()) {
          safe_since_.reset();
        } else if (!safe_since_) {
          safe_since_ = now;
          wait = std::min(wait, options_.after_unlock_delay);
        } else if (now - *safe_since_ >= options_.after_unlock_delay) {
          queue_removal();
          continue;
        } else {
          wait = std::min(wait, std::chrono::duration_cast<std::chrono::milliseconds>(options_.after_unlock_delay - (now - *safe_since_)) + std::chrono::milliseconds {1});
        }
        cv_.wait_for(lock, wait, [this]() {
          return stop_ || removal_ || !pending_;
        });
        continue;
      }

      cv_.wait(lock, [this]() {
        return stop_ || removal_ || pending_;
      });
    }
  }
}  // namespace virtual_display::driver

#endif
