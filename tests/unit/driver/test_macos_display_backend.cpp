#if defined(__APPLE__)

  #include "display_backend_contract.h"
  #include "virtual_display/driver/macos_display_backend.h"

  #include <atomic>
  #include <chrono>
  #include <functional>
  #include <lizardbyte/common/testing.h>
  #include <map>
  #include <mutex>
  #include <set>
  #include <thread>
  #include <utility>

namespace vdd = virtual_display::driver;
using namespace std::chrono_literals;

namespace {
  /**
   * @brief A MacDisplaySystem that keeps its displays in a set and refuses a serial that is still online.
   */
  class FakeMacDisplaySystem final: public vdd::MacDisplaySystem {
  public:
    bool is_available() const override {
      return available.load();
    }

    bool is_session_locked() const override {
      return locked.load();
    }

    bool are_displays_asleep() const override {
      return asleep.load();
    }

    std::optional<std::uint32_t> create_display(const vdd::MacDisplayParams &params, std::string &detail) override {
      std::lock_guard lock {mutex_};
      if (std::exchange(fail_next_, false)) {
        detail = "scripted failure";
        return std::nullopt;
      }
      if (serials_.contains(params.serial_number)) {
        detail = "a display with this serial is still online";
        return std::nullopt;
      }
      const auto os_display_id = next_os_display_id_++;
      displays_.insert(os_display_id);
      serials_.insert(params.serial_number);
      serial_of_[os_display_id] = params.serial_number;
      last_physical_size_ = {params.physical_width_mm, params.physical_height_mm};
      return os_display_id;
    }

    std::optional<vdd::MacDisplayInfo> display_info(std::uint32_t) const override {
      std::lock_guard lock {mutex_};
      return info_;
    }

    /**
     * @brief Make display_info report this, as macOS reports what it applied.
     */
    void report_info(std::optional<vdd::MacDisplayInfo> info) {
      std::lock_guard lock {mutex_};
      info_ = info;
    }

    bool remove_display(const std::uint32_t os_display_id) override {
      std::lock_guard lock {mutex_};
      serials_.erase(serial_of_[os_display_id]);
      return displays_.erase(os_display_id) > 0;
    }

    std::optional<std::uint32_t> prevent_display_sleep() override {
      return 1;
    }

    void allow_display_sleep(std::uint32_t) override {
    }

    bool wake_displays() override {
      asleep = false;
      ++wakes;
      return true;
    }

    void fail_next_create() {
      std::lock_guard lock {mutex_};
      fail_next_ = true;
    }

    std::pair<std::uint32_t, std::uint32_t> last_physical_size() const {
      std::lock_guard lock {mutex_};
      return last_physical_size_;
    }

    std::size_t display_count() const {
      std::lock_guard lock {mutex_};
      return displays_.size();
    }

    std::atomic<bool> available {true};
    std::atomic<bool> locked {false};
    std::atomic<bool> asleep {false};
    std::atomic<int> wakes {0};

  private:
    mutable std::mutex mutex_;
    std::set<std::uint32_t> displays_;
    std::multiset<std::uint32_t> serials_;
    std::map<std::uint32_t, std::uint32_t> serial_of_;
    std::uint32_t next_os_display_id_ {100};
    bool fail_next_ {false};
    std::pair<std::uint32_t, std::uint32_t> last_physical_size_ {};
    std::optional<vdd::MacDisplayInfo> info_ {};
  };

  bool eventually(const std::function<bool()> &condition) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!condition()) {
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::this_thread::sleep_for(5ms);
    }
    return true;
  }

  vdd::MacVirtualDisplayOptions fast_options() {
    return {.unlock_poll_interval = 10ms, .after_unlock_delay = 20ms, .diagnostics = {}};
  }

  /**
   * @brief Options for the contract suite: a settle long enough that a request right after the unlock lands inside it.
   */
  vdd::MacVirtualDisplayOptions contract_options() {
    return {.unlock_poll_interval = 10ms, .after_unlock_delay = 300ms, .diagnostics = {}};
  }

  class MacHarness final: public vdd::testing::BackendHarness {
  public:
    MacHarness():
        system_ {std::make_shared<FakeMacDisplaySystem>()},
        backend_ {vdd::make_macos_display_backend(system_, contract_options())} {
    }

    std::shared_ptr<vdd::DisplayBackend> backend() override {
      return backend_;
    }

    void drop_backend() override {
      backend_.reset();
    }

    void set_unavailable(const vdd::UnavailableReason reason) override {
      system_->locked = reason == vdd::UnavailableReason::SessionLocked;
      system_->asleep = reason == vdd::UnavailableReason::DisplaysAsleep;
    }

    bool wait_for_display_count(const std::size_t count) override {
      return eventually([&]() {
        return system_->display_count() == count;
      });
    }

    std::chrono::milliseconds settle_time() const override {
      return contract_options().after_unlock_delay;
    }

    bool fail_next_create() override {
      system_->fail_next_create();
      return true;
    }

  private:
    std::shared_ptr<FakeMacDisplaySystem> system_;
    std::shared_ptr<vdd::DisplayBackend> backend_;
  };

  std::unique_ptr<vdd::testing::BackendHarness> make_mac_harness() {
    return std::make_unique<MacHarness>();
  }

  vdd::TemporaryDisplayRequest request() {
    return {.display_id = 0x1234, .mode = {1920, 1080, 60'000}, .display_name = "Test"};
  }
}  // namespace

namespace virtual_display::driver::testing {
  INSTANTIATE_TEST_SUITE_P(MacOS, DisplayBackendContract, ::testing::Values(&make_mac_harness), harness_name);
}  // namespace virtual_display::driver::testing

TEST(MacDisplayBackend, ReportsMacCapabilities) {
  const auto system = std::make_shared<FakeMacDisplaySystem>();
  const auto capabilities = vdd::make_macos_display_backend(system, fast_options())->capabilities();
  EXPECT_TRUE(capabilities.available());
  EXPECT_EQ(capabilities.max_displays, 1u);
  EXPECT_EQ(capabilities.min_mode, (vdd::DisplayMode {vdd::kMacMinWidth, vdd::kMacMinHeight, vdd::kMacMinRefreshRateMilliHz}));
  EXPECT_EQ(capabilities.max_mode, (vdd::DisplayMode {vdd::kMaxWidth, vdd::kMaxHeight, vdd::kMacMaxRefreshRateMilliHz}));
  EXPECT_TRUE(capabilities.needs_main_run_loop);
  EXPECT_TRUE(capabilities.may_defer_removal);
  EXPECT_EQ(capabilities.identity, vdd::IdentityScope::PerDisplayId);
  EXPECT_TRUE(capabilities.sets_physical_size);
  EXPECT_EQ(capabilities.hdr, vdd::HdrSupport::None);
}

TEST(MacDisplayBackend, PassesPhysicalSize) {
  const auto system = std::make_shared<FakeMacDisplaySystem>();
  const auto backend = vdd::make_macos_display_backend(system, fast_options());
  auto sized = request();
  sized.physical_size = {600, 340};
  ASSERT_TRUE(backend->acquire(sized).ok());
  EXPECT_EQ(system->last_physical_size(), (std::pair<std::uint32_t, std::uint32_t> {600, 340}));
}

TEST(MacDisplayBackend, UnsupportedWithoutCGVirtualDisplay) {
  const auto system = std::make_shared<FakeMacDisplaySystem>();
  system->available = false;
  const auto backend = vdd::make_macos_display_backend(system, fast_options());
  EXPECT_EQ(backend->capabilities().availability, vdd::BackendStatus::Unsupported);
  EXPECT_FALSE(backend->capabilities().detail.empty());
  EXPECT_EQ(backend->acquire(request()).status, vdd::BackendStatus::Unsupported);
}

TEST(MacDisplayBackend, ChangeModeReplacesDisplay) {
  const auto system = std::make_shared<FakeMacDisplaySystem>();
  const auto backend = vdd::make_macos_display_backend(system, fast_options());
  const auto result = backend->acquire(request());
  ASSERT_TRUE(result.ok());
  const auto before = result.lease->display().target.os_display_id;
  ASSERT_TRUE(result.lease->change_mode({2560, 1440, 120'000}).ok());
  EXPECT_NE(result.lease->display().target.os_display_id, before);
  EXPECT_EQ(result.lease->display().target.name, std::to_string(result.lease->display().target.os_display_id));
  EXPECT_TRUE(eventually([&]() {
    return system->display_count() == 1;
  }));
}

TEST(MacDisplayBackend, MakeDisplayBackendIsOneMacOSBackend) {
  const auto backend = vdd::make_display_backend();
  ASSERT_NE(backend, nullptr);
  EXPECT_TRUE(backend->capabilities().needs_main_run_loop);
  EXPECT_EQ(vdd::make_display_backend(), backend);
}

TEST(MacDisplayBackend, ReportsDefaultPhysicalSize) {
  const auto system = std::make_shared<FakeMacDisplaySystem>();
  const auto backend = vdd::make_macos_display_backend(system, fast_options());
  const auto result = backend->acquire(request());
  ASSERT_TRUE(result.ok());
  // 1920x1080 at 96 ppi.
  EXPECT_EQ(result.lease->display().physical_size, (vdd::PhysicalSize {508, 286}));
  EXPECT_EQ(system->last_physical_size(), (std::pair<std::uint32_t, std::uint32_t> {0, 0}));
}

TEST(MacDisplayBackend, WakesDisplays) {
  const auto system = std::make_shared<FakeMacDisplaySystem>();
  const auto backend = vdd::make_macos_display_backend(system, fast_options());
  system->asleep = true;
  EXPECT_EQ(backend->acquire(request()).reason, vdd::UnavailableReason::DisplaysAsleep);
  EXPECT_TRUE(backend->wake_displays().ok());
  EXPECT_EQ(system->wakes.load(), 1);
  EXPECT_TRUE(backend->acquire(request()).ok());
}

TEST(MacDisplayBackend, DiagnosticsMayCallBackIn) {
  const auto system = std::make_shared<FakeMacDisplaySystem>();
  std::shared_ptr<vdd::DisplayBackend> backend;
  std::atomic<int> lines {0};
  auto options = fast_options();
  options.diagnostics = [&](const std::string &) {
    // Would deadlock if called under the backend's lock.
    static_cast<void>(backend->is_removal_pending());
    ++lines;
  };
  backend = vdd::make_macos_display_backend(system, options);
  auto result = backend->acquire(request());
  ASSERT_TRUE(result.ok());
  system->locked = true;
  result.lease.reset();
  system->locked = false;
  EXPECT_TRUE(eventually([&]() {
    return system->display_count() == 0;
  }));
  EXPECT_GE(lines.load(), 3);
}

TEST(MacDisplayBackend, ReportsWhatMacOSApplied) {
  const auto system = std::make_shared<FakeMacDisplaySystem>();
  const auto backend = vdd::make_macos_display_backend(system, fast_options());
  system->report_info(vdd::MacDisplayInfo {.width = 1920, .height = 1080, .refresh_rate_millihz = 59'940, .physical_width_mm = 602, .physical_height_mm = 339});
  auto sized = request();
  sized.physical_size = {600, 340};
  const auto result = backend->acquire(sized);
  ASSERT_TRUE(result.ok());
  auto display = result.lease->display();
  EXPECT_EQ(display.mode, sized.mode);
  EXPECT_EQ(display.active_mode, (vdd::DisplayMode {1920, 1080, 59'940}));
  EXPECT_EQ(display.physical_size, (vdd::PhysicalSize {602, 339}));

  system->report_info(vdd::MacDisplayInfo {.width = 2560, .height = 1440, .refresh_rate_millihz = 0, .physical_width_mm = 0, .physical_height_mm = 0});
  ASSERT_TRUE(result.lease->change_mode({2560, 1440, 120'000}).ok());
  display = result.lease->display();
  EXPECT_EQ(display.active_mode, std::nullopt) << "no refresh rate reported";
  EXPECT_EQ(display.physical_size, sized.physical_size) << "no size reported";
}

TEST(MacDisplayBackend, LeavesActiveModeUnsetWhenUnknown) {
  const auto system = std::make_shared<FakeMacDisplaySystem>();
  const auto backend = vdd::make_macos_display_backend(system, fast_options());
  const auto result = backend->acquire(request());
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.lease->display().active_mode, std::nullopt);
}

TEST(MacDisplayBackend, DiagnosticsMayCallIntoTheLease) {
  const auto system = std::make_shared<FakeMacDisplaySystem>();
  std::atomic<vdd::DisplayLease *> lease {nullptr};
  std::atomic<bool> released_from_callback {false};
  auto options = fast_options();
  options.diagnostics = [&](const std::string &line) {
    auto *const current = lease.load();
    if (!current || line.find(" ready at 2560x1440") == std::string::npos) {
      return;
    }
    // Each would deadlock if called under the lease's lock.
    static_cast<void>(current->display());
    EXPECT_EQ(current->change_mode({1280, 720, 60'000}).status, vdd::BackendStatus::InvalidRequest);
    current->release();
    released_from_callback = true;
  };
  const auto backend = vdd::make_macos_display_backend(system, options);
  auto result = backend->acquire(request());
  ASSERT_TRUE(result.ok());
  lease = result.lease.get();
  EXPECT_TRUE(result.lease->change_mode({2560, 1440, 60'000}).ok());
  EXPECT_TRUE(released_from_callback.load());
  EXPECT_EQ(result.lease->display().target.os_display_id, 0u);
  EXPECT_TRUE(eventually([&]() {
    return system->display_count() == 0;
  }));
  // The deferred release gave the display id back.
  lease = nullptr;
  EXPECT_TRUE(backend->acquire(request()).ok());
}

#endif
