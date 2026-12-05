// SPDX-License-Identifier: GPL-2.0+
#ifdef __linux__
  #include <lizardbyte/common/testing.h>
  #include <mutex>
  #include <thread>
  #include <virtualdisplay_drm_capture.h>

TEST(LinuxCaptureLease, RetirementRejectsActiveReadersAndBlocksNewReaders) {
  virtualdisplay_capture_state state {};
  ASSERT_TRUE(virtualdisplay_capture_acquire(&state, false));
  EXPECT_FALSE(virtualdisplay_capture_retire(&state, false));
  EXPECT_EQ(state.retiring, 0u);
  EXPECT_TRUE(virtualdisplay_capture_release(&state));
  ASSERT_TRUE(virtualdisplay_capture_retire(&state, false));
  ASSERT_TRUE(virtualdisplay_capture_retire(&state, false));
  EXPECT_FALSE(virtualdisplay_capture_acquire(&state, false));
  EXPECT_TRUE(virtualdisplay_capture_publish(&state));
  EXPECT_FALSE(virtualdisplay_capture_acquire(&state, false));
  EXPECT_TRUE(virtualdisplay_capture_publish(&state));
  EXPECT_TRUE(virtualdisplay_capture_acquire(&state, false));
}

TEST(LinuxCaptureLease, AcquisitionAndRetirementShareOneLinearizationPoint) {
  for (int iteration = 0; iteration < 1000; ++iteration) {
    virtualdisplay_capture_state state {};
    std::mutex lock;
    bool acquired = false;
    bool retired = false;
    std::thread reader([&] {
      std::lock_guard guard(lock);
      acquired = virtualdisplay_capture_acquire(&state, false);
    });
    std::thread committer([&] {
      std::lock_guard guard(lock);
      retired = virtualdisplay_capture_retire(&state, false);
    });
    reader.join();
    committer.join();
    EXPECT_NE(acquired, retired);
    EXPECT_EQ(state.retiring, retired ? 1u : 0u);
    EXPECT_EQ(state.readers, acquired ? 1u : 0u);
    if (acquired) {
      EXPECT_TRUE(virtualdisplay_capture_release(&state));
      EXPECT_TRUE(virtualdisplay_capture_retire(&state, false));
    }
    EXPECT_FALSE(virtualdisplay_capture_acquire(&state, false));
    EXPECT_TRUE(virtualdisplay_capture_publish(&state));
  }
}

TEST(LinuxCaptureLease, FailedAdmissionRollsBackAndAllowsRetry) {
  virtualdisplay_capture_state first {};
  virtualdisplay_capture_state second {};
  ASSERT_TRUE(virtualdisplay_capture_acquire(&second, false));
  ASSERT_TRUE(virtualdisplay_capture_retire(&first, false));
  EXPECT_FALSE(virtualdisplay_capture_retire(&second, false));
  ASSERT_TRUE(virtualdisplay_capture_publish(&first));
  EXPECT_TRUE(virtualdisplay_capture_acquire(&first, false));
  EXPECT_TRUE(virtualdisplay_capture_release(&first));
  EXPECT_TRUE(virtualdisplay_capture_release(&second));
  EXPECT_TRUE(virtualdisplay_capture_retire(&first, false));
  EXPECT_TRUE(virtualdisplay_capture_retire(&second, false));
  EXPECT_TRUE(virtualdisplay_capture_publish(&first));
  EXPECT_TRUE(virtualdisplay_capture_publish(&second));
}

TEST(LinuxCaptureLease, AsyncRetirementAllowsExistingReadersButBlocksNewOnes) {
  virtualdisplay_capture_state state {};
  ASSERT_TRUE(virtualdisplay_capture_acquire(&state, false));
  ASSERT_TRUE(virtualdisplay_capture_retire(&state, true));
  EXPECT_FALSE(virtualdisplay_capture_acquire(&state, false));
  EXPECT_FALSE(virtualdisplay_capture_retire(&state, false));
  EXPECT_TRUE(virtualdisplay_capture_release(&state));
  EXPECT_TRUE(virtualdisplay_capture_publish(&state));
  EXPECT_TRUE(virtualdisplay_capture_acquire(&state, false));
}

TEST(LinuxCaptureLease, ReadersAreBoundedAndStoppingRejectsNewWork) {
  virtualdisplay_capture_state state {};
  EXPECT_FALSE(virtualdisplay_capture_acquire(&state, true));
  for (unsigned i = 0; i < VIRTUALDISPLAY_CAPTURE_MAX_READERS; ++i) {
    EXPECT_TRUE(virtualdisplay_capture_acquire(&state, false));
  }
  EXPECT_FALSE(virtualdisplay_capture_acquire(&state, false));
  for (unsigned i = 0; i < VIRTUALDISPLAY_CAPTURE_MAX_READERS; ++i) {
    EXPECT_TRUE(virtualdisplay_capture_release(&state));
  }
  EXPECT_FALSE(virtualdisplay_capture_release(&state));
  EXPECT_FALSE(virtualdisplay_capture_publish(&state));
}
#endif
