#if defined(VDD_ENABLE_KWIN_BACKEND)

  #include "kde-output-device-v2-server-protocol.h"
  #include "kde-output-management-v2-server-protocol.h"
  #include "virtual_display/driver/kwin_display_backend.h"
  #include "zkde-screencast-unstable-v1-server-protocol.h"

  #include <algorithm>
  #include <atomic>
  #include <chrono>
  #include <cstdint>
  #include <cstdlib>
  #include <filesystem>
  #include <functional>
  #include <future>
  #include <list>
  #include <lizardbyte/common/testing.h>
  #include <map>
  #include <memory>
  #include <mutex>
  #include <optional>
  #include <stdexcept>
  #include <string>
  #include <string_view>
  #include <sys/socket.h>
  #include <sys/un.h>
  #include <thread>
  #include <unistd.h>
  #include <utility>
  #include <vector>
  #include <wayland-server.h>

namespace vdd = virtual_display::driver;

namespace {
  using namespace std::chrono_literals;

  /**
   * @brief What the compositor stand-in does differently from a healthy KWin.
   */
  struct Behavior {
    int screencast_version {6};  ///< Zero leaves the protocol out, as KWin does without permission.
    int management_version {22};
    int devices_version {26};
    bool answers {true};  ///< False accepts connections and never reads them.
    std::chrono::milliseconds done_delay {5};  ///< KWin sends "done" from a timer, after its replies.
    bool stream_fails {false};
    bool makes_output {true};
    bool other_client_is_first {false};  ///< Another client makes an output with the name just before the stream request.
    bool duplicates_output {false};  ///< Another client makes an output with the same name.
    bool adds_custom_modes {true};
    bool drops_client_on_apply {false};
    bool removes_outputs_after_apply {false};
    bool ignores_apply {false};
    std::optional<std::string> rejects_apply {};
  };

  /**
   * @brief A compositor stand-in on a private socket. It keeps outputs like KWin: one per stream, with custom modes.
   */
  class FakeKwin {
  public:
    explicit FakeKwin(Behavior behavior):
        behavior_ {std::move(behavior)} {
      std::string pattern = (std::filesystem::temp_directory_path() / "fake-kwin-XXXXXX").string();
      if (!mkdtemp(pattern.data())) {
        throw std::runtime_error {"no temporary folder"};
      }
      folder_ = pattern;
      sockaddr_un address {.sun_family = AF_UNIX, .sun_path = {}};
      const auto path = socket_path();
      path.copy(address.sun_path, sizeof(address.sun_path) - 1);
      const int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
      if (bind(listener, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0 || listen(listener, 4) != 0) {
        throw std::runtime_error {"no socket"};
      }

      display_ = wl_display_create();
      wl_display_add_socket_fd(display_, listener);
      if (behavior_.screencast_version != 0) {
        wl_global_create(display_, &zkde_screencast_unstable_v1_interface, behavior_.screencast_version, this, bind_screencast);
      }
      if (behavior_.management_version != 0) {
        wl_global_create(display_, &kde_output_management_v2_interface, behavior_.management_version, this, bind_management);
      }
      if (behavior_.devices_version != 0) {
        wl_global_create(display_, &kde_output_device_registry_v2_interface, behavior_.devices_version, this, bind_devices);
      }
      done_timer_ = wl_event_loop_add_timer(wl_display_get_event_loop(display_), [](void *data) {
        static_cast<FakeKwin *>(data)->send_done();
        return 0;
      },
                                            this);
      logger_ = wl_display_add_protocol_logger(display_, [](void *data, const wl_protocol_logger_type type, const wl_protocol_logger_message *message) {
        auto &kwin = *static_cast<FakeKwin *>(data);
        // The client sends two syncs to connect. The third one comes with the stream request.
        if (kwin.behavior_.other_client_is_first && type == WL_PROTOCOL_LOGGER_REQUEST && std::string_view {message->message->name} == "sync" && ++kwin.syncs_ == 3) {
          kwin.make_output("Virtual-vd-1", 1280, 720, nullptr);
        }
      },
                                               this);
      thread_ = std::jthread {[this](const std::stop_token &token) {
        while (!token.stop_requested()) {
          std::vector<std::function<void()>> tasks;
          {
            std::scoped_lock lock {mutex_};
            tasks.swap(tasks_);
          }
          for (const auto &task : tasks) {
            task();
          }
          if (!behavior_.answers) {
            std::this_thread::sleep_for(1ms);
            continue;
          }
          wl_event_loop_dispatch(wl_display_get_event_loop(display_), 1);
          wl_display_flush_clients(display_);
        }
        wl_event_source_remove(done_timer_);
        wl_protocol_logger_destroy(logger_);
        wl_display_destroy_clients(display_);
        wl_display_destroy(display_);
      }};
    }

    ~FakeKwin() {
      thread_.request_stop();
      thread_.join();
      std::filesystem::remove_all(folder_);
    }

    FakeKwin(const FakeKwin &) = delete;
    FakeKwin &operator=(const FakeKwin &) = delete;

    std::string socket_path() const {
      return (folder_ / "wayland").string();
    }

    /**
     * @brief Run a function on the compositor's thread and wait for it.
     */
    template<class Function>
    auto on_thread(Function function) {
      auto task = std::make_shared<std::packaged_task<std::invoke_result_t<Function>()>>(std::move(function));
      auto result = task->get_future();
      {
        std::scoped_lock lock {mutex_};
        tasks_.push_back([task]() {
          (*task)();
        });
      }
      return result.get();
    }

    std::string description() {
      return on_thread([this]() {
        return description_;
      });
    }

    std::vector<std::string> output_names() {
      return on_thread([this]() {
        std::vector<std::string> names;
        for (const auto &output : outputs_) {
          names.push_back(output.name);
        }
        return names;
      });
    }

    std::vector<vdd::KwinCustomMode> saved_modes() {
      return on_thread([this]() {
        return saved_modes_;
      });
    }

    void set_behavior(const std::function<void(Behavior &)> &change) {
      on_thread([this, &change]() {
        change(behavior_);
      });
    }

    void save_modes(std::vector<vdd::KwinCustomMode> modes) {
      on_thread([this, &modes]() {
        saved_modes_ = std::move(modes);
      });
    }

    void add_output(const std::string &name) {
      on_thread([this, &name]() {
        make_output(name, 1920, 1080, nullptr);
      });
    }

    void remove_output(const std::string &name) {
      on_thread([this, &name]() {
        erase_outputs([&name](const Output &output) {
          return output.name == name;
        });
      });
    }

    /**
     * @brief Resize an output like a capture client that negotiates another size, when KWin cannot apply its saved
     *        configuration again afterwards. KWin then announces one 60 Hz mode, but keeps the saved custom modes.
     * @param name The output to resize.
     * @param width New width in pixels.
     * @param height New height in pixels.
     */
    void resize_output(const std::string &name, const std::uint32_t width, const std::uint32_t height) {
      on_thread([this, &name, width, height]() {
        auto &output = *std::ranges::find(outputs_, name, &Output::name);
        const auto old_modes = std::exchange(output.modes, {});
        add_mode(output, {.mode = {width, height, 60'000}}, false);
        select(output, output.modes.front().resource);
        for (const auto &mode : old_modes) {
          kde_output_device_mode_v2_send_removed(mode.resource);
        }
      });
    }

    /**
     * @brief Replace the custom modes of an output, like the display settings of the user.
     * @param name The output to change.
     * @param modes All custom modes that the output has afterwards.
     */
    void edit_custom_modes(const std::string &name, const std::vector<vdd::KwinCustomMode> &modes) {
      on_thread([this, &name, &modes]() {
        replace_custom_modes(*std::ranges::find(outputs_, name, &Output::name), modes);
      });
    }

    void disable_output(const std::string &name) {
      on_thread([this, &name]() {
        for (auto &output : outputs_) {
          if (output.name == name) {
            kde_output_device_v2_send_enabled(output.device, 0);
            schedule_done(output);
          }
        }
      });
    }

    /**
     * @brief Send the delayed "done" events now.
     */
    void finish_changes() {
      on_thread([this]() {
        send_done();
      });
    }

    void drop_client() {
      on_thread([this]() {
        wl_client_destroy(wl_resource_get_client(registry_));
      });
    }

    std::atomic<int> transform {WL_OUTPUT_TRANSFORM_90};  ///< Rotation of the output, as KWin restores it.
    std::atomic<bool> mirrors {true};  ///< Whether the output mirrors another, as KWin restores it.

  private:
    struct Mode {
      wl_resource *resource {};
      vdd::KwinCustomMode value {};
      bool custom {false};
    };

    struct Output {
      std::string name;
      wl_resource *stream {};
      wl_resource *device {};
      std::list<Mode> modes {};
      wl_resource *current {};
      bool changed {false};  ///< Whether a "done" event is due.
    };

    struct ModeList {
      vdd::DisplayMode next {};
      std::vector<vdd::KwinCustomMode> modes {};
    };

    struct Configuration {
      FakeKwin *kwin {};
      std::vector<std::function<void()>> changes {};
    };

    static FakeKwin &self(wl_resource *resource) {
      return *static_cast<FakeKwin *>(wl_resource_get_user_data(resource));
    }

    static void destroy(wl_client *, wl_resource *resource) {
      wl_resource_destroy(resource);
    }

    Output *find(const wl_resource *device) {
      const auto it = std::ranges::find(outputs_, device, &Output::device);
      return it == outputs_.end() ? nullptr : &*it;
    }

    void add_mode(Output &output, const vdd::KwinCustomMode &value, const bool custom) {
      auto *const client = wl_resource_get_client(output.device);
      auto *const resource = wl_resource_create(client, &kde_output_device_mode_v2_interface, wl_resource_get_version(output.device), 0);
      static const struct kde_output_device_mode_v2_interface requests {.release = destroy};
      wl_resource_set_implementation(resource, &requests, this, nullptr);
      output.modes.push_back({.resource = resource, .value = value, .custom = custom});
      kde_output_device_v2_send_mode(output.device, resource);
      kde_output_device_mode_v2_send_size(resource, static_cast<int>(value.mode.width), static_cast<int>(value.mode.height));
      kde_output_device_mode_v2_send_refresh(resource, static_cast<int>(value.mode.refresh_rate_millihz));
      kde_output_device_mode_v2_send_flags(resource, custom ? KDE_OUTPUT_DEVICE_MODE_V2_FLAGS_CUSTOM : 0);
      if (value.timings) {
        const auto &t = *value.timings;
        kde_output_device_mode_v2_send_cvt(resource, t.dot_clock_khz, t.hdisplay, t.hsync_start, t.hsync_end, t.htotal, t.hskew, t.vdisplay, t.vsync_start, t.vsync_end, t.vtotal, t.vscan, t.flags);
      }
    }

    void schedule_done(Output &output) {
      output.changed = true;
      wl_event_source_timer_update(done_timer_, static_cast<int>(behavior_.done_delay.count()));
    }

    void send_done() {
      for (auto &output : outputs_) {
        if (std::exchange(output.changed, false)) {
          kde_output_device_v2_send_done(output.device);
        }
      }
    }

    void select(Output &output, wl_resource *mode) {
      if (output.current != mode) {
        output.current = mode;
        kde_output_device_v2_send_current_mode(output.device, mode);
        schedule_done(output);
      }
    }

    void replace_custom_modes(Output &output, const std::vector<vdd::KwinCustomMode> &modes) {
      saved_modes_ = modes;
      // KWin announces all modes again, then the current one, and then removes the old ones. The current mode stays.
      const auto old_modes = std::exchange(output.modes, {});
      const auto current = *std::ranges::find(old_modes, output.current, &Mode::resource);
      for (const auto &mode : old_modes) {
        if (!mode.custom) {
          add_mode(output, mode.value, false);
        }
      }
      if (behavior_.adds_custom_modes) {
        for (const auto &mode : modes) {
          add_mode(output, mode, true);
        }
      }
      auto kept = std::ranges::find(output.modes, current.value, &Mode::value);
      if (kept == output.modes.end()) {
        add_mode(output, current.value, current.custom);
        kept = std::prev(output.modes.end());
      }
      select(output, kept->resource);
      for (const auto &mode : old_modes) {
        kde_output_device_mode_v2_send_removed(mode.resource);
      }
      schedule_done(output);
    }

    void make_output(const std::string &name, const int width, const int height, wl_resource *stream, const bool is_new = true) {
      auto *const device = wl_resource_create(wl_resource_get_client(registry_), &kde_output_device_v2_interface, wl_resource_get_version(registry_), 0);
      static const struct kde_output_device_v2_interface requests {.release = destroy};
      wl_resource_set_implementation(device, &requests, this, nullptr);
      auto &output = outputs_.emplace_back(Output {.name = name, .stream = stream, .device = device});
      kde_output_device_registry_v2_send_output(registry_, device);
      kde_output_device_v2_send_geometry(device, 0, 0, width, height, 0, "", "", 0);
      kde_output_device_v2_send_name(device, name.c_str());
      add_mode(output, {.mode = {static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height), 60'000}}, false);
      for (const auto &mode : std::vector {saved_modes_}) {
        add_mode(output, mode, true);
      }
      select(output, output.modes.front().resource);
      kde_output_device_v2_send_enabled(device, 1);
      if (is_new) {
        schedule_done(output);
      } else {
        output.changed = false;
        kde_output_device_v2_send_done(device);
      }
    }

    template<class Condition>
    void erase_outputs(const Condition &condition) {
      std::erase_if(outputs_, [&condition](const Output &output) {
        if (condition(output)) {
          kde_output_device_v2_send_removed(output.device);
          return true;
        }
        return false;
      });
    }

    static void bind_devices(wl_client *client, void *data, const std::uint32_t version, const std::uint32_t id) {
      auto &kwin = *static_cast<FakeKwin *>(data);
      kwin.registry_ = wl_resource_create(client, &kde_output_device_registry_v2_interface, static_cast<int>(version), id);
      // The resources are gone with the client, so forget its outputs.
      wl_resource_set_implementation(kwin.registry_, nullptr, data, [](wl_resource *resource) {
        self(resource).outputs_.clear();
      });
      if (kwin.behavior_.duplicates_output) {
        return;
      }
      kwin.make_output("DP-1", 3840, 2160, nullptr, false);
    }

    static void bind_screencast(wl_client *client, void *data, const std::uint32_t version, const std::uint32_t id) {
      static const struct zkde_screencast_unstable_v1_interface requests {
        .destroy = destroy,
        .stream_virtual_output_with_description = [](wl_client *stream_client, wl_resource *resource, const std::uint32_t stream_id, const char *name, const char *description, const int width, const int height, wl_fixed_t, std::uint32_t) {
          auto &kwin = self(resource);
          kwin.description_ = description;
          auto *const stream = wl_resource_create(stream_client, &zkde_screencast_stream_unstable_v1_interface, wl_resource_get_version(resource), stream_id);
          static const struct zkde_screencast_stream_unstable_v1_interface stream_requests {.close = destroy};
          wl_resource_set_implementation(stream, &stream_requests, &kwin, [](wl_resource *closed) {
            self(closed).erase_outputs([closed](const Output &output) {
              return output.stream == closed;
            });
          });
          const auto full_name = std::string {"Virtual-"} + name;
          if (kwin.behavior_.makes_output) {
            kwin.make_output(full_name, width, height, stream);
          }
          if (kwin.behavior_.stream_fails) {
            // KWin keeps the output until the client closes the stream.
            zkde_screencast_stream_unstable_v1_send_failed(stream, "no renderer");
          }
          if (kwin.behavior_.duplicates_output) {
            kwin.make_output(full_name, width, height, nullptr);
          }
        },
      };
      wl_resource_set_implementation(wl_resource_create(client, &zkde_screencast_unstable_v1_interface, static_cast<int>(version), id), &requests, data, nullptr);
    }

    static void bind_management(wl_client *client, void *data, const std::uint32_t version, const std::uint32_t id) {
      static const struct kde_output_management_v2_interface requests {
        .create_configuration = create_configuration,
        .create_mode_list = create_mode_list,
      };
      wl_resource_set_implementation(wl_resource_create(client, &kde_output_management_v2_interface, static_cast<int>(version), id), &requests, data, nullptr);
    }

    static void create_mode_list(wl_client *client, wl_resource *management, const std::uint32_t id) {
      static const auto list = [](wl_resource *resource) -> ModeList & {
        return *static_cast<ModeList *>(wl_resource_get_user_data(resource));
      };
      static const struct kde_mode_list_v2_interface requests {
        .destroy = destroy,
        .add_mode = [](wl_client *, wl_resource *resource) {
          list(resource).modes.push_back({.mode = list(resource).next});
        },
        .set_resolution = [](wl_client *, wl_resource *resource, const std::uint32_t width, const std::uint32_t height) {
          list(resource).next.width = width;
          list(resource).next.height = height;
        },
        .set_refresh_rate = [](wl_client *, wl_resource *resource, const std::uint32_t refresh_rate) {
          list(resource).next.refresh_rate_millihz = refresh_rate;
        },
        .set_reduced_blanking = [](wl_client *, wl_resource *, std::uint32_t) {
        },
        .add_cvt = [](wl_client *, wl_resource *resource, const std::uint32_t clock, const std::uint32_t hdisplay, const std::uint32_t hsync_start, const std::uint32_t hsync_end, const std::uint32_t htotal, const std::uint32_t hskew, const std::uint32_t vdisplay, const std::uint32_t vsync_start, const std::uint32_t vsync_end, const std::uint32_t vtotal, const std::uint32_t vscan, const std::uint32_t flags) {
          const auto small = [](const std::uint32_t value) {
            return static_cast<std::uint16_t>(value);
          };
          const auto rate = static_cast<std::uint32_t>(std::uint64_t {clock} * 1'000'000 / htotal / vtotal);
          list(resource).modes.push_back({
            .mode = {hdisplay, vdisplay, rate},
            .timings = vdd::KwinModeTimings {clock, small(hdisplay), small(hsync_start), small(hsync_end), small(htotal), small(hskew), small(vdisplay), small(vsync_start), small(vsync_end), small(vtotal), small(vscan), flags},
          });
        },
      };
      wl_resource_set_implementation(wl_resource_create(client, &kde_mode_list_v2_interface, wl_resource_get_version(management), id), &requests, new ModeList, [](wl_resource *resource) {
        delete &list(resource);
      });
    }

    static void create_configuration(wl_client *client, wl_resource *management, const std::uint32_t id) {
      static const auto configuration = [](wl_resource *resource) -> Configuration & {
        return *static_cast<Configuration *>(wl_resource_get_user_data(resource));
      };
      static const struct kde_output_configuration_v2_interface requests {
        .mode = [](wl_client *, wl_resource *resource, wl_resource *device, wl_resource *mode) {
          configuration(resource).changes.push_back([kwin = configuration(resource).kwin, device, mode]() {
            if (auto *const output = kwin->find(device)) {
              kwin->select(*output, mode);
            }
          });
        },
        .transform = [](wl_client *, wl_resource *resource, wl_resource *, int32_t value) {
          configuration(resource).changes.push_back([kwin = configuration(resource).kwin, value]() {
            kwin->transform = value;
          });
        },
        .apply = [](wl_client *apply_client, wl_resource *resource) {
          auto &[kwin, changes] = configuration(resource);
          const auto &behavior = kwin->behavior_;
          if (behavior.drops_client_on_apply) {
            shutdown(wl_client_get_fd(apply_client), SHUT_RDWR);
            return;
          }
          if (behavior.ignores_apply) {
            return;
          }
          if (behavior.rejects_apply) {
            if (!behavior.rejects_apply->empty()) {
              kde_output_configuration_v2_send_failure_reason(resource, behavior.rejects_apply->c_str());
            }
            kde_output_configuration_v2_send_failed(resource);
            return;
          }
          for (const auto &change : changes) {
            change();
          }
          kde_output_configuration_v2_send_applied(resource);
          if (behavior.removes_outputs_after_apply) {
            kwin->erase_outputs([](const Output &) {
              return true;
            });
          }
        },
        .destroy = destroy,
        .set_replication_source = [](wl_client *, wl_resource *resource, wl_resource *, const char *source) {
          configuration(resource).changes.push_back([kwin = configuration(resource).kwin, mirrors = *source != '\0']() {
            kwin->mirrors = mirrors;
          });
        },
        .set_custom_modes = [](wl_client *, wl_resource *resource, wl_resource *device, wl_resource *list) {
          configuration(resource).changes.push_back([kwin = configuration(resource).kwin, device, modes = static_cast<ModeList *>(wl_resource_get_user_data(list))->modes]() {
            if (auto *const output = kwin->find(device)) {
              kwin->replace_custom_modes(*output, modes);
            }
          });
        },
      };
      wl_resource_set_implementation(wl_resource_create(client, &kde_output_configuration_v2_interface, wl_resource_get_version(management), id), &requests, new Configuration {.kwin = &self(management)}, [](wl_resource *resource) {
        delete &configuration(resource);
      });
    }

    // Used only on thread_ after the constructor.
    Behavior behavior_;
    wl_display *display_ {};
    wl_resource *registry_ {};
    std::list<Output> outputs_;
    std::vector<vdd::KwinCustomMode> saved_modes_;

    std::filesystem::path folder_;
    std::mutex mutex_;
    std::vector<std::function<void()>> tasks_;  ///< Guarded by mutex_.
    std::string description_;
    int syncs_ {0};
    wl_protocol_logger *logger_ {};
    wl_event_source *done_timer_ {};
    std::jthread thread_;
  };

  /**
   * @brief The real output system, connected to the stand-in. WAYLAND_DISPLAY never names the user's session here.
   */
  class KwinOutputSystemTest: public ::testing::Test {
  protected:
    static constexpr auto kName {"Virtual-vd-1"};

    KwinOutputSystemTest() {
      if (const char *value = std::getenv("WAYLAND_DISPLAY")) {
        original_display_ = value;
      }
      setenv("WAYLAND_DISPLAY", "/nonexistent/wayland", 1);
      if (const char *value = std::getenv("XDG_SESSION_TYPE")) {
        original_session_type_ = value;
      }
      setenv("XDG_SESSION_TYPE", "wayland", 1);
    }

    ~KwinOutputSystemTest() override {
      system_.reset();
      if (original_display_) {
        setenv("WAYLAND_DISPLAY", original_display_->c_str(), 1);
      } else {
        unsetenv("WAYLAND_DISPLAY");
      }
      if (original_session_type_) {
        setenv("XDG_SESSION_TYPE", original_session_type_->c_str(), 1);
      } else {
        unsetenv("XDG_SESSION_TYPE");
      }
    }

    void start(Behavior behavior = {}) {
      kwin_ = std::make_unique<FakeKwin>(std::move(behavior));
      setenv("WAYLAND_DISPLAY", kwin_->socket_path().c_str(), 1);
    }

    static vdd::KwinDeadline soon(const std::chrono::milliseconds timeout = 5s) {
      return std::chrono::steady_clock::now() + timeout;
    }

    std::shared_ptr<vdd::KwinOutputSystem> make_system() {
      return vdd::make_kwin_output_system([this]() {
        return session_active_.load();
      });
    }

    vdd::OperationResult create() const {
      return system_->create_output(kName, "Test", 1920, 1080, soon());
    }

    /**
     * @brief Wait until the output system handled all events the stand-in sent.
     */
    void settle() const {
      kwin_->finish_changes();
      static_cast<void>(system_->availability(soon()));
    }

    static vdd::KwinModeTimings timings(const std::uint32_t clock_khz) {
      return {.dot_clock_khz = clock_khz, .hdisplay = 1920, .hsync_start = 1920, .hsync_end = 1920, .htotal = 2000, .vdisplay = 1080, .vsync_start = 1080, .vsync_end = 1080, .vtotal = 2000};
    }

    std::atomic<bool> session_active_ {true};
    std::optional<std::string> original_display_;
    std::optional<std::string> original_session_type_;
    std::unique_ptr<FakeKwin> kwin_;
    std::shared_ptr<vdd::KwinOutputSystem> system_ {make_system()};
  };
}  // namespace

TEST_F(KwinOutputSystemTest, BackendHoldsAnOutputForItsLease) {
  start();
  const vdd::KwinCustomMode foreign {.mode = {1280, 720, 59'000}};
  kwin_->save_modes({foreign});
  const auto backend = vdd::make_kwin_display_backend(system_);

  auto acquired = backend->acquire({.display_id = 1, .mode = {1920, 1080, 119'880}, .display_name = "Test"});
  ASSERT_TRUE(acquired.ok()) << acquired.detail;
  EXPECT_EQ(kwin_->output_names(), (std::vector<std::string> {"DP-1", kName}));
  EXPECT_EQ(kwin_->description(), "Test");
  EXPECT_EQ(acquired.lease->display().active_mode, (vdd::DisplayMode {1920, 1080, 119'880}));
  EXPECT_EQ(acquired.lease->display().physical_size, (vdd::PhysicalSize {1920, 1080}));

  const auto changed = acquired.lease->change_mode({2560, 1440, 60'000});
  ASSERT_TRUE(changed.ok()) << changed.detail;
  EXPECT_EQ(acquired.lease->display().active_mode, (vdd::DisplayMode {2560, 1440, 60'000}));
  EXPECT_EQ(kwin_->saved_modes().size(), 2u);

  acquired.lease.reset();
  EXPECT_EQ(kwin_->output_names(), (std::vector<std::string> {"DP-1"}));
  EXPECT_EQ(kwin_->saved_modes(), (std::vector<vdd::KwinCustomMode> {foreign}));
}

TEST_F(KwinOutputSystemTest, ModeChangeAfterAResizeKeepsOtherToolsCustomModes) {
  start();
  const vdd::KwinCustomMode foreign {.mode = {1920, 1080, 60'000}, .timings = vdd::KwinModeTimings {148'500, 1920, 2008, 2052, 2200, 0, 1080, 1084, 1089, 1125, 0, 0}};
  kwin_->save_modes({foreign});
  const auto backend = vdd::make_kwin_display_backend(system_);
  auto acquired = backend->acquire({.display_id = 1, .mode = {1920, 1080, 120'000}});
  ASSERT_TRUE(acquired.ok()) << acquired.detail;

  kwin_->resize_output(kName, 1280, 720);
  settle();
  ASSERT_EQ(acquired.lease->display().active_mode, (vdd::DisplayMode {1280, 720, 60'000}));
  const auto changed = acquired.lease->change_mode({2560, 1440, 60'000});
  ASSERT_TRUE(changed.ok()) << changed.detail;
  ASSERT_EQ(kwin_->saved_modes().size(), 2u);
  EXPECT_EQ(kwin_->saved_modes().front(), foreign);

  acquired.lease.reset();
  EXPECT_EQ(kwin_->saved_modes(), (std::vector<vdd::KwinCustomMode> {foreign}));
}

TEST_F(KwinOutputSystemTest, ReleaseAfterAResizeKeepsTheLatestCustomModesOfOtherTools) {
  start();
  const vdd::KwinCustomMode deleted {.mode = {1280, 720, 59'000}};
  const vdd::KwinCustomMode added {.mode = {1600, 900, 59'000}};
  kwin_->save_modes({deleted});
  const auto backend = vdd::make_kwin_display_backend(system_);
  auto acquired = backend->acquire({.display_id = 1, .mode = {1920, 1080, 120'000}});
  ASSERT_TRUE(acquired.ok()) << acquired.detail;

  kwin_->edit_custom_modes(kName, {added, kwin_->saved_modes().back()});
  settle();
  kwin_->resize_output(kName, 1280, 720);
  settle();
  acquired.lease.reset();
  EXPECT_EQ(kwin_->saved_modes(), (std::vector<vdd::KwinCustomMode> {added}));
}

TEST_F(KwinOutputSystemTest, ReportsNoCustomModesAfterTheyAreCleared) {
  start();
  ASSERT_TRUE(create().ok());
  ASSERT_TRUE(system_->set_custom_modes(kName, {{.timings = timings(480'000)}}, soon()).ok());
  ASSERT_TRUE(system_->output(kName));
  EXPECT_EQ(system_->output(kName)->custom_modes.size(), 1u);
  ASSERT_TRUE(system_->set_custom_modes(kName, {}, soon()).ok());
  ASSERT_TRUE(system_->output(kName));
  EXPECT_TRUE(system_->output(kName)->custom_modes.empty());
}

TEST_F(KwinOutputSystemTest, NoSessionIsTemporary) {
  EXPECT_EQ(system_->availability(soon()).status, vdd::BackendStatus::Success);
  EXPECT_EQ(system_->unavailable_reason(soon()), vdd::UnavailableReason::SessionLocked);
  const auto created = create();
  EXPECT_EQ(created.status, vdd::BackendStatus::TemporarilyUnavailable);
  EXPECT_EQ(created.reason, vdd::UnavailableReason::SessionLocked);

  start();
  EXPECT_EQ(system_->unavailable_reason(soon()), vdd::UnavailableReason::None);
  EXPECT_TRUE(create().ok());
}

TEST_F(KwinOutputSystemTest, ReportsMissingProtocols) {
  struct Case {
    Behavior behavior;
    vdd::BackendStatus expected;
  };

  for (const auto &[behavior, expected] : std::vector<Case> {
         {{.screencast_version = 0}, vdd::BackendStatus::PermissionDenied},
         {{.screencast_version = 0, .management_version = 0, .devices_version = 0}, vdd::BackendStatus::Unsupported},
         {{.screencast_version = 3}, vdd::BackendStatus::Incompatible},
         {{.management_version = 0}, vdd::BackendStatus::Unsupported},
         {{.management_version = 21}, vdd::BackendStatus::Incompatible},
         {{.devices_version = 0}, vdd::BackendStatus::Unsupported},
         {{.devices_version = 23}, vdd::BackendStatus::Incompatible},
       }) {
    system_ = make_system();
    start(behavior);
    const auto availability = system_->availability(soon());
    EXPECT_EQ(availability.status, expected);
    EXPECT_FALSE(availability.detail.empty());
    EXPECT_EQ(create().status, expected);
  }
}

TEST_F(KwinOutputSystemTest, WorksWithTheOldestSupportedVersions) {
  start({.screencast_version = 4, .management_version = 22, .devices_version = 24});
  ASSERT_TRUE(create().ok());
  const auto mode = timings(480'000);
  ASSERT_TRUE(system_->set_mode(kName, {{.timings = mode}}, mode, soon()).ok());
  EXPECT_EQ(kwin_->transform, WL_OUTPUT_TRANSFORM_NORMAL);
  EXPECT_FALSE(kwin_->mirrors);
  ASSERT_TRUE(system_->output(kName));
  EXPECT_EQ(system_->output(kName)->current_mode, (vdd::DisplayMode {1920, 1080, 120'000}));
}

TEST_F(KwinOutputSystemTest, InactiveSessionIsTemporary) {
  start();
  session_active_ = false;
  EXPECT_EQ(system_->availability(soon()).status, vdd::BackendStatus::Success);
  EXPECT_EQ(system_->unavailable_reason(soon()), vdd::UnavailableReason::SessionLocked);
  session_active_ = true;
  EXPECT_EQ(system_->unavailable_reason(soon()), vdd::UnavailableReason::None);
}

TEST_F(KwinOutputSystemTest, X11SessionIsUnsupported) {
  // A Wayland compositor that does not answer can come back.
  EXPECT_EQ(system_->availability(soon()).status, vdd::BackendStatus::Success);
  unsetenv("XDG_SESSION_TYPE");
  EXPECT_EQ(system_->availability(soon()).status, vdd::BackendStatus::Success);

  setenv("XDG_SESSION_TYPE", "x11", 1);
  EXPECT_EQ(system_->availability(soon()).status, vdd::BackendStatus::Unsupported);
}

TEST_F(KwinOutputSystemTest, ApplicationKeepsItsPrivateSocket) {
  start();
  ASSERT_EQ(std::getenv("WAYLAND_SOCKET"), nullptr);
  setenv("WAYLAND_SOCKET", "0", 1);
  EXPECT_EQ(system_->unavailable_reason(soon()), vdd::UnavailableReason::SessionLocked);
  EXPECT_NE(std::getenv("WAYLAND_SOCKET"), nullptr);
  unsetenv("WAYLAND_SOCKET");
}

TEST_F(KwinOutputSystemTest, OutputOfAnotherClientIsNotOurs) {
  start({.makes_output = false, .other_client_is_first = true});
  EXPECT_FALSE(system_->create_output(kName, "Test", 1920, 1080, soon(200ms)).ok());
  EXPECT_FALSE(system_->output(kName));
}

TEST_F(KwinOutputSystemTest, FailedCreateLeavesNoOutput) {
  start({.stream_fails = true});
  auto created = create();
  EXPECT_EQ(created.status, vdd::BackendStatus::Failed);
  EXPECT_EQ(created.detail, "no renderer");
  EXPECT_EQ(kwin_->output_names(), (std::vector<std::string> {"DP-1"}));

  kwin_->set_behavior([](Behavior &behavior) {
    behavior.stream_fails = false;
    behavior.makes_output = false;
  });
  created = system_->create_output(kName, "Test", 1920, 1080, soon(50ms));
  EXPECT_EQ(created.status, vdd::BackendStatus::Failed);

  kwin_->set_behavior([](Behavior &behavior) {
    behavior.makes_output = true;
  });
  EXPECT_TRUE(create().ok());
  EXPECT_EQ(kwin_->output_names(), (std::vector<std::string> {"DP-1", kName}));
}

TEST_F(KwinOutputSystemTest, RefusesNameInUse) {
  start();
  settle();
  kwin_->add_output(kName);
  settle();
  EXPECT_EQ(create().status, vdd::BackendStatus::AlreadyExists);
  EXPECT_FALSE(system_->output(kName));
  EXPECT_EQ(kwin_->output_names(), (std::vector<std::string> {"DP-1", kName}));
}

TEST_F(KwinOutputSystemTest, UnfinishedOutputWithTheNameIsNotUnique) {
  start();
  ASSERT_TRUE(create().ok());
  kwin_->set_behavior([](Behavior &behavior) {
    behavior.done_delay = 1min;
  });
  kwin_->add_output(kName);
  EXPECT_EQ(system_->unavailable_reason(soon()), vdd::UnavailableReason::None);
  EXPECT_FALSE(system_->output(kName)) << "a capture by this name could show the other output";
  EXPECT_FALSE(system_->set_custom_modes(kName, {}, soon()).ok());
}

TEST_F(KwinOutputSystemTest, RefusesNameOfAnUnfinishedOutput) {
  start({.done_delay = 1min});
  EXPECT_EQ(system_->unavailable_reason(soon()), vdd::UnavailableReason::None);
  kwin_->add_output(kName);
  EXPECT_EQ(system_->unavailable_reason(soon()), vdd::UnavailableReason::None);
  EXPECT_EQ(system_->create_output(kName, "Test", 1920, 1080, soon(200ms)).status, vdd::BackendStatus::AlreadyExists);
}

TEST_F(KwinOutputSystemTest, NeverUsesAnotherOutputWithTheName) {
  start();
  ASSERT_TRUE(create().ok());
  ASSERT_TRUE(system_->output(kName));

  kwin_->add_output(kName);
  settle();
  EXPECT_FALSE(system_->output(kName));

  kwin_->remove_output(kName);
  kwin_->add_output(kName);
  settle();
  EXPECT_FALSE(system_->output(kName));
  EXPECT_FALSE(system_->set_custom_modes(kName, {}, soon()).ok());
}

TEST_F(KwinOutputSystemTest, FailsWhenKwinMakesTwoOutputsWithTheName) {
  start({.duplicates_output = true});
  EXPECT_EQ(create().status, vdd::BackendStatus::Failed);
  EXPECT_FALSE(system_->output(kName));
  EXPECT_EQ(kwin_->output_names(), (std::vector<std::string> {kName})) << "only the output of the other client stays";
}

TEST_F(KwinOutputSystemTest, FollowsChangesWhileIdle) {
  start();
  ASSERT_TRUE(create().ok());
  ASSERT_TRUE(system_->output(kName));
  EXPECT_TRUE(system_->output(kName)->enabled);

  // No call to the output system in between, which would also handle the events.
  const auto wait_until = [](const auto &condition) {
    for (const auto limit = soon(); !condition() && std::chrono::steady_clock::now() < limit;) {
      std::this_thread::sleep_for(1ms);
    }
    return condition();
  };
  kwin_->disable_output(kName);
  EXPECT_TRUE(wait_until([this]() {
    const auto output = system_->output(kName);
    return output && !output->enabled;
  }));
  kwin_->remove_output(kName);
  EXPECT_TRUE(wait_until([this]() {
    return !system_->output(kName);
  }));
}

TEST_F(KwinOutputSystemTest, ConnectsAgainAfterTheConnectionIsLost) {
  start();
  ASSERT_TRUE(create().ok());
  kwin_->drop_client();
  settle();
  EXPECT_FALSE(system_->output(kName));
  EXPECT_TRUE(create().ok());
  EXPECT_TRUE(system_->output(kName));
}

TEST_F(KwinOutputSystemTest, ReportsRejectedChanges) {
  start({.rejects_apply = "too many modes"});
  ASSERT_TRUE(create().ok());
  const auto mode = timings(240'000);
  EXPECT_EQ(system_->set_mode(kName, {{.timings = mode}}, mode, soon()).detail, "too many modes");

  kwin_->set_behavior([](Behavior &behavior) {
    behavior.rejects_apply = "";
  });
  const auto rejected = system_->set_custom_modes(kName, {}, soon());
  EXPECT_EQ(rejected.status, vdd::BackendStatus::Failed);
  EXPECT_FALSE(rejected.detail.empty());
  EXPECT_TRUE(system_->output(kName));
}

TEST_F(KwinOutputSystemTest, FailsWithoutTheRequestedMode) {
  start({.adds_custom_modes = false});
  ASSERT_TRUE(create().ok());
  const auto mode = timings(240'000);
  const auto result = system_->set_mode(kName, {{.timings = mode}}, mode, soon());
  EXPECT_EQ(result.detail, "KWin did not add the requested custom mode");
  EXPECT_TRUE(system_->output(kName)) << "the caller can go back to the earlier mode";
}

TEST_F(KwinOutputSystemTest, OutputDisappearsAfterAChange) {
  start({.removes_outputs_after_apply = true});
  ASSERT_TRUE(create().ok());
  const auto mode = timings(240'000);
  EXPECT_FALSE(system_->set_custom_modes(kName, {{.timings = mode}}, soon()).ok());
}

TEST_F(KwinOutputSystemTest, LostConnectionDuringChange) {
  start({.drops_client_on_apply = true});
  ASSERT_TRUE(create().ok());
  EXPECT_FALSE(system_->set_custom_modes(kName, {}, soon()).ok());
  settle();
  EXPECT_FALSE(system_->output(kName));
}

TEST_F(KwinOutputSystemTest, LateChangeRemovesTheOutput) {
  start({.ignores_apply = true});
  ASSERT_TRUE(create().ok());
  EXPECT_FALSE(system_->set_custom_modes(kName, {}, soon(50ms)).ok());
  settle();
  EXPECT_FALSE(system_->output(kName));
  EXPECT_EQ(kwin_->output_names(), (std::vector<std::string> {"DP-1"}));
}

TEST_F(KwinOutputSystemTest, ChangeThatNeverStartedKeepsTheOutput) {
  std::promise<void> entered;
  std::promise<void> go_on;
  std::atomic<bool> blocks {false};
  system_ = vdd::make_kwin_output_system([&]() {
    if (blocks.exchange(false)) {
      entered.set_value();
      go_on.get_future().wait();
    }
    return true;
  });
  start();
  ASSERT_TRUE(create().ok());

  blocks = true;
  auto query = std::async(std::launch::async, [this]() {
    return system_->availability(soon());
  });
  entered.get_future().wait();
  EXPECT_FALSE(system_->set_custom_modes(kName, {}, soon(-1s)).ok());
  go_on.set_value();
  query.get();
  settle();
  EXPECT_TRUE(system_->output(kName));
  EXPECT_EQ(kwin_->output_names(), (std::vector<std::string> {"DP-1", kName}));
  system_.reset();
}

TEST_F(KwinOutputSystemTest, NewOutputWaitsForALateRemoval) {
  std::promise<void> entered;
  std::promise<void> go_on;
  std::atomic<bool> blocks {false};
  system_ = vdd::make_kwin_output_system([&]() {
    if (blocks.exchange(false)) {
      entered.set_value();
      go_on.get_future().wait();
    }
    return true;
  });
  start();
  ASSERT_TRUE(create().ok());

  blocks = true;
  auto query = std::async(std::launch::async, [this]() {
    return system_->availability(soon());
  });
  entered.get_future().wait();
  system_->close_output(kName, soon(20ms));
  EXPECT_EQ(kwin_->output_names(), (std::vector<std::string> {"DP-1", kName})) << "not removed yet";
  auto next = std::async(std::launch::async, [this]() {
    return create();
  });
  go_on.set_value();
  query.get();
  EXPECT_TRUE(next.get().ok());
  EXPECT_TRUE(system_->output(kName));
  EXPECT_EQ(kwin_->output_names(), (std::vector<std::string> {"DP-1", kName})) << "one output, not the old and the new one";
  system_.reset();
}

TEST_F(KwinOutputSystemTest, LateRemovalStillRemovesTheOutput) {
  start();
  ASSERT_TRUE(create().ok());
  system_->close_output(kName, soon(-1s));
  settle();
  EXPECT_EQ(kwin_->output_names(), (std::vector<std::string> {"DP-1"}));

  ASSERT_TRUE(create().ok());
  kwin_->set_behavior([](Behavior &behavior) {
    behavior.answers = false;
  });
  system_->close_output(kName, soon(50ms));
  EXPECT_FALSE(system_->output(kName));
  kwin_->set_behavior([](Behavior &behavior) {
    behavior.answers = true;
  });
  settle();
  EXPECT_EQ(kwin_->output_names(), (std::vector<std::string> {"DP-1"}));
}

TEST_F(KwinOutputSystemTest, LateQueryKeepsTheOutput) {
  start();
  ASSERT_TRUE(create().ok());
  EXPECT_EQ(system_->availability(soon(-1s)).status, vdd::BackendStatus::Success);
  EXPECT_EQ(system_->unavailable_reason(soon(-1s)), vdd::UnavailableReason::BackendBusy);
  settle();
  EXPECT_TRUE(system_->output(kName));
  EXPECT_EQ(kwin_->output_names(), (std::vector<std::string> {"DP-1", kName}));
}

TEST_F(KwinOutputSystemTest, RunsCommandsThatArriveDuringAnother) {
  start({.makes_output = false});
  settle();
  auto creating = std::async(std::launch::async, [this]() {
    return system_->create_output(kName, "Test", 1920, 1080, soon(200ms));
  });
  std::vector<std::future<vdd::UnavailableReason>> queries;
  for (int i = 0; i < 8; ++i) {
    queries.push_back(std::async(std::launch::async, [this]() {
      return system_->unavailable_reason(soon());
    }));
  }
  EXPECT_FALSE(creating.get().ok());
  for (auto &query : queries) {
    EXPECT_EQ(query.get(), vdd::UnavailableReason::None);
  }
}

TEST_F(KwinOutputSystemTest, SilentCompositorDoesNotBlock) {
  start({.answers = false});
  EXPECT_EQ(system_->unavailable_reason(soon(50ms)), vdd::UnavailableReason::BackendBusy);
  // The worker has the same deadline, so the destructor does not wait for an answer.
  const auto begin = std::chrono::steady_clock::now();
  system_.reset();
  EXPECT_LT(std::chrono::steady_clock::now() - begin, 2s);
}

TEST_F(KwinOutputSystemTest, FullListenQueueDoesNotBlock) {
  start({.answers = false});
  // Each probe leaves a connection in the listen queue, which is full after a few of them.
  for (int i = 0; i < 7; ++i) {
    EXPECT_EQ(system_->unavailable_reason(soon(50ms)), vdd::UnavailableReason::BackendBusy);
  }
  auto stopped = std::async(std::launch::async, [this]() {
    system_.reset();
  });
  EXPECT_EQ(stopped.wait_for(2s), std::future_status::ready);
  // The compositor must answer again, or a blocked worker never ends.
  kwin_->set_behavior([](Behavior &behavior) {
    behavior.answers = true;
  });
  stopped.get();
}

TEST_F(KwinOutputSystemTest, FindsTheSocketLikeLibwayland) {
  std::optional<std::string> original_folder;
  if (const char *value = std::getenv("XDG_RUNTIME_DIR")) {
    original_folder = value;
  }
  start();
  const std::filesystem::path path {kwin_->socket_path()};
  setenv("WAYLAND_DISPLAY", path.filename().c_str(), 1);
  unsetenv("XDG_RUNTIME_DIR");
  EXPECT_EQ(system_->unavailable_reason(soon()), vdd::UnavailableReason::SessionLocked);
  setenv("XDG_RUNTIME_DIR", std::filesystem::relative(path.parent_path()).c_str(), 1);
  EXPECT_EQ(system_->unavailable_reason(soon()), vdd::UnavailableReason::SessionLocked) << "libwayland needs an absolute folder";
  setenv("XDG_RUNTIME_DIR", ("/" + std::string(200, 'x')).c_str(), 1);
  EXPECT_EQ(system_->unavailable_reason(soon()), vdd::UnavailableReason::SessionLocked) << "too long for a socket address";
  setenv("XDG_RUNTIME_DIR", path.parent_path().c_str(), 1);
  EXPECT_EQ(system_->unavailable_reason(soon()), vdd::UnavailableReason::None);

  // Without a name, libwayland uses wayland-0.
  system_ = make_system();
  unsetenv("WAYLAND_DISPLAY");
  EXPECT_EQ(system_->unavailable_reason(soon()), vdd::UnavailableReason::SessionLocked);
  std::filesystem::rename(path, path.parent_path() / "wayland-0");
  EXPECT_EQ(system_->unavailable_reason(soon()), vdd::UnavailableReason::None);

  if (original_folder) {
    setenv("XDG_RUNTIME_DIR", original_folder->c_str(), 1);
  } else {
    unsetenv("XDG_RUNTIME_DIR");
  }
}

TEST_F(KwinOutputSystemTest, FactoryReturnsOneBackend) {
  const auto backend = vdd::make_display_backend();
  ASSERT_NE(backend, nullptr);
  EXPECT_EQ(vdd::make_display_backend(), backend);
  EXPECT_EQ(backend->capabilities().max_displays, 1u);
}

#endif
