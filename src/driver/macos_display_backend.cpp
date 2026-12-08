#if defined(__APPLE__)

  #include "virtual_display/driver/macos_display_backend.h"

  #include <cmath>
  #include <condition_variable>
  #include <mutex>
  #include <optional>
  #include <string>
  #include <utility>
  #include <vector>

namespace virtual_display::driver {
  namespace {
    struct Mapped {
      BackendStatus status;
      UnavailableReason reason;
    };

    Mapped map(const MacDisplayStatus status) {
      switch (status) {
        case MacDisplayStatus::Success:
          return {BackendStatus::Success, UnavailableReason::None};
        case MacDisplayStatus::SessionLocked:
          return {BackendStatus::TemporarilyUnavailable, UnavailableReason::SessionLocked};
        case MacDisplayStatus::DisplaysAsleep:
          return {BackendStatus::TemporarilyUnavailable, UnavailableReason::DisplaysAsleep};
        case MacDisplayStatus::Settling:
          return {BackendStatus::TemporarilyUnavailable, UnavailableReason::Settling};
        case MacDisplayStatus::RemovalPending:
          return {BackendStatus::TemporarilyUnavailable, UnavailableReason::RemovalPending};
        case MacDisplayStatus::InvalidRequest:
          return {BackendStatus::InvalidRequest, UnavailableReason::None};
        case MacDisplayStatus::Unavailable:
          return {BackendStatus::Unsupported, UnavailableReason::None};
        case MacDisplayStatus::Failed:
          break;
      }
      return {BackendStatus::Failed, UnavailableReason::None};
    }

    MacDisplayRequest to_mac(const TemporaryDisplayRequest &request) {
      return {
        .display_id = request.display_id,
        .width = request.mode.width,
        .height = request.mode.height,
        .refresh_rate_millihz = request.mode.refresh_rate_millihz,
        .display_name = request.display_name,
        .physical_width_mm = request.physical_size.width_mm,
        .physical_height_mm = request.physical_size.height_mm,
      };
    }

    /**
     * @brief The physical size macOS was given: the requested one, or the 96 ppi default.
     */
    PhysicalSize physical_size_of(const TemporaryDisplayRequest &request) {
      if (request.physical_size.width_mm != 0) {
        return request.physical_size;
      }
      constexpr double mm_per_pixel = 25.4 / 96.0;
      return {
        static_cast<std::uint32_t>(std::lround(request.mode.width * mm_per_pixel)),
        static_cast<std::uint32_t>(std::lround(request.mode.height * mm_per_pixel)),
      };
    }

    /**
     * @brief The physical size macOS reports, or the one it was given if it reports none.
     */
    PhysicalSize physical_size_of(const TemporaryDisplayRequest &request, const std::optional<MacDisplayInfo> &info) {
      if (info && info->physical_width_mm != 0 && info->physical_height_mm != 0) {
        return {info->physical_width_mm, info->physical_height_mm};
      }
      return physical_size_of(request);
    }

    /**
     * @brief The mode macOS reports, if it reports one with a refresh rate.
     */
    std::optional<DisplayMode> active_mode_of(const std::optional<MacDisplayInfo> &info) {
      if (!info || info->width == 0 || info->height == 0 || info->refresh_rate_millihz == 0) {
        return std::nullopt;
      }
      return DisplayMode {info->width, info->height, info->refresh_rate_millihz};
    }

    /**
     * @brief Keep a display whose removal is pending alive after its backend goes, so the removal still waits until
     *        it's safe. Deliberately never freed: at exit the display goes away with the process.
     */
    void keep_until_removed(std::shared_ptr<MacVirtualDisplay> display) {
      static auto *const mutex = new std::mutex;
      static auto *const kept = new std::vector<std::shared_ptr<MacVirtualDisplay>>;
      std::vector<std::shared_ptr<MacVirtualDisplay>> done;
      {
        std::lock_guard lock {*mutex};
        std::erase_if(*kept, [&done](auto &entry) {
          if (entry->is_removal_pending()) {
            return false;
          }
          done.push_back(std::move(entry));
          return true;
        });
        kept->push_back(std::move(display));
      }
      // done's displays are destroyed here, outside the lock.
    }

    class MacDisplayBackend final: public DisplayBackend, public std::enable_shared_from_this<MacDisplayBackend> {
    public:
      MacDisplayBackend(std::shared_ptr<MacDisplaySystem> system, MacVirtualDisplayOptions options):
          system_ {system},
          display_ {std::make_shared<MacVirtualDisplay>(std::move(system), std::move(options))} {
      }

      ~MacDisplayBackend() override {
        if (display_->is_removal_pending()) {
          keep_until_removed(std::move(display_));
        }
      }

      MacDisplayBackend(const MacDisplayBackend &) = delete;
      MacDisplayBackend &operator=(const MacDisplayBackend &) = delete;

      BackendCapabilities capabilities() const override {
        const bool available = system_->is_available();
        return {
          .availability = available ? BackendStatus::Success : BackendStatus::Unsupported,
          .max_displays = 1,
          .min_mode = {kMacMinWidth, kMacMinHeight, kMacMinRefreshRateMilliHz},
          .max_mode = {kMaxWidth, kMaxHeight, kMacMaxRefreshRateMilliHz},
          .identity = IdentityScope::PerDisplayId,
          .sets_physical_size = true,
          .hdr = HdrSupport::None,
          .hdr_min_nits = 0,
          .hdr_max_nits = 0,
          .hdr_default_nits = 0,
          .removed_with_process = true,
          .may_defer_removal = true,
          .needs_main_run_loop = true,
          .detail = available ? std::string {} : std::string {"CGVirtualDisplay isn't available on this version of macOS"},
        };
      }

      AcquireResult acquire(const TemporaryDisplayRequest &request) override;

      bool is_removal_pending() const override {
        return display_->is_removal_pending();
      }

      OperationResult wake_displays() override {
        const auto status = display_->wake_displays();
        const auto [mapped, reason] = map(status);
        return {.status = mapped, .reason = reason, .detail = status == MacDisplayStatus::Success ? std::string {} : std::string {to_string(status)}};
      }

      /**
       * @brief Create the display, or replace it at another mode. MacVirtualDisplay serializes these.
       */
      MacDisplayResult create(const TemporaryDisplayRequest &request) {
        return display_->create_temporary_display(to_mac(request));
      }

      std::optional<MacDisplayHandle> current_display() const {
        return display_->current_display();
      }

      void release() {
        display_->remove_temporary_display();
        std::lock_guard lock {mutex_};
        leased_id_.reset();
      }

    private:
      std::shared_ptr<MacDisplaySystem> system_;
      mutable std::mutex mutex_;
      std::optional<std::uint64_t> leased_id_ {};  ///< The display id a lease holds.
      std::shared_ptr<MacVirtualDisplay> display_;  ///< Handed to keep_until_removed if its removal is pending at destruction.
    };

    /**
     * @brief A lease on the backend's display.
     *
     * change_mode and release are serialized without holding mutex_ while MacVirtualDisplay runs, so display()
     * answers meanwhile. display() pairs the mode and size with the display they were reported for, by generation,
     * so it never mixes a new capture target with the old display's values, even if the two share a display id.
     */
    class MacDisplayLease final: public DisplayLease {
    public:
      MacDisplayLease(std::shared_ptr<MacDisplayBackend> backend, TemporaryDisplayRequest request, const MacDisplayResult &result):
          backend_ {std::move(backend)},
          request_ {std::move(request)},
          info_ {result.info},
          handle_ {.os_display_id = result.os_display_id, .generation = result.generation} {
      }

      ~MacDisplayLease() override {
        release();
      }

      MacDisplayLease(const MacDisplayLease &) = delete;
      MacDisplayLease &operator=(const MacDisplayLease &) = delete;

      TemporaryDisplay display() const override {
        std::lock_guard lock {mutex_};
        if (released_) {
          return {};
        }
        // The generation, not the CGDirectDisplayID: a replacement with the same identity can get the same id.
        const auto current = backend_->current_display();
        if (!current || *current != handle_) {
          // Gone, or replaced and change_mode hasn't recorded the new display's values yet.
          return {};
        }
        return {
          .display_id = request_.display_id,
          .mode = request_.mode,
          .active_mode = active_mode_of(info_),
          .physical_size = physical_size_of(request_, info_),
          .hdr_max_luminance_nits = 0,
          .target = {.name = std::to_string(handle_.os_display_id), .device = {}, .os_display_id = handle_.os_display_id, .adapter_luid = {}, .target_id = 0},
        };
      }

      OperationResult change_mode(const DisplayMode &mode) override {
        std::unique_lock lock {mutex_};
        cv_.wait(lock, [this]() {
          return !changing_;
        });
        if (released_) {
          return {.status = BackendStatus::InvalidRequest, .reason = UnavailableReason::None, .detail = "the lease was released"};
        }
        auto request = request_;
        request.mode = mode;
        changing_ = true;
        lock.unlock();

        // MacVirtualDisplay keeps an identical display, even while locked, and replaces a different one once safe.
        const auto result = backend_->create(request);

        lock.lock();
        changing_ = false;
        if (result.ok()) {
          request_ = std::move(request);
          info_ = result.info;
          handle_ = {.os_display_id = result.os_display_id, .generation = result.generation};
        }
        const bool release_now = std::exchange(release_deferred_, false);
        cv_.notify_all();
        lock.unlock();
        if (release_now) {
          backend_->release();
        }
        const auto [status, reason] = map(result.status);
        return {.status = status, .reason = reason, .detail = result.detail};
      }

      void release() override {
        {
          std::lock_guard lock {mutex_};
          if (std::exchange(released_, true)) {
            return;
          }
          if (changing_) {
            // The display may be coming up; change_mode gives it back when it returns.
            release_deferred_ = true;
            return;
          }
        }
        backend_->release();
      }

    private:
      std::shared_ptr<MacDisplayBackend> backend_;
      mutable std::mutex mutex_;
      std::condition_variable cv_;
      TemporaryDisplayRequest request_;
      std::optional<MacDisplayInfo> info_;  ///< What macOS reported for the display.
      MacDisplayHandle handle_ {};  ///< The display request_ and info_ describe.
      bool changing_ {false};  ///< change_mode is running without mutex_.
      bool released_ {false};
      bool release_deferred_ {false};  ///< release() came during change_mode, which gives the display back.
    };

    AcquireResult MacDisplayBackend::acquire(const TemporaryDisplayRequest &request) {
      const auto refuse = [](const BackendStatus status, const UnavailableReason reason, std::string detail) {
        return AcquireResult {.status = status, .reason = reason, .lease = nullptr, .detail = std::move(detail)};
      };
      const auto capabilities = this->capabilities();
      if (!capabilities.available()) {
        return refuse(capabilities.availability, UnavailableReason::None, capabilities.detail);
      }
      if (auto reason = validate_request(request, capabilities); !reason.empty()) {
        return refuse(BackendStatus::InvalidRequest, UnavailableReason::None, std::move(reason));
      }
      {
        std::lock_guard lock {mutex_};
        if (leased_id_) {
          return *leased_id_ == request.display_id ? refuse(BackendStatus::AlreadyExists, UnavailableReason::None, "the display id is leased") : refuse(BackendStatus::LimitReached, UnavailableReason::None, "the backend holds as many displays as it supports");
        }
        // Claimed before creating, so a second caller is refused instead of replacing this display.
        leased_id_ = request.display_id;
      }
      const auto result = create(request);
      const auto [status, reason] = map(result.status);
      if (!result.ok()) {
        std::lock_guard lock {mutex_};
        leased_id_.reset();
        return refuse(status, reason, result.detail);
      }
      return {.status = status, .reason = reason, .lease = std::make_unique<MacDisplayLease>(shared_from_this(), request, result), .detail = {}};
    }
  }  // namespace

  std::shared_ptr<DisplayBackend> make_macos_display_backend(std::shared_ptr<MacDisplaySystem> system, MacVirtualDisplayOptions options) {
    return std::make_shared<MacDisplayBackend>(std::move(system), std::move(options));
  }
}  // namespace virtual_display::driver

#endif
