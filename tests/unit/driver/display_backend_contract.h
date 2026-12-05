/**
 * @file tests/unit/driver/display_backend_contract.h
 * @brief Contract tests every DisplayBackend runs.
 *
 * A backend's test file implements BackendHarness and instantiates the suite:
 *
 *   INSTANTIATE_TEST_SUITE_P(MyBackend, DisplayBackendContract, ::testing::Values(&make_my_harness), harness_name);
 */
#pragma once

#include "virtual_display/driver/display_backend.h"

#include <chrono>
#include <cstddef>
#include <lizardbyte/common/testing.h>
#include <memory>
#include <string>

namespace virtual_display::driver::testing {
  /**
   * @brief Drives a backend for the contract tests.
   */
  class BackendHarness {
  public:
    virtual ~BackendHarness() = default;

    /**
     * @brief Get the backend under test.
     * @return The backend, or nullptr after drop_backend().
     */
    virtual std::shared_ptr<DisplayBackend> backend() = 0;

    /**
     * @brief Let go of the harness's reference to the backend. Leases must keep it alive, and a pending removal must
     *        still run once it's safe.
     */
    virtual void drop_backend() = 0;

    /**
     * @brief Make the host unavailable, or available again.
     * @param reason SessionLocked, DisplaysAsleep, or None.
     */
    virtual void set_unavailable(UnavailableReason reason) = 0;

    /**
     * @brief Wait for background work to settle on a number of displays the OS sees.
     * @param count The number expected.
     * @return True if the count was reached.
     */
    virtual bool wait_for_display_count(std::size_t count) = 0;

    /**
     * @brief How long a pending removal waits once the host is available again.
     * @return The settle time; zero if removal is immediate.
     */
    [[nodiscard]] virtual std::chrono::milliseconds settle_time() const = 0;

    /**
     * @brief Make the next display creation fail at the platform.
     * @return False if the harness can't inject failures; tests that need them are skipped.
     */
    virtual bool fail_next_create() = 0;
  };

  /**
   * @brief Makes a fresh harness for each test.
   */
  using HarnessFactory = std::unique_ptr<BackendHarness> (*)();

  /**
   * @brief Names each instantiation's single parameter, so test names don't carry a function address.
   * @return "Harness".
   */
  inline std::string harness_name(const ::testing::TestParamInfo<HarnessFactory> &) {
    return "Harness";
  }

  /**
   * @brief The contract suite's fixture.
   */
  class DisplayBackendContract: public ::testing::TestWithParam<HarnessFactory> {
  protected:
    void SetUp() override;

    /**
     * @brief A valid request for the backend under test.
     * @param display_id The display id.
     * @return The request.
     */
    [[nodiscard]] TemporaryDisplayRequest request(std::uint64_t display_id = 0x1234) const;

    /**
     * @brief Another mode within the backend's range.
     * @return The mode.
     */
    [[nodiscard]] DisplayMode other_mode() const;

    std::unique_ptr<BackendHarness> harness_;
    std::shared_ptr<DisplayBackend> backend_;
    BackendCapabilities capabilities_;
  };
}  // namespace virtual_display::driver::testing
