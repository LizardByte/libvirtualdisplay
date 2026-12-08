#if defined(__APPLE__)

  #include "virtual_display/driver/display_defaults.h"
  #include "virtual_display/driver/display_identity.h"
  #include "virtual_display/driver/macos_virtual_display.h"

  #include <algorithm>
  #include <atomic>
  #include <chrono>
  #include <functional>
  #include <future>
  #include <gmock/gmock.h>
  #include <lizardbyte/common/testing.h>
  #include <mutex>
  #include <stdexcept>
  #include <string>
  #include <thread>
  #include <vector>

namespace vdd = virtual_display::driver;

namespace {
  using namespace std::chrono_literals;
  using ::testing::_;
  using ::testing::AllOf;
  using ::testing::AnyNumber;
  using ::testing::DoAll;
  using ::testing::Field;
  using ::testing::InSequence;
  using ::testing::Invoke;
  using ::testing::Return;
  using ::testing::SetArgReferee;
  using ::testing::StrictMock;

  class MockMacDisplaySystem: public vdd::MacDisplaySystem {
  public:
    MOCK_METHOD(bool, is_available, (), (const, override));
    MOCK_METHOD(bool, is_session_locked, (), (const, override));
    MOCK_METHOD(bool, are_displays_asleep, (), (const, override));
    MOCK_METHOD(std::optional<std::uint32_t>, create_display, (const vdd::MacDisplayParams &, std::string &), (override));
    MOCK_METHOD(std::optional<vdd::MacDisplayInfo>, display_info, (std::uint32_t), (const, override));
    MOCK_METHOD(bool, is_display_online, (std::uint32_t), (const, override));
    MOCK_METHOD(bool, remove_display, (std::uint32_t), (override));
    MOCK_METHOD(std::optional<std::uint32_t>, prevent_display_sleep, (), (override));
    MOCK_METHOD(void, allow_display_sleep, (std::uint32_t), (override));
    MOCK_METHOD(bool, wake_displays, (), (override));
  };

  /**
   * @brief Wait up to 5 seconds for a condition the worker thread brings about. Generous for slow CI runners.
   */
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

  class MacVirtualDisplayTest: public lizardbyte::common::testing::BaseTest {
  protected:
    void SetUp() override {
      BaseTest::SetUp();
      EXPECT_CALL(*system_, is_available()).Times(AnyNumber()).WillRepeatedly(Invoke([this]() {
        return available_.load();
      }));
      EXPECT_CALL(*system_, is_session_locked()).Times(AnyNumber()).WillRepeatedly(Invoke([this]() {
        return locked_.load();
      }));
      EXPECT_CALL(*system_, are_displays_asleep()).Times(AnyNumber()).WillRepeatedly(Invoke([this]() {
        return asleep_.load();
      }));
      EXPECT_CALL(*system_, display_info(_)).Times(AnyNumber()).WillRepeatedly(Return(std::nullopt));
      EXPECT_CALL(*system_, is_display_online(_)).Times(AnyNumber()).WillRepeatedly(Invoke([this](const std::uint32_t id) {
        return id != offline_id_.load();
      }));
    }

    vdd::MacVirtualDisplayOptions options() {
      return {
        .unlock_poll_interval = 10ms,
        .after_unlock_delay = 50ms,
        .diagnostics = [this](const std::string &line) {
          std::lock_guard lock {lines_mutex_};
          lines_.push_back(line);
        },
      };
    }

    void expect_create(const std::uint32_t os_display_id, const std::uint32_t assertion_id) {
      EXPECT_CALL(*system_, prevent_display_sleep()).WillOnce(Return(assertion_id));
      EXPECT_CALL(*system_, create_display(_, _)).WillOnce(Return(os_display_id));
    }

    void expect_remove(const std::uint32_t os_display_id, const std::uint32_t assertion_id) {
      InSequence sequence;
      EXPECT_CALL(*system_, remove_display(os_display_id)).WillOnce(Invoke([this](auto) {
        ++removed_;
        return true;
      }));
      EXPECT_CALL(*system_, allow_display_sleep(assertion_id));
    }

    bool logged(const std::string &line) {
      std::lock_guard lock {lines_mutex_};
      return std::find(lines_.begin(), lines_.end(), line) != lines_.end();
    }

    std::atomic<bool> available_ {true};
    std::atomic<bool> locked_ {false};
    std::atomic<bool> asleep_ {false};
    std::atomic<int> removed_ {0};
    std::mutex lines_mutex_;
    std::vector<std::string> lines_;
    std::atomic<std::uint32_t> offline_id_ {0};  ///< A display is_display_online reports offline.
    std::shared_ptr<StrictMock<MockMacDisplaySystem>> system_ {std::make_shared<StrictMock<MockMacDisplaySystem>>()};
    vdd::MacDisplayRequest request_ {.display_id = 0x1234, .width = 1920, .height = 1080, .refresh_rate_millihz = 60'000, .display_name = "Test"};
  };
}  // namespace

TEST_F(MacVirtualDisplayTest, RejectsNullSystem) {
  EXPECT_THROW(vdd::MacVirtualDisplay(nullptr, options()), std::invalid_argument);
}

TEST_F(MacVirtualDisplayTest, ReportsMissingApi) {
  vdd::MacVirtualDisplay display {system_, options()};
  available_ = false;
  const auto result = display.create_temporary_display(request_);
  EXPECT_EQ(result.status, vdd::MacDisplayStatus::Unavailable);
  EXPECT_FALSE(display.os_display_id().has_value());
}

TEST_F(MacVirtualDisplayTest, RefusesWhileLocked) {
  vdd::MacVirtualDisplay display {system_, options()};
  locked_ = true;
  const auto result = display.create_temporary_display(request_);
  EXPECT_EQ(result.status, vdd::MacDisplayStatus::SessionLocked);
  EXPECT_EQ(result.detail, "the session is locked");
  EXPECT_FALSE(display.os_display_id().has_value());
}

TEST_F(MacVirtualDisplayTest, RefusesWhileAsleep) {
  vdd::MacVirtualDisplay display {system_, options()};
  asleep_ = true;
  const auto result = display.create_temporary_display(request_);
  EXPECT_EQ(result.status, vdd::MacDisplayStatus::DisplaysAsleep);
  EXPECT_EQ(result.detail, "the displays are asleep");
  EXPECT_FALSE(display.os_display_id().has_value());
}

TEST_F(MacVirtualDisplayTest, RejectsInvalidRequests) {
  vdd::MacVirtualDisplay display {system_, options()};
  auto request = request_;
  request.display_id = 0;
  EXPECT_EQ(display.create_temporary_display(request).detail, "the display id is missing");

  request = request_;
  request.width = 320;
  request.height = 240;
  EXPECT_EQ(display.create_temporary_display(request).detail, "the mode 320x240@60 is out of range");

  request = request_;
  request.width = 8192;
  request.height = 4320;
  EXPECT_EQ(display.create_temporary_display(request).status, vdd::MacDisplayStatus::InvalidRequest);

  request = request_;
  request.refresh_rate_millihz = 1'000'000;
  EXPECT_EQ(display.create_temporary_display(request).detail, "the mode 1920x1080@1000 is out of range");

  request = request_;
  request.refresh_rate_millihz = 23'976;
  EXPECT_EQ(display.create_temporary_display(request).detail, "the mode 1920x1080@23.976 is out of range");

  request = request_;
  request.display_name = std::string(vdd::kDisplayNameChars, 'x');
  EXPECT_EQ(display.create_temporary_display(request).detail, "the display name is too long");

  request = request_;
  request.physical_width_mm = 600;
  EXPECT_EQ(display.create_temporary_display(request).detail, "the physical size needs both dimensions");

  request = request_;
  request.physical_width_mm = 5;
  request.physical_height_mm = 340;
  EXPECT_EQ(display.create_temporary_display(request).detail, "the physical size is out of range");
}

TEST_F(MacVirtualDisplayTest, CreatesDisplayWithStableIdentity) {
  vdd::MacVirtualDisplay display {system_, options()};
  EXPECT_CALL(*system_, prevent_display_sleep()).WillOnce(Return(7));
  EXPECT_CALL(
    *system_,
    create_display(
      AllOf(
        Field(&vdd::MacDisplayParams::width, 1920u),
        Field(&vdd::MacDisplayParams::height, 1080u),
        Field(&vdd::MacDisplayParams::refresh_rate_millihz, 59'940u),
        Field(&vdd::MacDisplayParams::vendor_id, 0x4c84u),  // "SDD"
        Field(&vdd::MacDisplayParams::product_id, static_cast<std::uint32_t>(vdd::product_code_from_display_id(0x1234))),
        Field(&vdd::MacDisplayParams::serial_number, vdd::serial_number_from_display_id(0x1234)),
        Field(&vdd::MacDisplayParams::display_name, "Test")
      ),
      _
    )
  )
    .WillOnce(Return(42));

  auto request = request_;
  request.refresh_rate_millihz = 59'940;
  const auto result = display.create_temporary_display(request);
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.display_id, 0x1234u);
  EXPECT_EQ(result.os_display_id, 42u);
  EXPECT_EQ(display.os_display_id(), std::optional<std::uint32_t> {42});
  EXPECT_FALSE(display.is_removal_pending());
  EXPECT_TRUE(eventually([this]() {
    return logged("Virtual display 42 ready at 1920x1080@59.94.");
  }));

  expect_remove(42, 7);
}

TEST_F(MacVirtualDisplayTest, UsesDefaultName) {
  vdd::MacVirtualDisplay display {system_, options()};
  EXPECT_CALL(*system_, prevent_display_sleep()).WillOnce(Return(7));
  EXPECT_CALL(*system_, create_display(Field(&vdd::MacDisplayParams::display_name, std::string {vdd::kDefaultMonitorName}), _)).WillOnce(Return(42));
  auto request = request_;
  request.display_name.clear();
  EXPECT_TRUE(display.create_temporary_display(request).ok());
  expect_remove(42, 7);
}

TEST_F(MacVirtualDisplayTest, FailureAllowsSleepAndReportsDetail) {
  vdd::MacVirtualDisplay display {system_, options()};
  InSequence sequence;
  EXPECT_CALL(*system_, prevent_display_sleep()).WillOnce(Return(7));
  EXPECT_CALL(*system_, create_display(_, _)).WillOnce(DoAll(SetArgReferee<1>("it didn't come online in time"), Return(std::nullopt)));
  EXPECT_CALL(*system_, allow_display_sleep(7));

  const auto result = display.create_temporary_display(request_);
  EXPECT_EQ(result.status, vdd::MacDisplayStatus::Failed);
  EXPECT_EQ(result.detail, "it didn't come online in time");
  EXPECT_FALSE(display.os_display_id().has_value());
}

TEST_F(MacVirtualDisplayTest, ReusesDisplayForSameRequest) {
  vdd::MacVirtualDisplay display {system_, options()};
  expect_create(42, 7);
  EXPECT_TRUE(display.create_temporary_display(request_).ok());
  const auto result = display.create_temporary_display(request_);
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(result.os_display_id, 42u);
  expect_remove(42, 7);
}

TEST_F(MacVirtualDisplayTest, ReplacesDisplayForAnotherMode) {
  vdd::MacVirtualDisplay display {system_, options()};
  expect_create(42, 7);
  EXPECT_TRUE(display.create_temporary_display(request_).ok());

  {
    // The old display is gone before the new one is created.
    InSequence sequence;
    EXPECT_CALL(*system_, remove_display(42)).WillOnce(Return(true));
    EXPECT_CALL(*system_, allow_display_sleep(7));
    EXPECT_CALL(*system_, prevent_display_sleep()).WillOnce(Return(8));
    EXPECT_CALL(*system_, create_display(Field(&vdd::MacDisplayParams::width, 2560u), _)).WillOnce(Return(43));
  }
  auto request = request_;
  request.width = 2560;
  request.height = 1440;
  EXPECT_EQ(display.create_temporary_display(request).os_display_id, 43u);
  EXPECT_EQ(display.os_display_id(), std::optional<std::uint32_t> {43});
  expect_remove(43, 8);
}

TEST_F(MacVirtualDisplayTest, RemovesInBackground) {
  vdd::MacVirtualDisplay display {system_, options()};
  expect_create(42, 7);
  EXPECT_TRUE(display.create_temporary_display(request_).ok());

  expect_remove(42, 7);
  display.remove_temporary_display();
  EXPECT_FALSE(display.os_display_id().has_value());
  EXPECT_FALSE(display.is_removal_pending());
  EXPECT_TRUE(eventually([this]() {
    return removed_ == 1 && logged("Virtual display 42 removed.");
  }));
}

TEST_F(MacVirtualDisplayTest, ReportsDisplayThatStaysOnline) {
  vdd::MacVirtualDisplay display {system_, options()};
  expect_create(42, 7);
  EXPECT_TRUE(display.create_temporary_display(request_).ok());

  EXPECT_CALL(*system_, remove_display(42)).WillOnce(Return(false));
  EXPECT_CALL(*system_, allow_display_sleep(7));
  display.remove_temporary_display();
  EXPECT_TRUE(eventually([this]() {
    return logged("Virtual display 42 is still online after its removal.");
  }));
}

TEST_F(MacVirtualDisplayTest, RemoveWithoutDisplayDoesNothing) {
  vdd::MacVirtualDisplay display {system_, options()};
  display.remove_temporary_display();
  EXPECT_FALSE(display.is_removal_pending());
  EXPECT_FALSE(display.os_display_id().has_value());
}

TEST_F(MacVirtualDisplayTest, DefersRemovalUntilUnlockedAndAwake) {
  vdd::MacVirtualDisplay display {system_, options()};
  expect_create(42, 7);
  EXPECT_TRUE(display.create_temporary_display(request_).ok());

  // The Mac may sleep while it waits, so the assertion goes right away.
  locked_ = true;
  EXPECT_CALL(*system_, allow_display_sleep(7));
  display.remove_temporary_display();
  EXPECT_TRUE(display.is_removal_pending());
  EXPECT_FALSE(display.os_display_id().has_value());
  std::this_thread::sleep_for(100ms);
  EXPECT_EQ(removed_, 0);

  // Asleep after the unlock still waits.
  locked_ = false;
  asleep_ = true;
  std::this_thread::sleep_for(100ms);
  EXPECT_EQ(removed_, 0);

  EXPECT_CALL(*system_, remove_display(42)).WillOnce(Invoke([this](auto) {
    ++removed_;
    return true;
  }));
  const auto awake = std::chrono::steady_clock::now();
  asleep_ = false;
  EXPECT_TRUE(eventually([this]() {
    return removed_ == 1;
  }));
  EXPECT_GE(std::chrono::steady_clock::now() - awake, 50ms);
  EXPECT_FALSE(display.is_removal_pending());
}

TEST_F(MacVirtualDisplayTest, KeepsPendingDisplayForSameRequest) {
  vdd::MacVirtualDisplay display {system_, options()};
  expect_create(42, 7);
  EXPECT_TRUE(display.create_temporary_display(request_).ok());

  locked_ = true;
  EXPECT_CALL(*system_, allow_display_sleep(7));
  display.remove_temporary_display();
  ASSERT_TRUE(display.is_removal_pending());

  // Asked for the same display before the removal ran, e.g. the client reconnected. Reusing it adds and removes
  // nothing, so it's fine while still locked.
  EXPECT_CALL(*system_, prevent_display_sleep()).WillOnce(Return(8));
  EXPECT_EQ(display.create_temporary_display(request_).os_display_id, 42u);
  EXPECT_FALSE(display.is_removal_pending());
  EXPECT_EQ(display.os_display_id(), std::optional<std::uint32_t> {42});
  locked_ = false;
  std::this_thread::sleep_for(100ms);
  EXPECT_EQ(removed_, 0);

  expect_remove(42, 8);
}

TEST_F(MacVirtualDisplayTest, DestructorRemovesPendingDisplay) {
  EXPECT_CALL(*system_, remove_display(42)).WillOnce(Invoke([this](auto) {
    ++removed_;
    return true;
  }));
  {
    vdd::MacVirtualDisplay display {system_, options()};
    expect_create(42, 7);
    EXPECT_TRUE(display.create_temporary_display(request_).ok());
    locked_ = true;
    EXPECT_CALL(*system_, allow_display_sleep(7));
    display.remove_temporary_display();
  }
  EXPECT_EQ(removed_, 1);
  EXPECT_TRUE(logged("Removing virtual display 42 while its removal is pending."));
}

TEST(MacDisplayStatus, HasNames) {
  EXPECT_STREQ(vdd::to_string(vdd::MacDisplayStatus::Success), "success");
  EXPECT_STREQ(vdd::to_string(vdd::MacDisplayStatus::SessionLocked), "session_locked");
  EXPECT_STREQ(vdd::to_string(vdd::MacDisplayStatus::DisplaysAsleep), "displays_asleep");
  EXPECT_STREQ(vdd::to_string(vdd::MacDisplayStatus::InvalidRequest), "invalid_request");
  EXPECT_STREQ(vdd::to_string(vdd::MacDisplayStatus::Unavailable), "unavailable");
  EXPECT_STREQ(vdd::to_string(vdd::MacDisplayStatus::Failed), "failed");
}

TEST(MacDisplaySystem, MakesCoreGraphicsSystem) {
  const auto system = vdd::make_macos_display_system();
  ASSERT_NE(system, nullptr);
  // Read-only queries; creating a display needs a GUI session and an NSApplication loop.
  static_cast<void>(system->is_available());
  static_cast<void>(system->is_session_locked());
  static_cast<void>(system->are_displays_asleep());
}

TEST_F(MacVirtualDisplayTest, SameRequestWhileLockedKeepsDisplay) {
  vdd::MacVirtualDisplay display {system_, options()};
  expect_create(42, 7);
  EXPECT_TRUE(display.create_temporary_display(request_).ok());
  locked_ = true;
  const auto result = display.create_temporary_display(request_);
  EXPECT_TRUE(result.ok());
  EXPECT_EQ(result.os_display_id, 42u);
  locked_ = false;
  expect_remove(42, 7);
}

TEST_F(MacVirtualDisplayTest, AnotherDisplayWaitsWhileRemovalSettles) {
  auto settling = options();
  settling.after_unlock_delay = 10s;
  EXPECT_CALL(*system_, remove_display(42)).WillOnce(Invoke([this](auto) {
    ++removed_;
    return true;
  }));
  {
    vdd::MacVirtualDisplay display {system_, settling};
    expect_create(42, 7);
    EXPECT_TRUE(display.create_temporary_display(request_).ok());
    locked_ = true;
    EXPECT_CALL(*system_, allow_display_sleep(7));
    display.remove_temporary_display();
    locked_ = false;

    auto other = request_;
    other.width = 2560;
    other.height = 1440;
    const auto result = display.create_temporary_display(other);
    EXPECT_EQ(result.status, vdd::MacDisplayStatus::Settling);
    EXPECT_EQ(result.detail, "virtual display 42 is still being removed");
    EXPECT_TRUE(display.is_removal_pending());
  }
  EXPECT_EQ(removed_, 1);
}

TEST_F(MacVirtualDisplayTest, WakesDisplaysUnlessRemovalIsPending) {
  vdd::MacVirtualDisplay display {system_, options()};
  EXPECT_CALL(*system_, wake_displays()).WillOnce(Return(true)).WillOnce(Return(false));
  EXPECT_EQ(display.wake_displays(), vdd::MacDisplayStatus::Success);
  EXPECT_EQ(display.wake_displays(), vdd::MacDisplayStatus::Failed);

  expect_create(42, 7);
  EXPECT_TRUE(display.create_temporary_display(request_).ok());
  asleep_ = true;
  EXPECT_CALL(*system_, allow_display_sleep(7));
  display.remove_temporary_display();
  EXPECT_EQ(display.wake_displays(), vdd::MacDisplayStatus::RemovalPending);

  EXPECT_CALL(*system_, remove_display(42)).WillOnce(Return(true));
  asleep_ = false;
  EXPECT_TRUE(eventually([&]() {
    return !display.is_removal_pending();
  }));
}

TEST_F(MacVirtualDisplayTest, CreatingDoesNotBlockOtherCalls) {
  vdd::MacVirtualDisplay display {system_, options()};
  std::promise<void> entered;
  std::promise<void> finish;
  auto finished = finish.get_future().share();
  EXPECT_CALL(*system_, prevent_display_sleep()).WillOnce(Return(7));
  EXPECT_CALL(*system_, create_display(_, _)).WillOnce(Invoke([&](const auto &, auto &) {
    entered.set_value();
    finished.wait();
    return std::optional<std::uint32_t> {42};
  }));
  std::thread creator {[&]() {
    EXPECT_TRUE(display.create_temporary_display(request_).ok());
  }};
  entered.get_future().wait();
  // macOS is still bringing the display up; these must not wait for it.
  EXPECT_FALSE(display.is_removal_pending());
  EXPECT_EQ(display.os_display_id(), std::nullopt);
  finish.set_value();
  creator.join();
  EXPECT_EQ(display.os_display_id(), std::optional<std::uint32_t> {42});
  expect_remove(42, 7);
}

TEST_F(MacVirtualDisplayTest, ReportsWhatMacOSApplied) {
  vdd::MacVirtualDisplay display {system_, options()};
  const vdd::MacDisplayInfo info {.width = 1920, .height = 1080, .refresh_rate_millihz = 59'940, .physical_width_mm = 602, .physical_height_mm = 339};
  EXPECT_CALL(*system_, display_info(42)).WillRepeatedly(Return(info));
  expect_create(42, 7);
  EXPECT_EQ(display.create_temporary_display(request_).info, std::optional {info});
  EXPECT_EQ(display.create_temporary_display(request_).info, std::optional {info}) << "reused";
  expect_remove(42, 7);
}

TEST_F(MacVirtualDisplayTest, ReplacementsWaitingOnTheSameRemovalCreateOnce) {
  vdd::MacVirtualDisplay display {system_, options()};
  expect_create(42, 7);
  ASSERT_TRUE(display.create_temporary_display(request_).ok());

  std::promise<void> removing;
  std::promise<void> finish_removal;
  auto removal_finished = finish_removal.get_future().share();
  EXPECT_CALL(*system_, remove_display(42)).WillOnce(Invoke([&](auto) {
    removing.set_value();
    removal_finished.wait();
    return true;
  }));
  EXPECT_CALL(*system_, allow_display_sleep(7));
  // One display for both callers: a second create_display would fail this.
  expect_create(43, 8);

  auto other = request_;
  other.width = 2560;
  other.height = 1440;
  auto first = std::async(std::launch::async, [&]() {
    return display.create_temporary_display(other);
  });
  removing.get_future().wait();
  auto second = std::async(std::launch::async, [&]() {
    return display.create_temporary_display(other);
  });
  // Give the second caller time to start waiting on the removal too.
  std::this_thread::sleep_for(50ms);
  finish_removal.set_value();
  EXPECT_EQ(first.get().os_display_id, 43u);
  EXPECT_EQ(second.get().os_display_id, 43u);
  expect_remove(43, 8);
}

TEST_F(MacVirtualDisplayTest, RechecksLockAfterWaitingOnRemoval) {
  vdd::MacVirtualDisplay display {system_, options()};
  expect_create(42, 7);
  ASSERT_TRUE(display.create_temporary_display(request_).ok());

  std::promise<void> removing;
  std::promise<void> finish_removal;
  auto removal_finished = finish_removal.get_future().share();
  EXPECT_CALL(*system_, remove_display(42)).WillOnce(Invoke([&](auto) {
    removing.set_value();
    removal_finished.wait();
    return true;
  }));
  EXPECT_CALL(*system_, allow_display_sleep(7));

  auto other = request_;
  other.width = 2560;
  other.height = 1440;
  auto replacement = std::async(std::launch::async, [&]() {
    return display.create_temporary_display(other);
  });
  removing.get_future().wait();
  locked_ = true;
  finish_removal.set_value();
  // Failed, not SessionLocked: the display that was up is gone.
  const auto result = replacement.get();
  EXPECT_EQ(result.status, vdd::MacDisplayStatus::Failed);
  EXPECT_EQ(result.detail, "the session is locked");
  EXPECT_FALSE(display.os_display_id().has_value());
}

TEST_F(MacVirtualDisplayTest, ReleaseWaitsForAWakeInProgress) {
  vdd::MacVirtualDisplay display {system_, options()};
  expect_create(42, 7);
  ASSERT_TRUE(display.create_temporary_display(request_).ok());
  asleep_ = true;

  std::promise<void> waking;
  std::promise<void> finish_wake;
  auto wake_finished = finish_wake.get_future().share();
  EXPECT_CALL(*system_, wake_displays()).WillOnce(Invoke([&]() {
    waking.set_value();
    wake_finished.wait();
    return true;
  }));
  auto wake = std::async(std::launch::async, [&]() {
    return display.wake_displays();
  });
  waking.get_future().wait();
  EXPECT_CALL(*system_, allow_display_sleep(7));
  auto release = std::async(std::launch::async, [&]() {
    display.remove_temporary_display();
  });
  EXPECT_EQ(release.wait_for(50ms), std::future_status::timeout) << "a removal can't become pending mid-wake";
  finish_wake.set_value();
  EXPECT_EQ(wake.get(), vdd::MacDisplayStatus::Success);
  release.get();
  EXPECT_TRUE(display.is_removal_pending());

  EXPECT_CALL(*system_, remove_display(42)).WillOnce(Return(true));
  asleep_ = false;
  EXPECT_TRUE(eventually([&]() {
    return !display.is_removal_pending();
  }));
}

TEST_F(MacVirtualDisplayTest, DiagnosticsMayCreateAndReplaceDisplays) {
  std::atomic<vdd::MacVirtualDisplay *> self {nullptr};
  std::atomic<bool> called_back {false};
  std::atomic<bool> replaced {false};
  auto other = request_;
  other.width = 2560;
  other.height = 1440;
  auto reentrant = options();
  reentrant.diagnostics = [&, log = reentrant.diagnostics](const std::string &line) {
    log(line);
    if (line == "Virtual display 42 removed." && !called_back.exchange(true)) {
      // Creating into the empty slot, then replacing that display, waits on the removal worker each time.
      EXPECT_EQ(self.load()->create_temporary_display(request_).os_display_id, 43u);
      EXPECT_EQ(self.load()->create_temporary_display(other).os_display_id, 44u);
      replaced = true;
    }
  };
  vdd::MacVirtualDisplay display {system_, reentrant};
  self = &display;
  expect_create(42, 7);
  ASSERT_TRUE(display.create_temporary_display(request_).ok());

  {
    InSequence sequence;
    EXPECT_CALL(*system_, remove_display(42)).WillOnce(Return(true));
    EXPECT_CALL(*system_, allow_display_sleep(7));
    EXPECT_CALL(*system_, prevent_display_sleep()).WillOnce(Return(8));
    EXPECT_CALL(*system_, create_display(Field(&vdd::MacDisplayParams::width, 1920u), _)).WillOnce(Return(43));
    EXPECT_CALL(*system_, remove_display(43)).WillOnce(Return(true));
    EXPECT_CALL(*system_, allow_display_sleep(8));
    EXPECT_CALL(*system_, prevent_display_sleep()).WillOnce(Return(9));
    EXPECT_CALL(*system_, create_display(Field(&vdd::MacDisplayParams::width, 2560u), _)).WillOnce(Return(44));
    EXPECT_CALL(*system_, remove_display(44)).WillOnce(Return(true));
    EXPECT_CALL(*system_, allow_display_sleep(9));
  }
  display.remove_temporary_display();
  EXPECT_TRUE(eventually([&]() {
    return replaced.load();
  }));
  EXPECT_EQ(display.os_display_id(), std::optional<std::uint32_t> {44});
}

TEST_F(MacVirtualDisplayTest, DestructorReportsItsRemoval) {
  {
    vdd::MacVirtualDisplay display {system_, options()};
    expect_create(42, 7);
    ASSERT_TRUE(display.create_temporary_display(request_).ok());
    expect_remove(42, 7);
  }
  EXPECT_TRUE(logged("Virtual display 42 removed.")) << "delivered before the destructor returns";
}

TEST_F(MacVirtualDisplayTest, GenerationChangesEvenWhenMacOSReusesTheId) {
  vdd::MacVirtualDisplay display {system_, options()};
  EXPECT_EQ(display.current_display(), std::nullopt);
  expect_create(42, 7);
  const auto first = display.create_temporary_display(request_);
  ASSERT_TRUE(first.ok());
  EXPECT_EQ(display.current_display(), (vdd::MacDisplayHandle {.os_display_id = 42, .generation = first.generation}));
  EXPECT_EQ(display.create_temporary_display(request_).generation, first.generation) << "reused";

  {
    InSequence sequence;
    EXPECT_CALL(*system_, remove_display(42)).WillOnce(Return(true));
    EXPECT_CALL(*system_, allow_display_sleep(7));
    EXPECT_CALL(*system_, prevent_display_sleep()).WillOnce(Return(8));
    EXPECT_CALL(*system_, create_display(_, _)).WillOnce(Return(42));
  }
  auto other = request_;
  other.width = 2560;
  other.height = 1440;
  const auto second = display.create_temporary_display(other);
  ASSERT_TRUE(second.ok());
  EXPECT_EQ(second.os_display_id, 42u);
  EXPECT_NE(second.generation, first.generation);
  EXPECT_EQ(display.current_display(), (vdd::MacDisplayHandle {.os_display_id = 42, .generation = second.generation}));
  expect_remove(42, 8);
}

TEST_F(MacVirtualDisplayTest, ThrowingDiagnosticsAreContained) {
  auto throwing = options();
  throwing.diagnostics = [log = throwing.diagnostics](const std::string &line) {
    log(line);
    if (line.find(" ready at ") != std::string::npos) {
      throw std::runtime_error {"sink failed"};
    }
  };
  vdd::MacVirtualDisplay display {system_, throwing};
  expect_create(42, 7);
  ASSERT_TRUE(display.create_temporary_display(request_).ok());
  expect_remove(42, 7);
  display.remove_temporary_display();
  EXPECT_TRUE(eventually([this]() {
    return removed_ == 1 && logged("Virtual display 42 removed.");
  }))
    << "later reports still arrive, and the removal still runs";
}

TEST_F(MacVirtualDisplayTest, DisplayThatWentOfflineIsGoneAndReplaced) {
  vdd::MacVirtualDisplay display {system_, options()};
  expect_create(42, 7);
  const auto first = display.create_temporary_display(request_);
  ASSERT_TRUE(first.ok());
  offline_id_ = 42;
  EXPECT_EQ(display.current_display(), std::nullopt) << "disabled outside the library";

  {
    InSequence sequence;
    EXPECT_CALL(*system_, remove_display(42)).WillOnce(Return(true));
    EXPECT_CALL(*system_, allow_display_sleep(7));
    EXPECT_CALL(*system_, prevent_display_sleep()).WillOnce(Return(8));
    EXPECT_CALL(*system_, create_display(_, _)).WillOnce(Return(43));
  }
  const auto second = display.create_temporary_display(request_);
  ASSERT_TRUE(second.ok()) << "the same request replaces it instead of reusing it";
  EXPECT_EQ(second.os_display_id, 43u);
  EXPECT_NE(second.generation, first.generation);
  EXPECT_EQ(display.current_display(), (vdd::MacDisplayHandle {.os_display_id = 43, .generation = second.generation}));
  EXPECT_TRUE(eventually([this]() {
    return logged("Virtual display 42 went offline; replacing it.");
  }));
  expect_remove(43, 8);
}

TEST_F(MacVirtualDisplayTest, ReadOverlappingAReplacementWithTheSameIdIsGone) {
  vdd::MacVirtualDisplay display {system_, options()};
  expect_create(42, 7);
  const auto first = display.create_temporary_display(request_);
  ASSERT_TRUE(first.ok());
  offline_id_ = 42;

  // Holds the reader's online query until the replacement is in place.
  std::promise<void> entered;
  std::promise<void> release;
  auto released = release.get_future().share();
  std::atomic<bool> gate {true};
  EXPECT_CALL(*system_, is_display_online(42)).Times(AnyNumber()).WillRepeatedly(Invoke([&, this](const std::uint32_t id) {
    if (gate.exchange(false)) {
      entered.set_value();
      released.wait();
    }
    return id != offline_id_.load();
  }));
  auto read = std::async(std::launch::async, [&display]() {
    return display.current_display();
  });
  entered.get_future().wait();

  {
    InSequence sequence;
    EXPECT_CALL(*system_, remove_display(42)).WillOnce(Return(true));
    EXPECT_CALL(*system_, allow_display_sleep(7));
    EXPECT_CALL(*system_, prevent_display_sleep()).WillOnce(Return(8));
    EXPECT_CALL(*system_, create_display(_, _)).WillOnce(Invoke([this](auto, auto) {
      offline_id_ = 0;
      return 42u;
    }));
  }
  const auto second = display.create_temporary_display(request_);
  ASSERT_TRUE(second.ok());
  ASSERT_EQ(second.os_display_id, 42u) << "the replacement reuses the id";
  ASSERT_NE(second.generation, first.generation);

  release.set_value();
  EXPECT_EQ(read.get(), std::nullopt) << "the read began on the offline display, not the replacement";
  EXPECT_EQ(display.current_display(), (vdd::MacDisplayHandle {.os_display_id = 42, .generation = second.generation}));
  expect_remove(42, 8);
}

#endif
