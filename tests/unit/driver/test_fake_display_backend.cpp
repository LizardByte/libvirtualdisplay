#include "display_backend_contract.h"
#include "virtual_display/driver/fake_display_backend.h"

#include <lizardbyte/common/testing.h>

namespace vdd = virtual_display::driver;
using namespace std::chrono_literals;

namespace {
  class FakeHarness final: public vdd::testing::BackendHarness {
  public:
    explicit FakeHarness(vdd::BackendCapabilities capabilities, const bool macos_behavior = false):
        host_ {std::make_shared<vdd::FakeDisplayHost>()},
        backend_ {vdd::FakeDisplayBackend::create(std::move(capabilities), host_)},
        settles_manually_ {macos_behavior} {
      host_->set_settles_manually(macos_behavior);
      host_->set_failed_change_mode_loses_display(macos_behavior);
    }

    std::shared_ptr<vdd::DisplayBackend> backend() override {
      return backend_;
    }

    void drop_backend() override {
      backend_.reset();
    }

    void set_unavailable(const vdd::UnavailableReason reason) override {
      host_->set_unavailable(reason);
    }

    bool wait_for_display_count(const std::size_t count) override {
      // Waiting is when a manually settling host finishes its pending removals.
      host_->complete_pending_removals();
      return host_->live_display_count() == count;
    }

    std::chrono::milliseconds settle_time() const override {
      return settles_manually_ ? 1ms : 0ms;
    }

    bool fail_next_create() override {
      host_->fail_next(vdd::BackendStatus::Failed);
      return true;
    }

  private:
    std::shared_ptr<vdd::FakeDisplayHost> host_;
    std::shared_ptr<vdd::FakeDisplayBackend> backend_;
    bool settles_manually_;
  };

  std::unique_ptr<vdd::testing::BackendHarness> make_fake_harness() {
    return std::make_unique<FakeHarness>(vdd::FakeDisplayBackend::default_capabilities());
  }

  std::unique_ptr<vdd::testing::BackendHarness> make_windows_like_harness() {
    return std::make_unique<FakeHarness>(vdd::FakeDisplayBackend::windows_like());
  }

  std::unique_ptr<vdd::testing::BackendHarness> make_linux_like_harness() {
    return std::make_unique<FakeHarness>(vdd::FakeDisplayBackend::linux_like());
  }

  std::unique_ptr<vdd::testing::BackendHarness> make_macos_like_harness() {
    return std::make_unique<FakeHarness>(vdd::FakeDisplayBackend::macos_like(), true);
  }

  vdd::TemporaryDisplayRequest request() {
    return {.display_id = 0x1234, .mode = {1920, 1080, 60'000}, .display_name = "Test", .physical_size = {}, .hdr_max_luminance_nits = 0};
  }
}  // namespace

namespace virtual_display::driver::testing {
  INSTANTIATE_TEST_SUITE_P(Fake, DisplayBackendContract, ::testing::Values(&make_fake_harness), harness_name);
  INSTANTIATE_TEST_SUITE_P(FakeWindowsLike, DisplayBackendContract, ::testing::Values(&make_windows_like_harness), harness_name);
  INSTANTIATE_TEST_SUITE_P(FakeLinuxLike, DisplayBackendContract, ::testing::Values(&make_linux_like_harness), harness_name);
  INSTANTIATE_TEST_SUITE_P(FakeMacosLike, DisplayBackendContract, ::testing::Values(&make_macos_like_harness), harness_name);
}  // namespace virtual_display::driver::testing

TEST(FakeDisplayBackend, ReportsAvailabilityWhenUnavailable) {
  auto capabilities = vdd::FakeDisplayBackend::default_capabilities();
  capabilities.availability = vdd::BackendStatus::NotInstalled;
  capabilities.detail = "no driver";
  const auto backend = vdd::FakeDisplayBackend::create(capabilities);
  EXPECT_FALSE(backend->capabilities().available());
  const auto result = backend->acquire(request());
  EXPECT_EQ(result.status, vdd::BackendStatus::NotInstalled);
  EXPECT_EQ(result.detail, "no driver");
}

TEST(FakeDisplayBackend, ScriptedFailures) {
  const auto backend = vdd::FakeDisplayBackend::create();
  backend->host()->fail_next(vdd::BackendStatus::Incompatible, "protocol 2.0");
  const auto failed = backend->acquire(request());
  EXPECT_EQ(failed.status, vdd::BackendStatus::Incompatible);
  EXPECT_EQ(failed.detail, "protocol 2.0");
  EXPECT_EQ(backend->host()->live_display_count(), 0u);

  const auto result = backend->acquire(request());
  ASSERT_TRUE(result.ok());
  backend->host()->fail_next(vdd::BackendStatus::Failed);
  EXPECT_EQ(result.lease->change_mode({1280, 720, 60'000}).status, vdd::BackendStatus::Failed);
  EXPECT_EQ(result.lease->display().mode, request().mode) << "kept by default";

  backend->host()->set_failed_change_mode_loses_display(true);
  backend->host()->fail_next(vdd::BackendStatus::Failed);
  EXPECT_EQ(result.lease->change_mode({1280, 720, 60'000}).status, vdd::BackendStatus::Failed);
  EXPECT_EQ(result.lease->display().target.os_display_id, 0u) << "lost, like macOS";
  EXPECT_EQ(backend->host()->live_display_count(), 0u);
}

TEST(FakeDisplayBackend, LeaseKeepsItsDisplayIdAfterLosingTheDisplay) {
  const auto backend = vdd::FakeDisplayBackend::create(vdd::FakeDisplayBackend::macos_like());
  backend->host()->set_failed_change_mode_loses_display(true);
  auto first = backend->acquire(request());
  ASSERT_TRUE(first.ok());
  backend->host()->fail_next(vdd::BackendStatus::Failed);
  ASSERT_EQ(first.lease->change_mode({1280, 720, 60'000}).status, vdd::BackendStatus::Failed);
  ASSERT_EQ(first.lease->display().target.os_display_id, 0u);

  // No other lease can take the display id over.
  EXPECT_EQ(backend->acquire(request()).status, vdd::BackendStatus::AlreadyExists);
  EXPECT_EQ(backend->acquire({.display_id = 0x5678, .mode = request().mode}).status, vdd::BackendStatus::LimitReached);

  // Its own change_mode brings it back, even at the mode it had.
  backend->host()->set_unavailable(vdd::UnavailableReason::SessionLocked);
  EXPECT_EQ(first.lease->change_mode(request().mode).reason, vdd::UnavailableReason::SessionLocked);
  backend->host()->set_unavailable(vdd::UnavailableReason::None);
  ASSERT_TRUE(first.lease->change_mode(request().mode).ok());
  EXPECT_NE(first.lease->display().target.os_display_id, 0u);
  EXPECT_EQ(backend->host()->live_display_count(), 1u);

  // Losing it again and releasing frees the id for a new lease, which a stale lease can't touch.
  backend->host()->fail_next(vdd::BackendStatus::Failed);
  ASSERT_EQ(first.lease->change_mode({1280, 720, 60'000}).status, vdd::BackendStatus::Failed);
  const auto removed = backend->host()->removed_count();
  first.lease->release();
  EXPECT_EQ(backend->host()->removed_count(), removed) << "already removed";
  auto replacement = backend->acquire(request());
  ASSERT_TRUE(replacement.ok());
  const auto target = replacement.lease->display().target;
  EXPECT_NE(target.os_display_id, 0u);
  EXPECT_EQ(first.lease->display().target.os_display_id, 0u);
  first.lease.reset();
  EXPECT_EQ(replacement.lease->display().target, target);
}

TEST(FakeDisplayBackend, LostDisplayWaitsForAnotherDisplaysRemoval) {
  auto capabilities = vdd::FakeDisplayBackend::macos_like();
  capabilities.max_displays = 2;
  const auto backend = vdd::FakeDisplayBackend::create(capabilities);
  backend->host()->set_failed_change_mode_loses_display(true);
  backend->host()->set_settles_manually(true);
  auto lost = backend->acquire(request());
  ASSERT_TRUE(lost.ok());
  auto other = backend->acquire({.display_id = 0x5678, .mode = request().mode});
  ASSERT_TRUE(other.ok());
  backend->host()->fail_next(vdd::BackendStatus::Failed);
  ASSERT_EQ(lost.lease->change_mode({1280, 720, 60'000}).status, vdd::BackendStatus::Failed);

  backend->host()->set_unavailable(vdd::UnavailableReason::SessionLocked);
  other.lease->release();
  backend->host()->set_unavailable(vdd::UnavailableReason::None);
  ASSERT_TRUE(backend->is_removal_pending());
  EXPECT_EQ(lost.lease->change_mode(request().mode).reason, vdd::UnavailableReason::Settling);
  backend->host()->complete_pending_removals();
  EXPECT_TRUE(lost.lease->change_mode(request().mode).ok());
}

TEST(FakeDisplayBackend, RecordsCreatedAndRemovedDisplays) {
  const auto backend = vdd::FakeDisplayBackend::create();
  auto result = backend->acquire(request());
  ASSERT_TRUE(result.ok());
  const auto first_target = result.lease->display().target;
  EXPECT_TRUE(result.lease->change_mode(request().mode).ok());  // Same mode: nothing changes.
  ASSERT_TRUE(result.lease->change_mode({2560, 1440, 120'000}).ok());
  EXPECT_NE(result.lease->display().target.os_display_id, first_target.os_display_id);
  result.lease.reset();

  const auto created = backend->host()->created();
  ASSERT_EQ(created.size(), 2u);
  EXPECT_EQ(created[0].mode, request().mode);
  EXPECT_EQ(created[1].mode, (vdd::DisplayMode {2560, 1440, 120'000}));
  EXPECT_EQ(backend->host()->removed_count(), 2u);
}

TEST(FakeDisplayBackend, ReportsWhatItApplied) {
  const auto backend = vdd::FakeDisplayBackend::create();
  auto sized = request();
  sized.physical_size = {600, 340};
  sized.hdr_max_luminance_nits = 1500;
  const auto result = backend->acquire(sized);
  ASSERT_TRUE(result.ok());
  const auto display = result.lease->display();
  EXPECT_EQ(display.physical_size, sized.physical_size);
  EXPECT_EQ(display.hdr_max_luminance_nits, 1500u);
  EXPECT_EQ(display.active_mode, sized.mode);
  ASSERT_EQ(backend->host()->created().size(), 1u);
  EXPECT_EQ(backend->host()->created()[0], sized);
}

TEST(FakeDisplayBackend, ManualSettlingHoldsPendingRemovalAfterUnlock) {
  const auto backend = vdd::FakeDisplayBackend::create(vdd::FakeDisplayBackend::macos_like());
  backend->host()->set_settles_manually(true);
  auto result = backend->acquire(request());
  ASSERT_TRUE(result.ok());
  backend->host()->set_unavailable(vdd::UnavailableReason::SessionLocked);
  result.lease.reset();
  backend->host()->set_unavailable(vdd::UnavailableReason::None);
  EXPECT_TRUE(backend->is_removal_pending());
  EXPECT_EQ(backend->host()->live_display_count(), 1u);
  backend->host()->complete_pending_removals();
  EXPECT_FALSE(backend->is_removal_pending());
  EXPECT_EQ(backend->host()->live_display_count(), 0u);
}

TEST(FakeDisplayBackend, PresetsDescribeThePlatforms) {
  const auto windows_caps = vdd::FakeDisplayBackend::windows_like();
  EXPECT_GT(windows_caps.max_displays, 1u);
  EXPECT_EQ(windows_caps.hdr, vdd::HdrSupport::Settable);
  EXPECT_FALSE(windows_caps.removed_with_process);
  const auto linux_caps = vdd::FakeDisplayBackend::linux_like();
  EXPECT_EQ(linux_caps.identity, vdd::IdentityScope::PerSlot);
  EXPECT_EQ(linux_caps.hdr, vdd::HdrSupport::Fixed);
  EXPECT_FALSE(linux_caps.sets_physical_size);
  const auto macos_caps = vdd::FakeDisplayBackend::macos_like();
  EXPECT_EQ(macos_caps.hdr, vdd::HdrSupport::None);
  EXPECT_TRUE(macos_caps.may_defer_removal);
  EXPECT_TRUE(macos_caps.needs_main_run_loop);
}

TEST(DisplayBackend, ValidatesRequests) {
  const auto capabilities = vdd::FakeDisplayBackend::default_capabilities();
  EXPECT_EQ(vdd::validate_request(request(), capabilities), "");
  auto invalid = request();
  invalid.display_id = 0;
  EXPECT_EQ(vdd::validate_request(invalid, capabilities), "the display id is missing");
  invalid = request();
  invalid.mode = {320, 240, 59'940};
  EXPECT_EQ(vdd::validate_request(invalid, capabilities), "the mode 320x240@59.94 is out of range");
  invalid = request();
  invalid.display_name = std::string(vdd::kDisplayNameChars, 'x');
  EXPECT_EQ(vdd::validate_request(invalid, capabilities), "the display name is too long");
  invalid = request();
  invalid.display_name = "  ";
  EXPECT_EQ(vdd::validate_request(invalid, capabilities), "the display name is blank");
  invalid = request();
  invalid.display_name = "caf\xc3\xa9";
  EXPECT_EQ(vdd::validate_request(invalid, capabilities), "the display name has a character outside printable ASCII");
  invalid = request();
  invalid.physical_size = {0, 340};
  EXPECT_EQ(vdd::validate_request(invalid, capabilities), "the physical size needs both dimensions");
  invalid = request();
  invalid.physical_size = {5, 340};
  EXPECT_EQ(vdd::validate_request(invalid, capabilities), "the physical size 5x340 mm is out of range");
  invalid = request();
  invalid.hdr_max_luminance_nits = 100;
  EXPECT_EQ(vdd::validate_request(invalid, capabilities), "the HDR max luminance 100 nits is out of range");
}

TEST(DisplayBackend, IgnoresSizeAndHdrABackendCantSet) {
  const auto capabilities = vdd::FakeDisplayBackend::linux_like();
  auto ignored = request();
  ignored.physical_size = {5, 5};
  ignored.hdr_max_luminance_nits = 100;
  EXPECT_EQ(vdd::validate_request(ignored, capabilities), "");
}

TEST(DisplayBackend, HasNames) {
  EXPECT_STREQ(vdd::to_string(vdd::BackendStatus::Success), "success");
  EXPECT_STREQ(vdd::to_string(vdd::BackendStatus::TemporarilyUnavailable), "temporarily_unavailable");
  EXPECT_STREQ(vdd::to_string(vdd::BackendStatus::InvalidRequest), "invalid_request");
  EXPECT_STREQ(vdd::to_string(vdd::BackendStatus::LimitReached), "limit_reached");
  EXPECT_STREQ(vdd::to_string(vdd::BackendStatus::AlreadyExists), "already_exists");
  EXPECT_STREQ(vdd::to_string(vdd::BackendStatus::PermissionDenied), "permission_denied");
  EXPECT_STREQ(vdd::to_string(vdd::BackendStatus::NotInstalled), "not_installed");
  EXPECT_STREQ(vdd::to_string(vdd::BackendStatus::Unsupported), "unsupported");
  EXPECT_STREQ(vdd::to_string(vdd::BackendStatus::Incompatible), "incompatible");
  EXPECT_STREQ(vdd::to_string(vdd::BackendStatus::Failed), "failed");
  EXPECT_STREQ(vdd::to_string(vdd::UnavailableReason::None), "none");
  EXPECT_STREQ(vdd::to_string(vdd::UnavailableReason::SessionLocked), "session_locked");
  EXPECT_STREQ(vdd::to_string(vdd::UnavailableReason::DisplaysAsleep), "displays_asleep");
  EXPECT_STREQ(vdd::to_string(vdd::UnavailableReason::Settling), "settling");
  EXPECT_STREQ(vdd::to_string(vdd::UnavailableReason::RemovalPending), "removal_pending");
  EXPECT_STREQ(vdd::to_string(vdd::UnavailableReason::BackendBusy), "backend_busy");
  EXPECT_STREQ(vdd::to_string(vdd::IdentityScope::PerDisplayId), "per_display_id");
  EXPECT_STREQ(vdd::to_string(vdd::IdentityScope::PerSlot), "per_slot");
  EXPECT_STREQ(vdd::to_string(vdd::HdrSupport::None), "none");
  EXPECT_STREQ(vdd::to_string(vdd::HdrSupport::Fixed), "fixed");
  EXPECT_STREQ(vdd::to_string(vdd::HdrSupport::Settable), "settable");
}

TEST(DisplayBackend, DescribesModes) {
  EXPECT_EQ(vdd::describe({1920, 1080, 60'000}), "1920x1080@60");
  EXPECT_EQ(vdd::describe({1920, 1080, 59'940}), "1920x1080@59.94");
  EXPECT_EQ(vdd::describe({1920, 1080, 23'976}), "1920x1080@23.976");
}

#if !defined(__APPLE__) && !(defined(__linux__) && defined(VDD_ENABLE_KWIN_BACKEND))
TEST(DisplayBackend, NoBackendOnThisPlatformYet) {
  EXPECT_EQ(vdd::make_display_backend(), nullptr);
}
#endif
