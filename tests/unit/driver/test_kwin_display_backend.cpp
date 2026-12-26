#if defined(VDD_ENABLE_KWIN_BACKEND)

  #include "display_backend_contract.h"
  #include "virtual_display/driver/kwin_display_backend.h"

  #include <atomic>
  #include <cstdint>
  #include <functional>
  #include <future>
  #include <lizardbyte/common/testing.h>
  #include <map>
  #include <mutex>
  #include <optional>
  #include <stdexcept>
  #include <string>
  #include <string_view>
  #include <utility>
  #include <vector>

namespace vdd = virtual_display::driver;

namespace {
  // Mirrors KWin CvtModeline::refreshRate() (kwin@v6.8.4:src/core/output.cpp:77-94).
  std::uint32_t kwin_refresh_rate(const vdd::KwinModeTimings &timings) {
    if (timings.htotal == 0 || timings.vtotal == 0) {
      return 0;
    }
    std::uint64_t rate = (static_cast<std::uint64_t>(timings.dot_clock_khz) * 1'000'000ULL / timings.htotal + timings.vtotal / 2) / timings.vtotal;
    constexpr std::uint32_t kInterlace = 1u << 4;
    constexpr std::uint32_t kDblScan = 1u << 5;
    if ((timings.flags & kInterlace) != 0) {
      rate *= 2;
    }
    if ((timings.flags & kDblScan) != 0) {
      rate /= 2;
    }
    if (timings.vscan > 1) {
      rate /= timings.vscan;
    }
    return static_cast<std::uint32_t>(rate);
  }

  class FakeKwinOutputSystem final: public vdd::KwinOutputSystem {
  public:
    struct OutputRecord {
      bool owned {true};
      bool enabled {true};
      std::optional<vdd::DisplayMode> current_mode {};
      std::vector<vdd::KwinCustomMode> custom_modes {};
    };

    vdd::KwinAvailability availability(vdd::KwinDeadline) const override {
      std::scoped_lock lock {mutex_};
      ++availability_calls_;
      return availability_;
    }

    vdd::UnavailableReason unavailable_reason(vdd::KwinDeadline) const override {
      std::scoped_lock lock {mutex_};
      if (std::exchange(loses_outputs_on_check_, false)) {
        outputs_.clear();
      }
      return unavailable_;
    }

    vdd::OperationResult create_output(const std::string_view name, const std::string_view description, const std::uint32_t width, const std::uint32_t height, vdd::KwinDeadline) override {
      std::scoped_lock lock {mutex_};
      ++create_calls_;
      call_log_.push_back("create_output:" + std::string {name});
      last_description_ = std::string {description};
      disconnected_ = false;
      if (fail_next_create_or_set_mode_) {
        fail_next_create_or_set_mode_ = false;
        return {.status = vdd::BackendStatus::Failed, .reason = vdd::UnavailableReason::None, .detail = "scripted create failure"};
      }
      if (next_create_failure_) {
        auto failure = std::move(*next_create_failure_);
        next_create_failure_.reset();
        return failure;
      }
      if (outputs_.contains(std::string {name})) {
        return {.status = vdd::BackendStatus::AlreadyExists, .reason = vdd::UnavailableReason::None, .detail = "name in use"};
      }
      const auto initial_mode = saved_mode_.value_or(vdd::DisplayMode {width, height, 60'000});
      outputs_[std::string {name}] = OutputRecord {
        .owned = true,
        .enabled = true,
        .current_mode = initial_mode,
        .custom_modes = saved_custom_modes_,
      };
      return {.status = vdd::BackendStatus::Success, .reason = vdd::UnavailableReason::None, .detail = {}};
    }

    vdd::OperationResult set_mode(const std::string_view name, const std::vector<vdd::KwinCustomMode> &custom_modes, const vdd::KwinModeTimings &target_timings, vdd::KwinDeadline) override {
      std::function<void()> hook;
      {
        std::scoped_lock lock {mutex_};
        hook = on_set_mode_;
      }
      if (hook) {
        hook();
      }

      std::scoped_lock lock {mutex_};
      call_log_.push_back("set_mode:" + std::string {name});
      last_target_timings_ = target_timings;

      if (disconnected_) {
        return {.status = vdd::BackendStatus::Failed, .reason = vdd::UnavailableReason::None, .detail = "KWin connection broken"};
      }
      if (fail_next_create_or_set_mode_) {
        fail_next_create_or_set_mode_ = false;
        return {.status = vdd::BackendStatus::Failed, .reason = vdd::UnavailableReason::None, .detail = "scripted set_mode failure"};
      }
      if (next_set_mode_failure_) {
        auto failure = std::move(*next_set_mode_failure_);
        next_set_mode_failure_.reset();
        return failure;
      }
      const auto it = outputs_.find(std::string {name});
      if (it == outputs_.end()) {
        return {.status = vdd::BackendStatus::Failed, .reason = vdd::UnavailableReason::None, .detail = "output not found"};
      }

      if (target_timings.hdisplay == 0 || target_timings.vdisplay == 0 || target_timings.htotal == 0 || target_timings.vtotal == 0 || target_timings.dot_clock_khz == 0) {
        return {.status = vdd::BackendStatus::Failed, .reason = vdd::UnavailableReason::None, .detail = "invalid mode timings"};
      }

      std::vector<vdd::KwinCustomMode> applied_modes;
      applied_modes.reserve(custom_modes.size());
      std::optional<vdd::DisplayMode> matched_mode;
      for (const auto &entry : custom_modes) {
        if (entry.timings) {
          const auto computed_rate = kwin_refresh_rate(*entry.timings);
          const vdd::DisplayMode computed {entry.timings->hdisplay, entry.timings->vdisplay, computed_rate};
          applied_modes.push_back({.mode = computed, .timings = entry.timings});
          if (*entry.timings == target_timings) {
            matched_mode = computed;
          }
        } else {
          applied_modes.push_back(entry);
        }
      }

      saved_custom_modes_ = applied_modes;
      it->second.custom_modes = applied_modes;
      if (matched_mode) {
        it->second.current_mode = *matched_mode;
        saved_mode_ = *matched_mode;
      }

      if (next_reported_mode_override_) {
        const auto reported = *next_reported_mode_override_;
        next_reported_mode_override_.reset();
        it->second.current_mode = reported;
      }
      return {.status = vdd::BackendStatus::Success, .reason = vdd::UnavailableReason::None, .detail = {}};
    }

    vdd::OperationResult set_custom_modes(const std::string_view name, const std::vector<vdd::KwinCustomMode> &custom_modes, vdd::KwinDeadline) override {
      std::scoped_lock lock {mutex_};
      ++set_custom_modes_calls_;
      call_log_.push_back("set_custom_modes:" + std::string {name});
      if (disconnected_) {
        return {.status = vdd::BackendStatus::Failed, .reason = vdd::UnavailableReason::None, .detail = "KWin connection broken"};
      }
      if (next_set_custom_modes_failure_) {
        auto failure = std::move(*next_set_custom_modes_failure_);
        next_set_custom_modes_failure_.reset();
        return failure;
      }
      const auto it = outputs_.find(std::string {name});
      if (it == outputs_.end()) {
        return {.status = vdd::BackendStatus::Failed, .reason = vdd::UnavailableReason::None, .detail = "output not found"};
      }
      saved_custom_modes_ = custom_modes;
      it->second.custom_modes = custom_modes;
      return {.status = vdd::BackendStatus::Success, .reason = vdd::UnavailableReason::None, .detail = {}};
    }

    std::optional<vdd::KwinOutputState> output(const std::string_view name) const override {
      std::function<void()> hook;
      {
        std::scoped_lock lock {mutex_};
        hook = std::exchange(on_next_output_, {});
      }
      if (hook) {
        hook();
      }

      std::scoped_lock lock {mutex_};
      if (disconnected_) {
        return std::nullopt;
      }
      const auto it = outputs_.find(std::string {name});
      if (it == outputs_.end() || !it->second.owned) {
        return std::nullopt;
      }
      return vdd::KwinOutputState {
        .enabled = it->second.enabled,
        .current_mode = it->second.current_mode,
        .custom_modes = it->second.custom_modes,
        .physical_size = {300, 200},
      };
    }

    void close_output(const std::string_view name, const vdd::KwinDeadline deadline) override {
      std::function<void()> hook;
      {
        std::scoped_lock lock {mutex_};
        hook = std::exchange(on_next_close_, {});
      }
      if (hook) {
        hook();
      }

      std::scoped_lock lock {mutex_};
      close_deadline_ = deadline;
      ++close_calls_;
      call_log_.push_back("close_output:" + std::string {name});
      const auto it = outputs_.find(std::string {name});
      if (it != outputs_.end() && it->second.owned) {
        outputs_.erase(it);
      }
    }

    std::optional<vdd::KwinDeadline> close_deadline() const {
      std::scoped_lock lock {mutex_};
      return close_deadline_;
    }

    void set_availability(const vdd::BackendStatus status, std::string detail = {}) {
      std::scoped_lock lock {mutex_};
      availability_ = {.status = status, .detail = std::move(detail)};
    }

    void set_unavailable(const vdd::UnavailableReason reason) {
      std::scoped_lock lock {mutex_};
      unavailable_ = reason;
    }

    void set_saved_state(std::optional<vdd::DisplayMode> saved_mode, std::vector<vdd::KwinCustomMode> custom_modes) {
      std::scoped_lock lock {mutex_};
      saved_mode_ = saved_mode;
      saved_custom_modes_ = std::move(custom_modes);
    }

    std::vector<vdd::KwinCustomMode> saved_custom_modes() const {
      std::scoped_lock lock {mutex_};
      return saved_custom_modes_;
    }

    void add_foreign_output(const std::string_view name, const vdd::DisplayMode mode) {
      std::scoped_lock lock {mutex_};
      outputs_[std::string {name}] = OutputRecord {
        .owned = false,
        .enabled = true,
        .current_mode = mode,
        .custom_modes = {},
      };
    }

    /// The next availability check finds out that KWin restarted.
    void lose_outputs_on_next_check() {
      std::scoped_lock lock {mutex_};
      loses_outputs_on_check_ = true;
    }

    void remove_output_externally(const std::string_view name) {
      std::scoped_lock lock {mutex_};
      outputs_.erase(std::string {name});
    }

    void disable_output_externally(const std::string_view name) {
      std::scoped_lock lock {mutex_};
      if (const auto it = outputs_.find(std::string {name}); it != outputs_.end()) {
        it->second.enabled = false;
      }
    }

    void select_mode_externally(const std::string_view name, const vdd::DisplayMode mode) {
      std::scoped_lock lock {mutex_};
      outputs_.at(std::string {name}).current_mode = mode;
    }

    void break_connection() {
      std::scoped_lock lock {mutex_};
      disconnected_ = true;
      for (auto it = outputs_.begin(); it != outputs_.end();) {
        if (it->second.owned) {
          it = outputs_.erase(it);
        } else {
          ++it;
        }
      }
    }

    void fail_next_create_output(const vdd::BackendStatus status, std::string detail) {
      std::scoped_lock lock {mutex_};
      next_create_failure_ = vdd::OperationResult {.status = status, .reason = vdd::UnavailableReason::None, .detail = std::move(detail)};
    }

    void fail_next_set_mode(const vdd::BackendStatus status, std::string detail, const vdd::UnavailableReason reason = vdd::UnavailableReason::None) {
      std::scoped_lock lock {mutex_};
      next_set_mode_failure_ = vdd::OperationResult {.status = status, .reason = reason, .detail = std::move(detail)};
    }

    void fail_next_set_custom_modes(const vdd::BackendStatus status, std::string detail) {
      std::scoped_lock lock {mutex_};
      next_set_custom_modes_failure_ = vdd::OperationResult {.status = status, .reason = vdd::UnavailableReason::None, .detail = std::move(detail)};
    }

    void fail_next_create_or_set_mode() {
      std::scoped_lock lock {mutex_};
      fail_next_create_or_set_mode_ = true;
    }

    void override_next_reported_mode(const std::optional<vdd::DisplayMode> mode) {
      std::scoped_lock lock {mutex_};
      next_reported_mode_override_ = mode;
    }

    void set_on_set_mode(std::function<void()> hook) {
      std::scoped_lock lock {mutex_};
      on_set_mode_ = std::move(hook);
    }

    void set_on_next_close(std::function<void()> hook) {
      std::scoped_lock lock {mutex_};
      on_next_close_ = std::move(hook);
    }

    void set_on_next_output(std::function<void()> hook) {
      std::scoped_lock lock {mutex_};
      on_next_output_ = std::move(hook);
    }

    int availability_calls() const {
      std::scoped_lock lock {mutex_};
      return availability_calls_;
    }

    std::size_t owned_output_count() const {
      std::scoped_lock lock {mutex_};
      std::size_t count = 0;
      for (const auto &[_, record] : outputs_) {
        if (record.owned) {
          ++count;
        }
      }
      return count;
    }

    bool has_output(const std::string_view name) const {
      std::scoped_lock lock {mutex_};
      return outputs_.contains(std::string {name});
    }

    int create_calls() const {
      std::scoped_lock lock {mutex_};
      return create_calls_;
    }

    int set_custom_modes_calls() const {
      std::scoped_lock lock {mutex_};
      return set_custom_modes_calls_;
    }

    int close_calls() const {
      std::scoped_lock lock {mutex_};
      return close_calls_;
    }

    std::string last_description() const {
      std::scoped_lock lock {mutex_};
      return last_description_;
    }

    vdd::KwinModeTimings last_target_timings() const {
      std::scoped_lock lock {mutex_};
      return last_target_timings_;
    }

    std::vector<std::string> call_log() const {
      std::scoped_lock lock {mutex_};
      return call_log_;
    }

  private:
    mutable std::mutex mutex_;
    std::optional<vdd::KwinDeadline> close_deadline_;
    vdd::KwinAvailability availability_ {.status = vdd::BackendStatus::Success, .detail = {}};
    vdd::UnavailableReason unavailable_ {vdd::UnavailableReason::None};
    mutable std::map<std::string, OutputRecord> outputs_;
    std::optional<vdd::DisplayMode> saved_mode_;
    std::vector<vdd::KwinCustomMode> saved_custom_modes_;
    bool disconnected_ {false};
    bool fail_next_create_or_set_mode_ {false};
    std::optional<vdd::OperationResult> next_create_failure_;
    std::optional<vdd::OperationResult> next_set_mode_failure_;
    std::optional<vdd::OperationResult> next_set_custom_modes_failure_;
    std::optional<std::optional<vdd::DisplayMode>> next_reported_mode_override_;
    std::function<void()> on_set_mode_;
    std::function<void()> on_next_close_;
    mutable bool loses_outputs_on_check_ {false};
    mutable std::function<void()> on_next_output_;
    mutable int availability_calls_ {0};
    int create_calls_ {0};
    int set_custom_modes_calls_ {0};
    int close_calls_ {0};
    std::string last_description_;
    vdd::KwinModeTimings last_target_timings_ {};
    std::vector<std::string> call_log_;
  };

  class KwinHarness final: public vdd::testing::BackendHarness {
  public:
    KwinHarness():
        system_ {std::make_shared<FakeKwinOutputSystem>()},
        backend_ {vdd::make_kwin_display_backend(system_)} {
    }

    std::shared_ptr<vdd::DisplayBackend> backend() override {
      return backend_;
    }

    void drop_backend() override {
      backend_.reset();
    }

    void set_unavailable(const vdd::UnavailableReason reason) override {
      system_->set_unavailable(reason);
    }

    bool wait_for_display_count(const std::size_t count) override {
      return system_->owned_output_count() == count;
    }

    std::chrono::milliseconds settle_time() const override {
      return std::chrono::milliseconds {0};
    }

    bool fail_next_create() override {
      system_->fail_next_create_or_set_mode();
      return true;
    }

  private:
    std::shared_ptr<FakeKwinOutputSystem> system_;
    std::shared_ptr<vdd::DisplayBackend> backend_;
  };

  std::unique_ptr<vdd::testing::BackendHarness> make_kwin_harness() {
    return std::make_unique<KwinHarness>();
  }

  vdd::TemporaryDisplayRequest request(const std::uint64_t display_id = 0x1234) {
    return {.display_id = display_id, .mode = {1920, 1080, 60'000}, .display_name = "Test", .physical_size = {}, .hdr_max_luminance_nits = 0};
  }

  /// A mode above the refresh rate limit, with the timings that this backend would make for it.
  vdd::KwinCustomMode mode_above_limit() {
    return {
      .mode = {1920, 1080, 360'000},
      .timings = vdd::KwinModeTimings {
        .dot_clock_khz = 1'440'000,
        .hdisplay = 1920,
        .hsync_start = 1920,
        .hsync_end = 1920,
        .htotal = 2000,
        .hskew = 0,
        .vdisplay = 1080,
        .vsync_start = 1080,
        .vsync_end = 1080,
        .vtotal = 2000,
        .vscan = 0,
        .flags = 0,
      },
    };
  }
}  // namespace

namespace virtual_display::driver::testing {
  INSTANTIATE_TEST_SUITE_P(Kwin, DisplayBackendContract, ::testing::Values(&make_kwin_harness), harness_name);
}  // namespace virtual_display::driver::testing

TEST(KwinDisplayBackend, ReportsKwinCapabilitiesAndLimits) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const auto backend = vdd::make_kwin_display_backend(system);
  const auto capabilities = backend->capabilities();
  EXPECT_TRUE(capabilities.available());
  EXPECT_EQ(capabilities.max_displays, 1u);
  EXPECT_EQ(capabilities.min_mode, (vdd::DisplayMode {200, 200, 24'000}));
  EXPECT_EQ(capabilities.max_mode, (vdd::DisplayMode {8192, 8192, 240'000}));
  EXPECT_EQ(capabilities.identity, vdd::IdentityScope::PerSlot);
  EXPECT_FALSE(capabilities.sets_physical_size);
  EXPECT_EQ(capabilities.hdr, vdd::HdrSupport::None);
  EXPECT_EQ(capabilities.hdr_min_nits, 0u);
  EXPECT_EQ(capabilities.hdr_max_nits, 0u);
  EXPECT_EQ(capabilities.hdr_default_nits, 0u);
  EXPECT_TRUE(capabilities.removed_with_process);
  EXPECT_FALSE(capabilities.may_defer_removal);
  EXPECT_FALSE(capabilities.needs_main_run_loop);
  EXPECT_FALSE(backend->is_removal_pending());

  for (const auto status : {vdd::BackendStatus::Unsupported, vdd::BackendStatus::Incompatible, vdd::BackendStatus::PermissionDenied, vdd::BackendStatus::NotInstalled}) {
    system->set_availability(status, "missing protocol");
    const auto unavailable_caps = backend->capabilities();
    EXPECT_EQ(unavailable_caps.availability, status);
    EXPECT_EQ(unavailable_caps.detail, "missing protocol");
    const auto result = backend->acquire(request());
    EXPECT_EQ(result.status, status);
    EXPECT_EQ(result.detail, "missing protocol");
  }
}

TEST(KwinDisplayBackend, ChangeModeWithoutTheProtocolKeepsTheDisplay) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const auto backend = vdd::make_kwin_display_backend(system);
  const auto acquired = backend->acquire(request());
  ASSERT_TRUE(acquired.ok()) << acquired.detail;

  system->set_availability(vdd::BackendStatus::PermissionDenied, "missing protocol");
  const auto changed = acquired.lease->change_mode({2560, 1440, 120'000});
  EXPECT_EQ(changed.status, vdd::BackendStatus::PermissionDenied);
  EXPECT_EQ(changed.detail, "missing protocol");
  EXPECT_EQ(acquired.lease->display().active_mode, request().mode);
}

TEST(KwinDisplayBackend, FormatsOutputNameTargetDescriptionAndPhysicalSize) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const auto backend = vdd::make_kwin_display_backend(system);

  auto req = request(1);
  req.display_name.clear();
  auto first = backend->acquire(req);
  ASSERT_TRUE(first.ok()) << first.detail;
  auto display = first.lease->display();
  EXPECT_EQ(display.target.name, "Virtual-vd-1");
  EXPECT_TRUE(display.target.device.empty());
  EXPECT_EQ(display.target.os_display_id, 0u);
  EXPECT_EQ(display.target.adapter_luid, (vdd::AdapterLuid {}));
  EXPECT_EQ(display.target.target_id, 0u);
  EXPECT_EQ(system->last_description(), "LizardByte VD");
  EXPECT_EQ(display.physical_size, (vdd::PhysicalSize {300, 200}));
  ASSERT_TRUE(first.lease->change_mode({2560, 1440, 120'000}).ok());
  first.lease.reset();

  auto hex_req = request(0xdeadbeef01234567ULL);
  hex_req.display_name = "Sunshine Living Room";
  const auto second = backend->acquire(hex_req);
  ASSERT_TRUE(second.ok()) << second.detail;
  EXPECT_EQ(second.lease->display().target.name, "Virtual-vd-deadbeef01234567");
  EXPECT_EQ(system->last_description(), "Sunshine Living Room");
}

TEST(KwinDisplayBackend, GeneratesExactTimingsForCommonFractionalAndBoundaryRates) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const auto backend = vdd::make_kwin_display_backend(system);

  struct Case {
    vdd::DisplayMode mode;
    std::uint16_t expected_htotal;
    std::uint16_t expected_vtotal;
    std::uint32_t expected_clock_khz;
  };

  const std::vector<Case> cases {
    {{2504, 2256, 60'000}, 3000, 3000, 540'000},
    {{3840, 2160, 120'000}, 4000, 3000, 1'440'000},
    {{1920, 1080, 59'940}, 2000, 2000, 239'760},
    {{2000, 1000, 60'000}, 3000, 2000, 360'000},
    {{200, 200, 24'000}, 1000, 1000, 24'000},
    {{8192, 8192, 240'000}, 9000, 9000, 19'440'000},
  };

  auto req = request();
  req.mode = cases.front().mode;
  auto lease_result = backend->acquire(req);
  ASSERT_TRUE(lease_result.ok()) << lease_result.detail;

  for (std::size_t i = 0; i < cases.size(); ++i) {
    if (i > 0) {
      const auto changed = lease_result.lease->change_mode(cases[i].mode);
      ASSERT_TRUE(changed.ok()) << changed.detail;
    }
    const auto timings = system->last_target_timings();
    EXPECT_EQ(timings.hdisplay, cases[i].mode.width);
    EXPECT_EQ(timings.vdisplay, cases[i].mode.height);
    EXPECT_EQ(timings.htotal, cases[i].expected_htotal);
    EXPECT_EQ(timings.vtotal, cases[i].expected_vtotal);
    EXPECT_GT(timings.htotal, timings.hdisplay);
    EXPECT_GT(timings.vtotal, timings.vdisplay);
    EXPECT_EQ(timings.dot_clock_khz, cases[i].expected_clock_khz);
    EXPECT_EQ(timings.flags, 0u);
    EXPECT_EQ(timings.vscan, 0u);
    EXPECT_EQ(timings.hskew, 0u);
    EXPECT_EQ(kwin_refresh_rate(timings), cases[i].mode.refresh_rate_millihz);
    EXPECT_EQ(lease_result.lease->display().active_mode, cases[i].mode);
  }
}

TEST(KwinDisplayBackend, AcquireCorrectsSavedKwinState) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const vdd::KwinModeTimings stale_timings {
    .dot_clock_khz = 360'000,
    .hdisplay = 1080,
    .hsync_start = 1080,
    .hsync_end = 1080,
    .htotal = 2000,
    .hskew = 0,
    .vdisplay = 2400,
    .vsync_start = 2400,
    .vsync_end = 2400,
    .vtotal = 3000,
    .vscan = 0,
    .flags = 0,
  };
  system->set_saved_state(vdd::DisplayMode {1080, 2400, 60'000}, {{.mode = {1080, 2400, 60'000}, .timings = stale_timings}});

  const auto backend = vdd::make_kwin_display_backend(system);
  auto req = request();
  req.mode = {3840, 2160, 120'000};
  const auto result = backend->acquire(req);
  ASSERT_TRUE(result.ok()) << result.detail;

  const auto display = result.lease->display();
  EXPECT_EQ(display.mode, req.mode);
  EXPECT_EQ(display.active_mode, req.mode);
  ASSERT_EQ(system->saved_custom_modes().size(), 1u);
  EXPECT_EQ(system->saved_custom_modes().front().mode, req.mode);
}

TEST(KwinDisplayBackend, AcquireReadbackMismatchFailsAndCleansUpOutput) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const auto backend = vdd::make_kwin_display_backend(system);

  auto req = request();
  req.mode = {1920, 1080, 59'940};

  system->override_next_reported_mode(vdd::DisplayMode {1920, 1080, 60'000});
  const auto mismatch = backend->acquire(req);
  EXPECT_EQ(mismatch.status, vdd::BackendStatus::Failed);
  EXPECT_EQ(mismatch.lease, nullptr);
  EXPECT_NE(mismatch.detail.find("1920x1080@60"), std::string::npos);
  EXPECT_EQ(system->owned_output_count(), 0u);
  EXPECT_EQ(system->close_calls(), 1);
  EXPECT_TRUE(system->saved_custom_modes().empty());

  system->override_next_reported_mode(std::nullopt);
  const auto missing_mode = backend->acquire(req);
  EXPECT_EQ(missing_mode.status, vdd::BackendStatus::Failed);
  EXPECT_EQ(missing_mode.lease, nullptr);
  EXPECT_EQ(system->owned_output_count(), 0u);
  EXPECT_EQ(system->close_calls(), 2);

  EXPECT_TRUE(backend->acquire(req).ok());
}

TEST(KwinDisplayBackend, FailedCreateAndFailedSetModeDuringAcquireCleanUp) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const auto backend = vdd::make_kwin_display_backend(system);

  system->fail_next_create_output(vdd::BackendStatus::Failed, "screencast rejected");
  const auto create_failed = backend->acquire(request());
  EXPECT_EQ(create_failed.status, vdd::BackendStatus::Failed);
  EXPECT_EQ(create_failed.lease, nullptr);
  EXPECT_EQ(system->owned_output_count(), 0u);

  system->fail_next_set_mode(vdd::BackendStatus::Failed, "apply failed");
  const auto mode_failed = backend->acquire(request());
  EXPECT_EQ(mode_failed.status, vdd::BackendStatus::Failed);
  EXPECT_EQ(mode_failed.lease, nullptr);
  EXPECT_EQ(system->owned_output_count(), 0u);
  EXPECT_EQ(system->close_calls(), 1);

  EXPECT_TRUE(backend->acquire(request()).ok());
}

TEST(KwinDisplayBackend, ChangeModeWorksInPlaceAndChecksReadback) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const auto backend = vdd::make_kwin_display_backend(system);

  const auto acquired = backend->acquire(request());
  ASSERT_TRUE(acquired.ok()) << acquired.detail;
  const auto target = acquired.lease->display().target;
  EXPECT_EQ(system->create_calls(), 1);

  ASSERT_TRUE(acquired.lease->change_mode({2560, 1440, 120'000}).ok());
  EXPECT_EQ(system->create_calls(), 1);
  EXPECT_EQ(system->close_calls(), 0);
  EXPECT_EQ(acquired.lease->display().target, target);
  EXPECT_EQ(acquired.lease->display().active_mode, (vdd::DisplayMode {2560, 1440, 120'000}));
  EXPECT_EQ(system->saved_custom_modes().size(), 1u);

  system->override_next_reported_mode(vdd::DisplayMode {1280, 720, 60'000});
  const auto failed = acquired.lease->change_mode({1280, 720, 59'940});
  EXPECT_EQ(failed.status, vdd::BackendStatus::Failed);
  EXPECT_EQ(acquired.lease->display().mode, (vdd::DisplayMode {2560, 1440, 120'000}));
  EXPECT_EQ(acquired.lease->display().active_mode, (vdd::DisplayMode {2560, 1440, 120'000}));
}

TEST(KwinDisplayBackend, ChangeModeRestoresModeThatSomethingElseChanged) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const auto backend = vdd::make_kwin_display_backend(system);

  const auto acquired = backend->acquire(request(0x1234));
  ASSERT_TRUE(acquired.ok()) << acquired.detail;
  system->select_mode_externally("Virtual-vd-1234", {1280, 720, 60'000});
  EXPECT_EQ(acquired.lease->display().active_mode, (vdd::DisplayMode {1280, 720, 60'000}));

  ASSERT_TRUE(acquired.lease->change_mode(request().mode).ok());
  EXPECT_EQ(acquired.lease->display().active_mode, request().mode);
  EXPECT_EQ(system->create_calls(), 1);
}

TEST(KwinDisplayBackend, FailedChangeThatCannotBeUndoneRemovesTheOutput) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const auto backend = vdd::make_kwin_display_backend(system);

  const auto acquired = backend->acquire(request(0x1234));
  ASSERT_TRUE(acquired.ok()) << acquired.detail;
  system->set_on_set_mode([&system]() {
    system->override_next_reported_mode(vdd::DisplayMode {640, 480, 60'000});
  });
  EXPECT_EQ(acquired.lease->change_mode({1280, 720, 60'000}).status, vdd::BackendStatus::Failed);
  EXPECT_EQ(system->owned_output_count(), 0u);
  EXPECT_TRUE(acquired.lease->display().target.name.empty());

  system->set_on_set_mode({});
  EXPECT_TRUE(acquired.lease->change_mode({1280, 720, 60'000}).ok());
}

TEST(KwinDisplayBackend, RollbackThatLosesTheOutputReportsFailed) {
  struct Case {
    vdd::BackendStatus status;
    vdd::UnavailableReason reason;
  };

  for (const auto &[status, reason] : {Case {vdd::BackendStatus::InvalidRequest, vdd::UnavailableReason::None}, Case {vdd::BackendStatus::TemporarilyUnavailable, vdd::UnavailableReason::BackendBusy}}) {
    SCOPED_TRACE(vdd::to_string(status));
    const auto system = std::make_shared<FakeKwinOutputSystem>();
    const auto backend = vdd::make_kwin_display_backend(system);
    const auto acquired = backend->acquire(request(0x1234));
    ASSERT_TRUE(acquired.ok()) << acquired.detail;

    // KWin changes the mode before it rejects the change, then rejects the rollback too.
    int calls = 0;
    system->set_on_set_mode([&]() {
      if (++calls == 1) {
        system->select_mode_externally("Virtual-vd-1234", {640, 480, 60'000});
        system->fail_next_set_mode(status, "selection rejected", reason);
      } else {
        system->fail_next_set_mode(vdd::BackendStatus::Failed, "rollback rejected");
      }
    });
    const auto changed = acquired.lease->change_mode({1280, 720, 60'000});
    EXPECT_EQ(calls, 2);
    EXPECT_EQ(changed.status, vdd::BackendStatus::Failed);
    EXPECT_EQ(changed.reason, vdd::UnavailableReason::None);
    EXPECT_NE(changed.detail.find("selection rejected"), std::string::npos) << changed.detail;
    EXPECT_EQ(system->owned_output_count(), 0u);
    EXPECT_TRUE(acquired.lease->display().target.name.empty());

    system->set_on_set_mode({});
    EXPECT_TRUE(acquired.lease->change_mode({1280, 720, 60'000}).ok());
  }
}

TEST(KwinDisplayBackend, RejectedChangeThatKeepsTheOutputReportsTheOriginalResult) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const auto backend = vdd::make_kwin_display_backend(system);
  const auto acquired = backend->acquire(request(0x1234));
  ASSERT_TRUE(acquired.ok()) << acquired.detail;

  // KWin rejects the change and the rollback, but the output stays as it was.
  system->set_on_set_mode([&system]() {
    system->fail_next_set_mode(vdd::BackendStatus::TemporarilyUnavailable, "busy", vdd::UnavailableReason::BackendBusy);
  });
  const auto changed = acquired.lease->change_mode({1280, 720, 60'000});
  EXPECT_EQ(changed.status, vdd::BackendStatus::TemporarilyUnavailable);
  EXPECT_EQ(changed.reason, vdd::UnavailableReason::BackendBusy);
  EXPECT_EQ(acquired.lease->display().target.name, "Virtual-vd-1234");
  EXPECT_EQ(acquired.lease->display().active_mode, request().mode);
}

TEST(KwinDisplayBackend, ModeThatSomethingElseSelectedSucceedsWhileUnavailable) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const auto backend = vdd::make_kwin_display_backend(system);
  const auto acquired = backend->acquire(request(0x1234));
  ASSERT_TRUE(acquired.ok()) << acquired.detail;

  const vdd::DisplayMode selected {1280, 720, 60'000};
  system->select_mode_externally("Virtual-vd-1234", selected);
  system->set_unavailable(vdd::UnavailableReason::SessionLocked);
  const auto calls_before = system->call_log();
  const auto availability_calls_before = system->availability_calls();
  const auto changed = acquired.lease->change_mode(selected);
  EXPECT_TRUE(changed.ok()) << changed.detail;
  EXPECT_EQ(system->call_log(), calls_before);
  EXPECT_EQ(system->availability_calls(), availability_calls_before);
  EXPECT_EQ(acquired.lease->display().mode, selected);
  EXPECT_EQ(acquired.lease->display().active_mode, selected);

  const vdd::DisplayMode unsupported {1920, 1080, 360'000};
  system->select_mode_externally("Virtual-vd-1234", unsupported);
  EXPECT_EQ(acquired.lease->change_mode(unsupported).status, vdd::BackendStatus::InvalidRequest);
  EXPECT_EQ(acquired.lease->display().mode, selected);
}

TEST(KwinDisplayBackend, DisplayStaysVisibleDuringModeChange) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const auto backend = vdd::make_kwin_display_backend(system);

  const auto acquired = backend->acquire(request(0x1234));
  ASSERT_TRUE(acquired.ok()) << acquired.detail;
  std::string name;
  system->set_on_set_mode([&]() {
    name = acquired.lease->display().target.name;
  });
  EXPECT_TRUE(acquired.lease->change_mode({1280, 720, 60'000}).ok());
  EXPECT_EQ(name, "Virtual-vd-1234");
}

TEST(KwinDisplayBackend, IgnoresExceptionsFromDiagnostics) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const auto backend = vdd::make_kwin_display_backend(system, {.diagnostics = [](const std::string &) {
                                                        throw std::runtime_error {"log file is full"};
                                                      }});

  auto acquired = backend->acquire(request());
  ASSERT_TRUE(acquired.ok()) << acquired.detail;
  acquired.lease.reset();
  EXPECT_EQ(system->owned_output_count(), 0u);
}

TEST(KwinDisplayBackend, ForeignOutputWithSameNameReturnsAlreadyExists) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  system->add_foreign_output("Virtual-vd-1234", {1920, 1080, 60'000});
  const auto backend = vdd::make_kwin_display_backend(system);

  const auto refused = backend->acquire(request(0x1234));
  EXPECT_EQ(refused.status, vdd::BackendStatus::AlreadyExists);
  EXPECT_EQ(refused.lease, nullptr);
  EXPECT_EQ(system->owned_output_count(), 0u);
  EXPECT_EQ(system->close_calls(), 0);
  EXPECT_TRUE(system->has_output("Virtual-vd-1234"));

  const auto other = backend->acquire(request(0x5678));
  EXPECT_TRUE(other.ok()) << other.detail;
}

TEST(KwinDisplayBackend, MissingSessionIsNotReportedOnlyAsLocked) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const auto backend = vdd::make_kwin_display_backend(system);
  auto acquired = backend->acquire(request(0x1234));
  ASSERT_TRUE(acquired.ok()) << acquired.detail;
  system->set_unavailable(vdd::UnavailableReason::SessionLocked);
  const auto changed = acquired.lease->change_mode({2560, 1440, 120'000});
  EXPECT_EQ(changed.reason, vdd::UnavailableReason::SessionLocked);
  EXPECT_NE(changed.detail.find("no connection"), std::string::npos) << changed.detail;

  acquired.lease.reset();
  acquired = backend->acquire(request(0x1234));
  EXPECT_EQ(acquired.reason, vdd::UnavailableReason::SessionLocked);
  EXPECT_NE(acquired.detail.find("no connection"), std::string::npos) << acquired.detail;
}

TEST(KwinDisplayBackend, RemovedOrDisabledDeviceEmptiesDisplayAndChangeModeRecreates) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const auto backend = vdd::make_kwin_display_backend(system);

  auto acquired = backend->acquire(request(0x1234));
  ASSERT_TRUE(acquired.ok()) << acquired.detail;
  const auto initial_mode = request(0x1234).mode;

  system->remove_output_externally("Virtual-vd-1234");
  EXPECT_TRUE(acquired.lease->display().target.name.empty());
  EXPECT_EQ(backend->acquire(request(0x1234)).status, vdd::BackendStatus::AlreadyExists);
  EXPECT_EQ(backend->acquire(request(0x9999)).status, vdd::BackendStatus::LimitReached);

  ASSERT_TRUE(acquired.lease->change_mode(initial_mode).ok());
  EXPECT_EQ(system->create_calls(), 2);
  EXPECT_EQ(acquired.lease->display().target.name, "Virtual-vd-1234");
  EXPECT_EQ(acquired.lease->display().active_mode, initial_mode);

  system->disable_output_externally("Virtual-vd-1234");
  EXPECT_TRUE(acquired.lease->display().target.name.empty());
  ASSERT_TRUE(acquired.lease->change_mode(initial_mode).ok());
  EXPECT_EQ(system->create_calls(), 3);

  system->lose_outputs_on_next_check();
  ASSERT_TRUE(acquired.lease->change_mode({2560, 1440, 120'000}).ok());
  EXPECT_EQ(system->create_calls(), 4);
  ASSERT_TRUE(acquired.lease->change_mode(initial_mode).ok());
  EXPECT_EQ(acquired.lease->display().target.name, "Virtual-vd-1234");
}

TEST(KwinDisplayBackend, BrokenConnectionEmptiesDisplayAndChangeModeReconnects) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const auto backend = vdd::make_kwin_display_backend(system);

  auto acquired = backend->acquire(request(0x1234));
  ASSERT_TRUE(acquired.ok()) << acquired.detail;

  system->break_connection();
  EXPECT_TRUE(acquired.lease->display().target.name.empty());

  ASSERT_TRUE(acquired.lease->change_mode(request(0x1234).mode).ok());
  EXPECT_EQ(system->create_calls(), 2);
  EXPECT_EQ(acquired.lease->display().target.name, "Virtual-vd-1234");

  system->break_connection();
  system->fail_next_set_mode(vdd::BackendStatus::Failed, "mode apply failed after reconnect");
  const auto failed_reconnect = acquired.lease->change_mode({2560, 1440, 120'000});
  EXPECT_EQ(failed_reconnect.status, vdd::BackendStatus::Failed);
  EXPECT_TRUE(system->saved_custom_modes().empty());
  EXPECT_EQ(system->owned_output_count(), 0u);
  EXPECT_TRUE(acquired.lease->display().target.name.empty());

  ASSERT_TRUE(acquired.lease->change_mode({2560, 1440, 120'000}).ok());
  EXPECT_EQ(acquired.lease->display().active_mode, (vdd::DisplayMode {2560, 1440, 120'000}));
}

TEST(KwinDisplayBackend, PreservesOtherToolsCustomModesAcrossAcquireChangeModeAndRelease) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const vdd::KwinModeTimings foreign_cvt_timings {
    .dot_clock_khz = 148'500,
    .hdisplay = 1920,
    .hsync_start = 2008,
    .hsync_end = 2052,
    .htotal = 2200,
    .hskew = 0,
    .vdisplay = 1080,
    .vsync_start = 1084,
    .vsync_end = 1089,
    .vtotal = 1125,
    .vscan = 0,
    .flags = 0,
  };
  const vdd::KwinCustomMode foreign_cvt {.mode = {1920, 1080, 60'000}, .timings = foreign_cvt_timings};
  const vdd::KwinCustomMode foreign_no_cvt {.mode = {1280, 720, 59'973}, .timings = std::nullopt};
  const vdd::KwinModeTimings stale_our_timings {
    .dot_clock_khz = 240'000,
    .hdisplay = 1600,
    .hsync_start = 1600,
    .hsync_end = 1600,
    .htotal = 2000,
    .hskew = 0,
    .vdisplay = 900,
    .vsync_start = 900,
    .vsync_end = 900,
    .vtotal = 1000,
    .vscan = 0,
    .flags = 0,
  };
  const vdd::KwinCustomMode stale_our_mode {.mode = {1600, 900, 120'000}, .timings = stale_our_timings};
  system->set_saved_state(std::nullopt, {foreign_cvt, foreign_no_cvt, stale_our_mode});

  const auto backend = vdd::make_kwin_display_backend(system);
  auto acquired = backend->acquire(request(0x1234));
  ASSERT_TRUE(acquired.ok()) << acquired.detail;
  ASSERT_EQ(system->saved_custom_modes().size(), 3u);
  EXPECT_EQ(system->saved_custom_modes()[0], foreign_cvt);
  EXPECT_EQ(system->saved_custom_modes()[1], foreign_no_cvt);
  EXPECT_EQ(system->saved_custom_modes()[2].mode, request(0x1234).mode);

  ASSERT_TRUE(acquired.lease->change_mode({2560, 1440, 120'000}).ok());
  ASSERT_EQ(system->saved_custom_modes().size(), 3u);
  EXPECT_EQ(system->saved_custom_modes()[0], foreign_cvt);
  EXPECT_EQ(system->saved_custom_modes()[1], foreign_no_cvt);
  EXPECT_EQ(system->saved_custom_modes()[2].mode, (vdd::DisplayMode {2560, 1440, 120'000}));

  acquired.lease->release();
  EXPECT_EQ(system->saved_custom_modes(), (std::vector<vdd::KwinCustomMode> {foreign_cvt, foreign_no_cvt}));

  const auto log = system->call_log();
  ASSERT_GE(log.size(), 2u);
  EXPECT_EQ(log[log.size() - 2], "set_custom_modes:Virtual-vd-1234");
  EXPECT_EQ(log[log.size() - 1], "close_output:Virtual-vd-1234");
}

TEST(KwinDisplayBackend, KeepsSavedModeAboveTheRequestLimits) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  system->set_saved_state(std::nullopt, {mode_above_limit()});
  const auto backend = vdd::make_kwin_display_backend(system);

  const auto acquired = backend->acquire(request(0x1234));
  ASSERT_TRUE(acquired.ok()) << acquired.detail;
  acquired.lease->release();
  EXPECT_EQ(system->saved_custom_modes(), std::vector {mode_above_limit()});
}

TEST(KwinDisplayBackend, RollbackReusesSavedModeAboveTheRequestLimits) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  system->set_saved_state(std::nullopt, {mode_above_limit()});
  const auto backend = vdd::make_kwin_display_backend(system);

  const auto acquired = backend->acquire(request(0x1234));
  ASSERT_TRUE(acquired.ok()) << acquired.detail;
  system->select_mode_externally("Virtual-vd-1234", mode_above_limit().mode);
  system->fail_next_set_mode(vdd::BackendStatus::Failed, "apply failed");
  EXPECT_FALSE(acquired.lease->change_mode({1280, 720, 60'000}).ok());
  EXPECT_EQ(acquired.lease->display().active_mode, mode_above_limit().mode);
  EXPECT_EQ(system->saved_custom_modes(), std::vector {mode_above_limit()});

  acquired.lease->release();
  EXPECT_EQ(system->saved_custom_modes(), std::vector {mode_above_limit()});
}

TEST(KwinDisplayBackend, RemovesTheModeThatRollbackAdded) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const auto backend = vdd::make_kwin_display_backend(system);

  auto acquired = backend->acquire(request(0x1234));
  ASSERT_TRUE(acquired.ok()) << acquired.detail;
  const auto roll_back_above_limit = [&]() {
    system->select_mode_externally("Virtual-vd-1234", mode_above_limit().mode);
    system->fail_next_set_mode(vdd::BackendStatus::Failed, "apply failed");
    EXPECT_FALSE(acquired.lease->change_mode({1280, 720, 60'000}).ok());
    EXPECT_EQ(acquired.lease->display().active_mode, mode_above_limit().mode);
    EXPECT_EQ(system->saved_custom_modes(), std::vector {mode_above_limit()});
  };
  roll_back_above_limit();
  acquired.lease->release();
  EXPECT_TRUE(system->saved_custom_modes().empty());

  // KWin keeps the mode if the cleanup fails. The next lease removes it.
  acquired = backend->acquire(request(0x1234));
  ASSERT_TRUE(acquired.ok()) << acquired.detail;
  roll_back_above_limit();
  system->fail_next_set_custom_modes(vdd::BackendStatus::Failed, "cleanup rejected");
  acquired.lease->release();
  EXPECT_EQ(system->saved_custom_modes(), std::vector {mode_above_limit()});
  acquired = backend->acquire(request(0x1234));
  ASSERT_TRUE(acquired.ok()) << acquired.detail;
  acquired.lease->release();
  EXPECT_TRUE(system->saved_custom_modes().empty());
}

TEST(KwinDisplayBackend, FailedCleanupApplyStillReleasesOutput) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const auto backend = vdd::make_kwin_display_backend(system);

  auto acquired = backend->acquire(request(0x1234));
  ASSERT_TRUE(acquired.ok()) << acquired.detail;
  system->fail_next_set_custom_modes(vdd::BackendStatus::Failed, "cleanup rejected");

  acquired.lease->release();
  EXPECT_EQ(system->set_custom_modes_calls(), 1);
  EXPECT_EQ(system->close_calls(), 1);
  EXPECT_EQ(system->owned_output_count(), 0u);
  EXPECT_TRUE(acquired.lease->display().target.name.empty());
  EXPECT_TRUE(backend->acquire(request(0x1234)).ok());
}

TEST(KwinDisplayBackend, DiagnosticsMayCallIntoBackendAndLeaseWithoutDeadlock) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  std::shared_ptr<vdd::DisplayBackend> backend;
  std::atomic<vdd::DisplayLease *> lease {nullptr};
  std::atomic<int> lines {0};
  std::atomic<bool> released_from_callback {false};

  backend = vdd::make_kwin_display_backend(system, {.diagnostics = [&](const std::string &line) {
                                             static_cast<void>(backend->is_removal_pending());
                                             ++lines;
                                             auto *const current = lease.load();
                                             if (current && line.find("changed to 2560x1440") != std::string::npos) {
                                               static_cast<void>(current->display());
                                               current->release();
                                               released_from_callback = true;
                                             }
                                           }});

  auto acquired = backend->acquire(request(0x1234));
  ASSERT_TRUE(acquired.ok()) << acquired.detail;
  lease = acquired.lease.get();
  EXPECT_TRUE(acquired.lease->change_mode({2560, 1440, 60'000}).ok());
  EXPECT_TRUE(released_from_callback.load());
  EXPECT_EQ(system->owned_output_count(), 0u);
  EXPECT_GE(lines.load(), 2);
  lease = nullptr;
  EXPECT_TRUE(backend->acquire(request(0x1234)).ok());
}

TEST(KwinDisplayBackend, ReleaseDuringChangeModeDefersCloseUntilChangeCompletes) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const auto backend = vdd::make_kwin_display_backend(system);

  auto acquired = backend->acquire(request(0x1234));
  ASSERT_TRUE(acquired.ok()) << acquired.detail;

  std::promise<void> entered_set_mode;
  std::promise<void> allow_set_mode_finish;
  auto finish_future = allow_set_mode_finish.get_future().share();
  std::atomic<bool> once {true};
  system->set_on_set_mode([&]() {
    if (once.exchange(false)) {
      entered_set_mode.set_value();
      finish_future.wait();
    }
  });

  auto change_future = std::async(std::launch::async, [&]() {
    return acquired.lease->change_mode({2560, 1440, 120'000});
  });

  entered_set_mode.get_future().wait();
  acquired.lease->release();
  EXPECT_TRUE(acquired.lease->display().target.name.empty());
  EXPECT_EQ(system->close_calls(), 0);
  const auto early = backend->acquire(request(0x1234));
  EXPECT_EQ(early.status, vdd::BackendStatus::TemporarilyUnavailable);
  EXPECT_EQ(early.reason, vdd::UnavailableReason::Settling);

  allow_set_mode_finish.set_value();
  EXPECT_TRUE(change_future.get().ok());
  EXPECT_EQ(system->close_calls(), 1);
  EXPECT_EQ(system->owned_output_count(), 0u);
  EXPECT_TRUE(backend->acquire(request(0x1234)).ok());
}

TEST(KwinDisplayBackend, ReleaseDuringFailingChangeModeDoesNotRestoreTheMode) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const auto backend = vdd::make_kwin_display_backend(system);
  const auto acquired = backend->acquire(request(0x1234));
  ASSERT_TRUE(acquired.ok()) << acquired.detail;

  int calls = 0;
  system->set_on_set_mode([&]() {
    ++calls;
    system->fail_next_set_mode(vdd::BackendStatus::Failed, "scripted failure");
    acquired.lease->release();
  });
  EXPECT_EQ(acquired.lease->change_mode({2560, 1440, 120'000}).status, vdd::BackendStatus::Failed);
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(system->owned_output_count(), 0u);
}

TEST(KwinDisplayBackend, ReleaseDuringChangeModeMakesNoNewOutput) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const auto backend = vdd::make_kwin_display_backend(system);
  const auto acquired = backend->acquire(request(0x1234));
  ASSERT_TRUE(acquired.ok()) << acquired.detail;

  system->disable_output_externally("Virtual-vd-1234");
  system->set_on_next_close([&acquired]() {
    acquired.lease->release();
  });
  EXPECT_EQ(acquired.lease->change_mode({2560, 1440, 120'000}).status, vdd::BackendStatus::InvalidRequest);
  EXPECT_EQ(system->create_calls(), 1);
  EXPECT_EQ(system->owned_output_count(), 0u);
}

TEST(KwinDisplayBackend, CleanupDiagnosticMayChangeTheMode) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  std::unique_ptr<vdd::DisplayLease> lease;
  vdd::OperationResult nested;
  const auto backend = vdd::make_kwin_display_backend(system, {.diagnostics = [&](const std::string &line) {
                                                        if (line.find("cleanup failed") != std::string::npos) {
                                                          nested = lease->change_mode({1280, 720, 60'000});
                                                        }
                                                      }});
  auto acquired = backend->acquire(request(0x1234));
  ASSERT_TRUE(acquired.ok()) << acquired.detail;
  lease = std::move(acquired.lease);

  system->disable_output_externally("Virtual-vd-1234");
  system->fail_next_set_custom_modes(vdd::BackendStatus::Failed, "scripted failure");
  EXPECT_TRUE(lease->change_mode({2560, 1440, 120'000}).ok());
  EXPECT_TRUE(nested.ok()) << nested.detail;
  EXPECT_EQ(lease->display().active_mode, (vdd::DisplayMode {1280, 720, 60'000}));
}

TEST(KwinDisplayBackend, ReleasedLeaseNeverShowsTheNextOutput) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const auto backend = vdd::make_kwin_display_backend(system);
  const auto acquired = backend->acquire(request(0x1234));
  ASSERT_TRUE(acquired.ok()) << acquired.detail;

  vdd::AcquireResult next;
  std::future<void> replacing;
  system->set_on_next_output([&]() {
    replacing = std::async(std::launch::async, [&]() {
      acquired.lease->release();
      auto smaller = request(0x1234);
      smaller.mode = {1280, 720, 60'000};
      next = backend->acquire(smaller);
    });
    // The release must wait for the lookup, so this ends by its limit.
    EXPECT_EQ(replacing.wait_for(std::chrono::milliseconds {100}), std::future_status::timeout);
  });
  const auto display = acquired.lease->display();
  EXPECT_EQ(display.active_mode, display.mode);
  replacing.get();
  EXPECT_TRUE(next.ok()) << next.detail;
}

TEST(KwinDisplayBackend, CurrentModeNeedsNoAnswerFromKwin) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const auto backend = vdd::make_kwin_display_backend(system);
  const auto acquired = backend->acquire(request(0x1234));
  ASSERT_TRUE(acquired.ok()) << acquired.detail;

  const auto calls = system->availability_calls();
  EXPECT_TRUE(acquired.lease->change_mode(acquired.lease->display().mode).ok());
  EXPECT_EQ(system->availability_calls(), calls);
}

TEST(KwinDisplayBackend, ConcurrentModeChangesRunOneAfterTheOther) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const auto backend = vdd::make_kwin_display_backend(system);
  const auto acquired = backend->acquire(request(0x1234));
  ASSERT_TRUE(acquired.ok()) << acquired.detail;

  std::promise<void> entered;
  std::promise<void> second_started;
  std::promise<void> second_entered;
  std::atomic<int> calls {0};
  std::atomic<int> running {0};
  std::atomic<bool> overlapped {false};
  system->set_on_set_mode([&]() {
    overlapped = overlapped || ++running > 1;
    if (++calls == 1) {
      entered.set_value();
      second_started.get_future().wait();
      // The second change must not come this far while the first one runs.
      EXPECT_EQ(second_entered.get_future().wait_for(std::chrono::milliseconds {100}), std::future_status::timeout);
    } else {
      second_entered.set_value();
    }
    --running;
  });

  auto first = std::async(std::launch::async, [&]() {
    return acquired.lease->change_mode({2560, 1440, 120'000});
  });
  entered.get_future().wait();
  auto second = std::async(std::launch::async, [&]() {
    second_started.set_value();
    return acquired.lease->change_mode({1280, 720, 60'000});
  });
  EXPECT_TRUE(first.get().ok());
  EXPECT_TRUE(second.get().ok());
  EXPECT_FALSE(overlapped);
  EXPECT_EQ(acquired.lease->display().active_mode, (vdd::DisplayMode {1280, 720, 60'000}));
}

TEST(KwinDisplayBackend, RejectedChangesKeepAnUnchangedOutput) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const auto backend = vdd::make_kwin_display_backend(system);
  const auto acquired = backend->acquire(request(0x1234));
  ASSERT_TRUE(acquired.ok()) << acquired.detail;
  const auto mode = acquired.lease->display().mode;

  system->set_on_set_mode([&system]() {
    system->fail_next_set_mode(vdd::BackendStatus::Failed, "the session is not active");
  });
  EXPECT_EQ(acquired.lease->change_mode({1280, 720, 60'000}).status, vdd::BackendStatus::Failed);
  EXPECT_EQ(system->owned_output_count(), 1u);
  EXPECT_EQ(acquired.lease->display().active_mode, mode);

  // A mode that the user selected is no reason to remove the output either.
  system->select_mode_externally("Virtual-vd-1234", {1600, 900, 60'000});
  EXPECT_EQ(acquired.lease->change_mode({1280, 720, 60'000}).status, vdd::BackendStatus::Failed);
  EXPECT_EQ(system->owned_output_count(), 1u);
  EXPECT_EQ(acquired.lease->display().active_mode, (vdd::DisplayMode {1600, 900, 60'000}));
}

TEST(KwinDisplayBackend, RemovalHasItsOwnTimeLimit) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const auto backend = vdd::make_kwin_display_backend(system);
  std::chrono::steady_clock::time_point change_ended;
  system->set_on_set_mode([&]() {
    system->fail_next_set_mode(vdd::BackendStatus::Failed, "the change ran late");
    change_ended = std::chrono::steady_clock::now();
  });
  EXPECT_EQ(backend->acquire(request()).status, vdd::BackendStatus::Failed);
  ASSERT_TRUE(system->close_deadline());
  // The limit counts from the end of the change, and is short enough for a shutdown.
  EXPECT_GE(*system->close_deadline(), change_ended + std::chrono::seconds {2});
  EXPECT_LE(*system->close_deadline(), std::chrono::steady_clock::now() + std::chrono::seconds {2});
}

TEST(KwinDisplayBackend, OutputThatStaysDisabledIsNoSuccess) {
  const auto system = std::make_shared<FakeKwinOutputSystem>();
  const auto backend = vdd::make_kwin_display_backend(system);
  system->set_on_set_mode([&system]() {
    system->disable_output_externally("Virtual-vd-1234");
  });
  EXPECT_EQ(backend->acquire(request(0x1234)).status, vdd::BackendStatus::Failed);
  EXPECT_EQ(system->owned_output_count(), 0u);
}

#endif
