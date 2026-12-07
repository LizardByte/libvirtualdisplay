#include "display_backend_contract.h"

#include <atomic>
#include <thread>
#include <vector>

namespace virtual_display::driver::testing {
  namespace {
    using namespace std::chrono_literals;

    /**
     * @brief Check that a reason is set exactly when the status is TemporarilyUnavailable.
     */
    template<class Result>
    ::testing::AssertionResult consistent(const Result &result) {
      const bool unavailable = result.status == BackendStatus::TemporarilyUnavailable;
      if (unavailable == (result.reason != UnavailableReason::None)) {
        return ::testing::AssertionSuccess();
      }
      return ::testing::AssertionFailure() << to_string(result.status) << " with reason " << to_string(result.reason);
    }

    bool has_target(const CaptureTarget &target) {
      return !target.name.empty() || target.os_display_id != 0 || target.target_id != 0;
    }
  }  // namespace

  void DisplayBackendContract::SetUp() {
    harness_ = GetParam()();
    backend_ = harness_->backend();
    ASSERT_NE(backend_, nullptr);
    capabilities_ = backend_->capabilities();
  }

  TemporaryDisplayRequest DisplayBackendContract::request(const std::uint64_t display_id) const {
    return {.display_id = display_id, .mode = {1920, 1080, 60'000}, .display_name = "Contract", .physical_size = {}, .hdr_max_luminance_nits = 0};
  }

  DisplayMode DisplayBackendContract::other_mode() const {
    return {1280, 720, 60'000};
  }

  TEST_P(DisplayBackendContract, ReportsUsableCapabilities) {
    EXPECT_TRUE(capabilities_.available()) << to_string(capabilities_.availability) << ": " << capabilities_.detail;
    EXPECT_GE(capabilities_.max_displays, 1u);
    EXPECT_LE(capabilities_.min_mode.width, capabilities_.max_mode.width);
    EXPECT_LE(capabilities_.min_mode.height, capabilities_.max_mode.height);
    EXPECT_LE(capabilities_.min_mode.refresh_rate_millihz, capabilities_.max_mode.refresh_rate_millihz);
    EXPECT_TRUE(validate_request(request(), capabilities_).empty());
    switch (capabilities_.hdr) {
      case HdrSupport::None:
        EXPECT_EQ(capabilities_.hdr_default_nits, 0u);
        break;
      case HdrSupport::Fixed:
        EXPECT_GT(capabilities_.hdr_default_nits, 0u);
        break;
      case HdrSupport::Settable:
        EXPECT_GT(capabilities_.hdr_min_nits, 0u);
        EXPECT_LE(capabilities_.hdr_min_nits, capabilities_.hdr_default_nits);
        EXPECT_LE(capabilities_.hdr_default_nits, capabilities_.hdr_max_nits);
        break;
    }
  }

  TEST_P(DisplayBackendContract, AcquireCreatesCapturableDisplayAtMode) {
    const auto result = backend_->acquire(request());
    ASSERT_TRUE(result.ok()) << to_string(result.status) << ": " << result.detail;
    EXPECT_TRUE(consistent(result));
    const auto display = result.lease->display();
    EXPECT_EQ(display.display_id, 0x1234u);
    EXPECT_EQ(display.mode, request().mode);
    EXPECT_TRUE(has_target(display.target));
    EXPECT_GT(display.physical_size.width_mm, 0u);
    EXPECT_GT(display.physical_size.height_mm, 0u);
    EXPECT_EQ(display.hdr_max_luminance_nits, capabilities_.hdr_default_nits);
    EXPECT_TRUE(harness_->wait_for_display_count(1));
  }

  TEST_P(DisplayBackendContract, RejectsInvalidRequests) {
    auto invalid = request(0);
    EXPECT_EQ(backend_->acquire(invalid).status, BackendStatus::InvalidRequest);

    invalid = request();
    invalid.mode.width = capabilities_.max_mode.width + 1;
    EXPECT_EQ(backend_->acquire(invalid).status, BackendStatus::InvalidRequest);

    invalid = request();
    invalid.mode.refresh_rate_millihz = 0;
    EXPECT_EQ(backend_->acquire(invalid).status, BackendStatus::InvalidRequest);

    invalid = request();
    invalid.display_name = "Tab\there";
    EXPECT_EQ(backend_->acquire(invalid).status, BackendStatus::InvalidRequest);

    invalid = request();
    invalid.display_name = "   ";
    EXPECT_EQ(backend_->acquire(invalid).status, BackendStatus::InvalidRequest);

    EXPECT_TRUE(harness_->wait_for_display_count(0));
  }

  TEST_P(DisplayBackendContract, ReportsWhyItIsTemporarilyUnavailable) {
    for (const auto reason : {UnavailableReason::SessionLocked, UnavailableReason::DisplaysAsleep}) {
      harness_->set_unavailable(reason);
      const auto result = backend_->acquire(request());
      EXPECT_EQ(result.status, BackendStatus::TemporarilyUnavailable);
      EXPECT_EQ(result.reason, reason);
      EXPECT_EQ(result.lease, nullptr);
      EXPECT_TRUE(consistent(result));
    }
    EXPECT_TRUE(harness_->wait_for_display_count(0));

    harness_->set_unavailable(UnavailableReason::None);
    EXPECT_TRUE(backend_->acquire(request()).ok());
  }

  TEST_P(DisplayBackendContract, ReleaseRemovesDisplayAndIsIdempotent) {
    auto result = backend_->acquire(request());
    ASSERT_TRUE(result.ok());
    result.lease->release();
    result.lease->release();
    EXPECT_TRUE(harness_->wait_for_display_count(0));
    EXPECT_FALSE(backend_->is_removal_pending());
    result.lease.reset();
    EXPECT_TRUE(harness_->wait_for_display_count(0));
  }

  TEST_P(DisplayBackendContract, DestroyingLeaseRemovesDisplay) {
    {
      const auto result = backend_->acquire(request());
      ASSERT_TRUE(result.ok());
      EXPECT_TRUE(harness_->wait_for_display_count(1));
    }
    EXPECT_TRUE(harness_->wait_for_display_count(0));
  }

  TEST_P(DisplayBackendContract, CallsAfterReleaseAreInert) {
    const auto result = backend_->acquire(request());
    ASSERT_TRUE(result.ok());
    result.lease->release();
    EXPECT_FALSE(has_target(result.lease->display().target));
    const auto changed = result.lease->change_mode(other_mode());
    EXPECT_EQ(changed.status, BackendStatus::InvalidRequest);
    EXPECT_TRUE(harness_->wait_for_display_count(0));
  }

  TEST_P(DisplayBackendContract, DefersRemovalWhileUnavailable) {
    if (!capabilities_.may_defer_removal) {
      GTEST_SKIP() << "The backend never defers removal.";
    }
    auto result = backend_->acquire(request());
    ASSERT_TRUE(result.ok());

    harness_->set_unavailable(UnavailableReason::SessionLocked);
    result.lease.reset();
    EXPECT_TRUE(backend_->is_removal_pending());
    // Long enough for an eager removal to have happened.
    std::this_thread::sleep_for(harness_->settle_time() + 100ms);
    EXPECT_TRUE(harness_->wait_for_display_count(1));
    EXPECT_TRUE(backend_->is_removal_pending());

    harness_->set_unavailable(UnavailableReason::None);
    EXPECT_TRUE(harness_->wait_for_display_count(0));
    EXPECT_FALSE(backend_->is_removal_pending());
  }

  TEST_P(DisplayBackendContract, IdenticalRequestReusesPendingDisplayWhileLocked) {
    if (!capabilities_.may_defer_removal) {
      GTEST_SKIP() << "The backend never defers removal.";
    }
    auto first = backend_->acquire(request());
    ASSERT_TRUE(first.ok());
    const auto target = first.lease->display().target;
    harness_->set_unavailable(UnavailableReason::SessionLocked);
    first.lease.reset();
    ASSERT_TRUE(backend_->is_removal_pending());

    const auto second = backend_->acquire(request());
    ASSERT_TRUE(second.ok()) << to_string(second.status) << ": " << second.detail;
    EXPECT_EQ(second.lease->display().target, target);
    EXPECT_FALSE(backend_->is_removal_pending());
    harness_->set_unavailable(UnavailableReason::None);
  }

  TEST_P(DisplayBackendContract, DifferentRequestWaitsForPendingRemoval) {
    if (!capabilities_.may_defer_removal || harness_->settle_time() == 0ms) {
      GTEST_SKIP() << "The backend removes displays as soon as it's safe.";
    }
    auto first = backend_->acquire(request());
    ASSERT_TRUE(first.ok());
    harness_->set_unavailable(UnavailableReason::SessionLocked);
    first.lease.reset();
    harness_->set_unavailable(UnavailableReason::None);

    auto changed = request();
    changed.mode = other_mode();
    const auto refused = backend_->acquire(changed);
    EXPECT_EQ(refused.status, BackendStatus::TemporarilyUnavailable);
    EXPECT_EQ(refused.reason, UnavailableReason::Settling);
    EXPECT_TRUE(consistent(refused));

    ASSERT_TRUE(harness_->wait_for_display_count(0));
    EXPECT_TRUE(backend_->acquire(changed).ok());
  }

  TEST_P(DisplayBackendContract, PendingRemovalOutlivesBackend) {
    if (!capabilities_.may_defer_removal) {
      GTEST_SKIP() << "The backend never defers removal.";
    }
    auto result = backend_->acquire(request());
    ASSERT_TRUE(result.ok());
    harness_->set_unavailable(UnavailableReason::SessionLocked);
    backend_.reset();
    harness_->drop_backend();
    result.lease.reset();

    std::this_thread::sleep_for(harness_->settle_time() + 100ms);
    EXPECT_TRUE(harness_->wait_for_display_count(1)) << "removed while locked";

    harness_->set_unavailable(UnavailableReason::None);
    EXPECT_TRUE(harness_->wait_for_display_count(0));
  }

  TEST_P(DisplayBackendContract, AcquiresAgainAfterRelease) {
    {
      const auto first = backend_->acquire(request());
      ASSERT_TRUE(first.ok());
    }
    ASSERT_TRUE(harness_->wait_for_display_count(0));
    const auto second = backend_->acquire(request());
    ASSERT_TRUE(second.ok()) << second.detail;
    EXPECT_EQ(second.lease->display().display_id, 0x1234u);
  }

  TEST_P(DisplayBackendContract, ChangeModeKeepsIdentity) {
    const auto result = backend_->acquire(request());
    ASSERT_TRUE(result.ok());
    const auto changed = result.lease->change_mode(other_mode());
    ASSERT_TRUE(changed.ok()) << to_string(changed.status) << ": " << changed.detail;
    EXPECT_TRUE(consistent(changed));
    const auto display = result.lease->display();
    EXPECT_EQ(display.display_id, 0x1234u);
    EXPECT_EQ(display.mode, other_mode());
    EXPECT_TRUE(has_target(display.target));
    EXPECT_TRUE(harness_->wait_for_display_count(1));
  }

  TEST_P(DisplayBackendContract, ChangeModeToCurrentModeIsNoOpEvenWhileLocked) {
    const auto result = backend_->acquire(request());
    ASSERT_TRUE(result.ok());
    const auto target = result.lease->display().target;
    EXPECT_TRUE(result.lease->change_mode(request().mode).ok());
    harness_->set_unavailable(UnavailableReason::SessionLocked);
    EXPECT_TRUE(result.lease->change_mode(request().mode).ok());
    harness_->set_unavailable(UnavailableReason::None);
    EXPECT_EQ(result.lease->display().target, target);
  }

  TEST_P(DisplayBackendContract, ChangeModeRejectsInvalidModeAndKeepsDisplay) {
    const auto result = backend_->acquire(request());
    ASSERT_TRUE(result.ok());
    const auto before = result.lease->display();
    auto mode = other_mode();
    mode.height = capabilities_.max_mode.height + 1;
    EXPECT_EQ(result.lease->change_mode(mode).status, BackendStatus::InvalidRequest);
    const auto after = result.lease->display();
    EXPECT_EQ(after.mode, before.mode);
    EXPECT_EQ(after.target, before.target);
  }

  TEST_P(DisplayBackendContract, ChangeModeWhileUnavailableKeepsDisplay) {
    const auto result = backend_->acquire(request());
    ASSERT_TRUE(result.ok());
    harness_->set_unavailable(UnavailableReason::SessionLocked);
    const auto changed = result.lease->change_mode(other_mode());
    EXPECT_EQ(changed.status, BackendStatus::TemporarilyUnavailable);
    EXPECT_EQ(changed.reason, UnavailableReason::SessionLocked);
    EXPECT_EQ(result.lease->display().mode, request().mode);
    harness_->set_unavailable(UnavailableReason::None);
  }

  TEST_P(DisplayBackendContract, FailedCreateLeavesNothingBehind) {
    if (!harness_->fail_next_create()) {
      GTEST_SKIP() << "The harness can't inject failures.";
    }
    const auto failed = backend_->acquire(request());
    EXPECT_FALSE(failed.ok());
    EXPECT_EQ(failed.lease, nullptr);
    EXPECT_TRUE(consistent(failed));
    EXPECT_TRUE(harness_->wait_for_display_count(0));
    EXPECT_TRUE(backend_->acquire(request()).ok());
  }

  TEST_P(DisplayBackendContract, FailedChangeModeStillReleasesAndReacquires) {
    auto result = backend_->acquire(request());
    ASSERT_TRUE(result.ok());
    if (!harness_->fail_next_create()) {
      GTEST_SKIP() << "The harness can't inject failures.";
    }
    const auto changed = result.lease->change_mode(other_mode());
    EXPECT_FALSE(changed.ok());
    EXPECT_TRUE(consistent(changed));
    const auto display = result.lease->display();
    if (has_target(display.target)) {
      EXPECT_EQ(display.mode, request().mode) << "a kept display is unchanged";
    }
    result.lease.reset();
    ASSERT_TRUE(harness_->wait_for_display_count(0));
    EXPECT_TRUE(backend_->acquire(request()).ok());
  }

  TEST_P(DisplayBackendContract, LimitReachedBeyondMaxDisplays) {
    std::vector<std::unique_ptr<DisplayLease>> leases;
    for (std::uint32_t i = 0; i < capabilities_.max_displays; ++i) {
      auto result = backend_->acquire(request(0x1000 + i));
      ASSERT_TRUE(result.ok()) << result.detail;
      leases.push_back(std::move(result.lease));
    }
    EXPECT_EQ(backend_->acquire(request(0x2000)).status, BackendStatus::LimitReached);
  }

  TEST_P(DisplayBackendContract, LeasedDisplayIdAlreadyExists) {
    const auto first = backend_->acquire(request());
    ASSERT_TRUE(first.ok());
    EXPECT_EQ(backend_->acquire(request()).status, BackendStatus::AlreadyExists);
  }

  TEST_P(DisplayBackendContract, RacingAcquiresGetAtMostMaxDisplays) {
    const auto threads = capabilities_.max_displays + 1;
    std::vector<AcquireResult> results(threads);
    std::vector<std::thread> workers;
    std::atomic<bool> go {false};
    for (std::uint32_t i = 0; i < threads; ++i) {
      workers.emplace_back([&, i]() {
        while (!go.load()) {
          std::this_thread::yield();
        }
        results[i] = backend_->acquire(request(0x3000 + i));
      });
    }
    go = true;
    for (auto &worker : workers) {
      worker.join();
    }
    std::uint32_t succeeded = 0;
    for (const auto &result : results) {
      if (result.ok()) {
        ++succeeded;
      } else {
        EXPECT_EQ(result.status, BackendStatus::LimitReached) << result.detail;
      }
    }
    EXPECT_EQ(succeeded, capabilities_.max_displays);
    EXPECT_TRUE(harness_->wait_for_display_count(succeeded));
  }

  TEST_P(DisplayBackendContract, LeaseKeepsBackendAlive) {
    auto result = backend_->acquire(request());
    ASSERT_TRUE(result.ok());
    backend_.reset();
    harness_->drop_backend();
    EXPECT_TRUE(has_target(result.lease->display().target));
    result.lease.reset();
    EXPECT_TRUE(harness_->wait_for_display_count(0));
  }

  TEST_P(DisplayBackendContract, WakeDisplaysRefusesWhileRemovalIsPending) {
    const auto awake = backend_->wake_displays();
    if (awake.status == BackendStatus::Unsupported) {
      GTEST_SKIP() << "The backend can't wake displays.";
    }
    EXPECT_TRUE(awake.ok()) << awake.detail;

    harness_->set_unavailable(UnavailableReason::DisplaysAsleep);
    EXPECT_TRUE(backend_->wake_displays().ok());
    harness_->set_unavailable(UnavailableReason::None);

    if (capabilities_.may_defer_removal) {
      auto result = backend_->acquire(request());
      ASSERT_TRUE(result.ok());
      harness_->set_unavailable(UnavailableReason::DisplaysAsleep);
      result.lease.reset();
      const auto refused = backend_->wake_displays();
      EXPECT_EQ(refused.status, BackendStatus::TemporarilyUnavailable);
      EXPECT_EQ(refused.reason, UnavailableReason::RemovalPending);
      EXPECT_TRUE(consistent(refused));
      harness_->set_unavailable(UnavailableReason::None);
      ASSERT_TRUE(harness_->wait_for_display_count(0));
      EXPECT_TRUE(backend_->wake_displays().ok());
    }
  }

  TEST_P(DisplayBackendContract, PhysicalSizeFollowsCapabilities) {
    auto half = request();
    half.physical_size = {600, 0};
    EXPECT_EQ(backend_->acquire(half).status, BackendStatus::InvalidRequest);

    auto tiny = request();
    tiny.physical_size = {1, 1};
    auto result = backend_->acquire(tiny);
    if (capabilities_.sets_physical_size) {
      EXPECT_EQ(result.status, BackendStatus::InvalidRequest);
    } else {
      ASSERT_TRUE(result.ok()) << "an unsupported physical size is ignored: " << result.detail;
      EXPECT_NE(result.lease->display().physical_size, tiny.physical_size);
    }
    result.lease.reset();
    ASSERT_TRUE(harness_->wait_for_display_count(0));

    auto sized = request();
    sized.physical_size = {600, 340};
    const auto created = backend_->acquire(sized);
    ASSERT_TRUE(created.ok());
    if (capabilities_.sets_physical_size) {
      EXPECT_EQ(created.lease->display().physical_size, sized.physical_size);
    }
  }

  TEST_P(DisplayBackendContract, HdrLuminanceFollowsCapabilities) {
    auto bright = request();
    bright.hdr_max_luminance_nits = 1'000'000;
    auto result = backend_->acquire(bright);
    if (capabilities_.hdr == HdrSupport::Settable) {
      EXPECT_EQ(result.status, BackendStatus::InvalidRequest);
    } else {
      ASSERT_TRUE(result.ok()) << "an unsettable HDR luminance is ignored: " << result.detail;
      EXPECT_EQ(result.lease->display().hdr_max_luminance_nits, capabilities_.hdr_default_nits);
    }
    result.lease.reset();
    ASSERT_TRUE(harness_->wait_for_display_count(0));

    if (capabilities_.hdr == HdrSupport::Settable) {
      auto settable = request();
      settable.hdr_max_luminance_nits = capabilities_.hdr_max_nits;
      const auto created = backend_->acquire(settable);
      ASSERT_TRUE(created.ok());
      EXPECT_EQ(created.lease->display().hdr_max_luminance_nits, capabilities_.hdr_max_nits);
    }
  }
}  // namespace virtual_display::driver::testing
