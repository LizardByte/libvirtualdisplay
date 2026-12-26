#if defined(VDD_ENABLE_KWIN_BACKEND)

  #include "virtual_display/driver/kwin_display_backend.h"

  #include <algorithm>
  #include <array>
  #include <charconv>
  #include <chrono>
  #include <condition_variable>
  #include <cstdint>
  #include <mutex>
  #include <optional>
  #include <string>
  #include <string_view>
  #include <utility>
  #include <vector>

namespace virtual_display::driver {
  namespace {
    /**
     * @brief When an operation that starts now must be done. Undoing it and removing the output have limits of their own.
     */
    KwinDeadline operation_deadline() {
      return std::chrono::steady_clock::now() + std::chrono::seconds(10);
    }

    std::string output_name_for(const std::uint64_t display_id) {
      std::array<char, 16> buffer {};
      const auto [ptr, ec] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), display_id, 16);
      (void) ec;
      std::string name {"Virtual-vd-"};
      name.append(buffer.data(), ptr);
      return name;
    }

    std::string description_for(const TemporaryDisplayRequest &request) {
      return request.display_name.empty() ? std::string {kDefaultMonitorName} : request.display_name;
    }

    /**
     * @brief The next multiple of 1000 above a value. As a total, it is larger than the active size, as CVT needs.
     */
    std::uint32_t next_thousand_above(const std::uint32_t value) {
      return ((value / 1000u) + 1u) * 1000u;
    }

    /**
     * @brief Make timings for which KWin's CvtModeline::refreshRate() gives the exact refresh rate.
     *
     * KWin divides the clock by both totals. With totals in whole thousands, the division has no remainder.
     */
    KwinModeTimings make_mode_timings(const DisplayMode &mode) {
      const auto htotal = static_cast<std::uint16_t>(next_thousand_above(mode.width));
      const auto vtotal = static_cast<std::uint16_t>(next_thousand_above(mode.height));
      const auto dot_clock_khz = static_cast<std::uint32_t>(static_cast<std::uint64_t>(mode.refresh_rate_millihz) * (htotal / 1000u) * (vtotal / 1000u));
      return {
        .dot_clock_khz = dot_clock_khz,
        .hdisplay = static_cast<std::uint16_t>(mode.width),
        .hsync_start = static_cast<std::uint16_t>(mode.width),
        .hsync_end = static_cast<std::uint16_t>(mode.width),
        .htotal = htotal,
        .hskew = 0,
        .vdisplay = static_cast<std::uint16_t>(mode.height),
        .vsync_start = static_cast<std::uint16_t>(mode.height),
        .vsync_end = static_cast<std::uint16_t>(mode.height),
        .vtotal = vtotal,
        .vscan = 0,
        .flags = 0,
      };
    }

    /**
     * @brief Check a mode against the limits that this backend reports.
     * @param mode The mode to check.
     * @return True if a request can have this mode.
     */
    bool is_supported_mode(const DisplayMode &mode) {
      return mode.width >= kKwinMinWidth && mode.width <= kKwinMaxWidth && mode.height >= kKwinMinHeight && mode.height <= kKwinMaxHeight && mode.refresh_rate_millihz >= kKwinMinRefreshRateMilliHz && mode.refresh_rate_millihz <= kKwinMaxRefreshRateMilliHz;
    }

    /**
     * @brief Check for timings that make_mode_timings() gives for a supported mode. KWin saves custom modes, so an
     *        earlier process can have left one. Real CVT timings have sync pulses, which these do not.
     * @param custom_mode The custom mode to check.
     * @return True if this backend can have added the custom mode for a request.
     */
    bool is_our_custom_mode(const KwinCustomMode &custom_mode) {
      return custom_mode.timings && is_supported_mode(custom_mode.mode) && *custom_mode.timings == make_mode_timings(custom_mode.mode);
    }

    /**
     * @brief Describe why KWin cannot make an output now. A missing connection has the same reason as a locked session.
     */
    std::string describe_unavailable(const UnavailableReason reason) {
      return reason == UnavailableReason::SessionLocked ? "no active KWin Wayland session, or no connection to it" : to_string(reason);
    }

    class KwinDisplayBackend final: public DisplayBackend, public std::enable_shared_from_this<KwinDisplayBackend> {
    public:
      KwinDisplayBackend(std::shared_ptr<KwinOutputSystem> system, DisplayBackendOptions options):
          system_ {std::move(system)},
          options_ {std::move(options)} {
      }

      BackendCapabilities capabilities() const override {
        return capabilities(operation_deadline());
      }

      BackendCapabilities capabilities(KwinDeadline deadline) const {
        const auto availability = system_->availability(deadline);
        return {
          .availability = availability.status,
          .max_displays = 1,
          .min_mode = {kKwinMinWidth, kKwinMinHeight, kKwinMinRefreshRateMilliHz},
          .max_mode = {kKwinMaxWidth, kKwinMaxHeight, kKwinMaxRefreshRateMilliHz},
          .identity = IdentityScope::PerSlot,
          .sets_physical_size = false,
          .hdr = HdrSupport::None,
          .hdr_min_nits = 0,
          .hdr_max_nits = 0,
          .hdr_default_nits = 0,
          .removed_with_process = true,
          .may_defer_removal = false,
          .needs_main_run_loop = false,
          .detail = availability.detail,
        };
      }

      // An exception would leave an output without an owner. If memory runs out, the process ends and KWin removes the output.
      AcquireResult acquire(const TemporaryDisplayRequest &request) noexcept override;

      bool is_removal_pending() const override {
        return false;
      }

      void emit_diagnostic(const std::string &line) const {
        if (!options_.diagnostics) {
          return;
        }
        try {
          options_.diagnostics(line);
        } catch (...) {  // NOSONAR(cpp:S2738): The host's callback must not break a display's ownership.
        }
      }

      UnavailableReason unavailable_reason(KwinDeadline deadline) const {
        return system_->unavailable_reason(deadline);
      }

      std::optional<KwinOutputState> output(const std::string_view name) const {
        return system_->output(name);
      }

      /**
       * @brief Create an output at the mode of a request. After a failure, no output is left behind.
       */
      OperationResult make_output(const std::string_view name, const TemporaryDisplayRequest &request, KwinDeadline deadline) {
        const auto created = system_->create_output(name, description_for(request), request.mode.width, request.mode.height, deadline);
        if (!created.ok()) {
          return created;
        }
        const auto applied = apply_mode(name, request.mode, deadline);
        if (!applied.ok()) {
          remove_output(name);
        }
        return applied;
      }

      void cleanup_custom_modes(const std::string_view name, KwinDeadline deadline) {
        const auto state = system_->output(name);
        if (!state) {
          return;
        }
        const auto foreign = filter_foreign_custom_modes(state->custom_modes);
        if (foreign.size() != state->custom_modes.size()) {
          const auto result = system_->set_custom_modes(name, foreign, deadline);
          if (!result.ok()) {
            std::scoped_lock lock {mutex_};
            cleanup_diagnostic_ = "KWin custom mode cleanup failed for " + std::string {name} + ": " + result.detail;
            return;
          }
        }
        rollback_mode_.reset();
      }

      /**
       * @brief Report a failed cleanup. Call it when the operation is complete, because the host can use the lease again.
       */
      void emit_cleanup_diagnostic() {
        std::string line;
        {
          std::scoped_lock lock {mutex_};
          line = std::exchange(cleanup_diagnostic_, {});
        }
        if (!line.empty()) {
          emit_diagnostic(line);
        }
      }

      OperationResult apply_mode(const std::string_view name, const DisplayMode &mode, KwinDeadline deadline) {
        const auto state = system_->output(name);
        if (!state) {
          return {.status = BackendStatus::Failed, .reason = UnavailableReason::None, .detail = "the KWin output disappeared before setting its mode"};
        }
        auto custom_modes = filter_foreign_custom_modes(state->custom_modes);
        const auto target_timings = make_mode_timings(mode);
        const KwinCustomMode target {.mode = mode, .timings = target_timings};
        // A rollback can go back to a mode that another tool added.
        if (std::ranges::find(custom_modes, target) == custom_modes.end()) {
          if (!is_supported_mode(mode)) {
            rollback_mode_ = target;
          }
          custom_modes.push_back(target);
        }

        const auto result = system_->set_mode(name, custom_modes, target_timings, deadline);
        if (!result.ok()) {
          return result;
        }
        const auto applied = system_->output(name);
        if (applied && !applied->enabled) {
          return {.status = BackendStatus::Failed, .reason = UnavailableReason::None, .detail = "KWin did not enable the output"};
        }
        if (!applied || applied->current_mode != mode) {
          return {.status = BackendStatus::Failed, .reason = UnavailableReason::None, .detail = "KWin reports " + (applied && applied->current_mode ? describe(*applied->current_mode) : "no mode") + " instead of " + describe(mode)};
        }
        return {.status = BackendStatus::Success, .reason = UnavailableReason::None, .detail = {}};
      }

      /**
       * @brief Go back to the mode before a failed change, or remove the output if it is not at that mode afterwards.
       * @param name Output name.
       * @param mode The mode before the change.
       * @return True if the output is at that mode, false if it was removed.
       */
      [[nodiscard]] bool restore_mode(const std::string_view name, const DisplayMode &mode) {
        if (apply_mode(name, mode, operation_deadline()).ok()) {
          return true;
        }
        // KWin can reject both changes and leave the output as it was.
        if (const auto state = system_->output(name); state && state->enabled && state->current_mode == mode) {
          return true;
        }
        remove_output(name);
        return false;
      }

      /**
       * @brief Remove an output, with its own time limit so that it also works after an operation that ran late.
       */
      void remove_output(const std::string_view name) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        cleanup_custom_modes(name, deadline);
        system_->close_output(name, deadline);
      }

      /**
       * @brief Note that the lease was released, although its output is still there.
       */
      void begin_release() {
        std::scoped_lock lock {mutex_};
        closing_ = true;
      }

      void release_output(const std::string_view name) {
        remove_output(name);
        {
          // Clear the lease id after closing so a racing acquire never sees the closing output as AlreadyExists.
          std::scoped_lock lock {mutex_};
          leased_id_.reset();
          closing_ = false;
        }
        emit_cleanup_diagnostic();
        emit_diagnostic("KWin output " + std::string {name} + " released");
      }

    private:
      /**
       * @brief The custom modes that other tools set. KWin shares them between outputs without an EDID, so keep them.
       * @param modes All custom modes of the output.
       * @return The modes that this backend did not add.
       */
      std::vector<KwinCustomMode> filter_foreign_custom_modes(std::vector<KwinCustomMode> modes) const {
        std::erase_if(modes, [this](const KwinCustomMode &custom_mode) {
          return custom_mode == rollback_mode_ || is_our_custom_mode(custom_mode);
        });
        return modes;
      }

      std::shared_ptr<KwinOutputSystem> system_;
      DisplayBackendOptions options_;
      mutable std::mutex mutex_;
      std::string cleanup_diagnostic_;  ///< Not reported yet.
      std::optional<KwinCustomMode> rollback_mode_ {};  ///< A mode outside the limits that a rollback added, until a cleanup removes it. Only the operation in progress on the output uses it, without the lock.
      std::optional<std::uint64_t> leased_id_ {};
      bool closing_ {false};  ///< Whether the lease was released, but its output is still being removed.
    };

    class KwinDisplayLease final: public DisplayLease {
    public:
      KwinDisplayLease(std::shared_ptr<KwinDisplayBackend> backend, TemporaryDisplayRequest request, std::string output_name):
          backend_ {std::move(backend)},
          output_name_ {std::move(output_name)},
          request_ {std::move(request)} {
      }

      ~KwinDisplayLease() override {
        release();
      }

      KwinDisplayLease(const KwinDisplayLease &) = delete;
      KwinDisplayLease &operator=(const KwinDisplayLease &) = delete;

      TemporaryDisplay display() const override {
        // Hold the lock for the lookup too, because the next lease can use the same output name.
        std::scoped_lock lock {mutex_};
        if (released_) {
          return {};
        }
        const auto state = backend_->output(output_name_);
        if (!state || !state->enabled) {
          return {};
        }
        return {
          .display_id = request_.display_id,
          .mode = request_.mode,
          .active_mode = state->current_mode,
          .physical_size = state->physical_size,
          .hdr_max_luminance_nits = 0,
          .target = {.name = output_name_, .device = {}, .os_display_id = 0, .adapter_luid = {}, .target_id = 0},
        };
      }

      OperationResult change_mode(const DisplayMode &mode) noexcept override {
        std::unique_lock lock {mutex_};
        cv_.wait(lock, [this]() {
          return !changing_;
        });
        if (released_) {
          return {.status = BackendStatus::InvalidRequest, .reason = UnavailableReason::None, .detail = "the lease was released"};
        }
        auto next_request = request_;
        const auto previous_mode = request_.mode;
        next_request.mode = mode;
        changing_ = true;
        lock.unlock();
        // The time starts after the wait, because a change that runs late costs the output.
        const auto deadline = operation_deadline();

        const auto finish_change = [&](const bool succeeded, const OperationResult &result) {
          bool release_now = false;
          {
            std::scoped_lock finish_lock {mutex_};
            if (succeeded) {
              request_ = std::move(next_request);
            }
            changing_ = false;
            release_now = std::exchange(release_deferred_, false);
          }
          cv_.notify_all();
          if (release_now) {
            backend_->release_output(output_name_);
          } else if (succeeded) {
            backend_->emit_diagnostic("KWin output " + output_name_ + " changed to " + describe(mode));
          }
          backend_->emit_cleanup_diagnostic();
          return result;
        };

        auto state = backend_->output(output_name_);
        if (state && state->enabled && state->current_mode == mode && is_supported_mode(mode)) {
          // Something else can have selected this mode, so the lease must record it.
          return finish_change(mode != previous_mode, {.status = BackendStatus::Success, .reason = UnavailableReason::None, .detail = {}});
        }
        const auto caps = backend_->capabilities(deadline);
        if (auto reason = validate_request(next_request, caps); !reason.empty()) {
          return finish_change(false, {.status = BackendStatus::InvalidRequest, .reason = UnavailableReason::None, .detail = std::move(reason)});
        }
        if (!caps.available()) {
          return finish_change(false, {.status = caps.availability, .reason = UnavailableReason::None, .detail = caps.detail});
        }
        if (const auto unavailable = backend_->unavailable_reason(deadline); unavailable != UnavailableReason::None) {
          return finish_change(false, {.status = BackendStatus::TemporarilyUnavailable, .reason = unavailable, .detail = describe_unavailable(unavailable)});
        }

        // The checks above can find out that KWin removed the output.
        state = backend_->output(output_name_);
        if (state && state->enabled) {
          // Something else can have selected another mode, which a failed change must keep.
          const auto undo_mode = state->current_mode.value_or(previous_mode);
          const auto applied = backend_->apply_mode(output_name_, mode, deadline);
          if (!applied.ok() && !is_released() && !backend_->restore_mode(output_name_, undo_mode)) {
            // Only Failed tells the host that the display can be gone.
            return finish_change(false, {.status = BackendStatus::Failed, .reason = UnavailableReason::None, .detail = applied.detail + " (the output was lost because its earlier mode could not be restored)"});
          }
          return finish_change(applied.ok(), applied);
        }

        backend_->remove_output(output_name_);
        if (is_released()) {
          return finish_change(false, {.status = BackendStatus::InvalidRequest, .reason = UnavailableReason::None, .detail = "the lease was released"});
        }
        const auto made = backend_->make_output(output_name_, next_request, deadline);
        return finish_change(made.ok(), made);
      }

      void release() noexcept override {
        {
          std::scoped_lock lock {mutex_};
          if (std::exchange(released_, true)) {
            return;
          }
          backend_->begin_release();
          if (changing_) {
            release_deferred_ = true;
            return;
          }
        }
        backend_->release_output(output_name_);
      }

    private:
      bool is_released() const {
        std::scoped_lock lock {mutex_};
        return released_;
      }

      std::shared_ptr<KwinDisplayBackend> backend_;
      const std::string output_name_;
      mutable std::mutex mutex_;
      std::condition_variable cv_;
      TemporaryDisplayRequest request_;
      bool changing_ {false};
      bool released_ {false};
      bool release_deferred_ {false};
    };

    AcquireResult KwinDisplayBackend::acquire(const TemporaryDisplayRequest &request) noexcept {
      const auto refuse = [](const BackendStatus status, const UnavailableReason reason, std::string detail) {
        return AcquireResult {.status = status, .reason = reason, .lease = nullptr, .detail = std::move(detail)};
      };

      const auto deadline = operation_deadline();
      const auto caps = capabilities(deadline);
      if (!caps.available()) {
        return refuse(caps.availability, UnavailableReason::None, caps.detail);
      }
      if (auto reason = validate_request(request, caps); !reason.empty()) {
        return refuse(BackendStatus::InvalidRequest, UnavailableReason::None, std::move(reason));
      }

      {
        std::scoped_lock lock {mutex_};
        if (closing_) {
          return refuse(BackendStatus::TemporarilyUnavailable, UnavailableReason::Settling, to_string(UnavailableReason::Settling));
        }
        if (leased_id_) {
          return *leased_id_ == request.display_id ? refuse(BackendStatus::AlreadyExists, UnavailableReason::None, "the display id is leased") : refuse(BackendStatus::LimitReached, UnavailableReason::None, "the backend holds as many displays as it supports");
        }
        leased_id_ = request.display_id;
      }

      const auto release_claim = [this]() {
        std::scoped_lock lock {mutex_};
        leased_id_.reset();
      };

      if (const auto unavailable = system_->unavailable_reason(deadline); unavailable != UnavailableReason::None) {
        release_claim();
        return refuse(BackendStatus::TemporarilyUnavailable, unavailable, describe_unavailable(unavailable));
      }

      const auto name = output_name_for(request.display_id);
      const auto made = make_output(name, request, deadline);
      if (!made.ok()) {
        release_claim();
        emit_cleanup_diagnostic();
        return refuse(made.status, made.reason, made.detail);
      }

      auto lease = std::make_unique<KwinDisplayLease>(shared_from_this(), request, name);
      emit_diagnostic("KWin output " + name + " ready at " + describe(request.mode));
      return {.status = BackendStatus::Success, .reason = UnavailableReason::None, .lease = std::move(lease), .detail = {}};
    }
  }  // namespace

  std::shared_ptr<DisplayBackend> make_kwin_display_backend(std::shared_ptr<KwinOutputSystem> system, DisplayBackendOptions options) {
    return std::make_shared<KwinDisplayBackend>(std::move(system), std::move(options));
  }
}  // namespace virtual_display::driver

#endif
