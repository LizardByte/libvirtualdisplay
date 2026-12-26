#if defined(VDD_ENABLE_KWIN_BACKEND)

  #include "virtual_display/driver/kwin_output_system.h"

  #include "kde-output-device-v2-client-protocol.h"
  #include "kde-output-management-v2-client-protocol.h"
  #include "zkde-screencast-unstable-v1-client-protocol.h"

  #include <algorithm>
  #include <atomic>
  #include <cerrno>
  #include <chrono>
  #include <cstdint>
  #include <cstdlib>
  #include <deque>
  #include <functional>
  #include <future>
  #include <list>
  #include <map>
  #include <memory>
  #include <mutex>
  #include <optional>
  #include <poll.h>
  #include <string>
  #include <string_view>
  #include <sys/eventfd.h>
  #include <sys/socket.h>
  #include <sys/un.h>
  #include <systemd/sd-login.h>
  #include <thread>
  #include <unistd.h>
  #include <utility>
  #include <vector>
  #include <wayland-client.h>

namespace virtual_display::driver {
  namespace {
    using namespace std::chrono_literals;

    using Clock = std::chrono::steady_clock;

    constexpr std::uint32_t kScreencastMinVersion = 4;  ///< First version with stream_virtual_output_with_description.
    constexpr std::uint32_t kManagementMinVersion = 22;  ///< First version with kde_mode_list_v2.add_cvt.
    constexpr std::uint32_t kDevicesMinVersion = 24;  ///< First version with kde_output_device_mode_v2.cvt.

    // The listeners below have a handler for each event up to these versions.
    constexpr std::uint32_t kScreencastMaxVersion = 6;
    constexpr std::uint32_t kManagementMaxVersion = 22;
    constexpr std::uint32_t kDevicesMaxVersion = 26;

    /**
     * @brief Destroys a Wayland object with the given function.
     */
    template<auto Destroy>
    struct Deleter {
      void operator()(auto *object) const {
        Destroy(object);
      }
    };

    /**
     * @brief Destroys a mode, and tells KWin about it where the bound version can.
     */
    template<auto Destroy, auto Release, std::uint32_t ReleaseSince>
    struct ReleaseDeleter {
      void operator()(auto *object) const {
        wl_proxy_get_version(reinterpret_cast<wl_proxy *>(object)) >= ReleaseSince ? Release(object) : Destroy(object);
      }
    };

    using DisplayPtr = std::unique_ptr<wl_display, Deleter<wl_display_disconnect>>;
    using RegistryPtr = std::unique_ptr<wl_registry, Deleter<wl_registry_destroy>>;
    using CallbackPtr = std::unique_ptr<wl_callback, Deleter<wl_callback_destroy>>;
    using ScreencastPtr = std::unique_ptr<zkde_screencast_unstable_v1, Deleter<zkde_screencast_unstable_v1_destroy>>;
    using StreamPtr = std::unique_ptr<zkde_screencast_stream_unstable_v1, Deleter<zkde_screencast_stream_unstable_v1_close>>;
    using ManagementPtr = std::unique_ptr<kde_output_management_v2, Deleter<kde_output_management_v2_destroy>>;
    using ConfigurationPtr = std::unique_ptr<kde_output_configuration_v2, Deleter<kde_output_configuration_v2_destroy>>;
    using ModeListPtr = std::unique_ptr<kde_mode_list_v2, Deleter<kde_mode_list_v2_destroy>>;
    using DevicesPtr = std::unique_ptr<kde_output_device_registry_v2, Deleter<kde_output_device_registry_v2_destroy>>;
    using DevicePtr = std::unique_ptr<kde_output_device_v2, Deleter<kde_output_device_v2_release>>;
    using ModePtr = std::unique_ptr<kde_output_device_mode_v2, ReleaseDeleter<kde_output_device_mode_v2_destroy, kde_output_device_mode_v2_release, KDE_OUTPUT_DEVICE_MODE_V2_RELEASE_SINCE_VERSION>>;

    /**
     * @brief Handler for events that do not matter here. libwayland aborts on an event without a handler.
     */
    constexpr auto kIgnore = [](auto...) {
    };

    OperationResult failure(std::string detail) {
      return {.status = BackendStatus::Failed, .reason = UnavailableReason::None, .detail = std::move(detail)};
    }

    /**
     * @brief Connect to the socket that wl_display_connect() finds. That function waits without a limit while the
     *        compositor's listen queue is full, and this one does not wait.
     * @return The connection and None, or no connection and the reason.
     */
    std::pair<DisplayPtr, UnavailableReason> open_display() {
      // The private socket in WAYLAND_SOCKET is for one connection only, and the application needs it.
      if (std::getenv("WAYLAND_SOCKET")) {
        return {nullptr, UnavailableReason::SessionLocked};
      }
      const char *const name = std::getenv("WAYLAND_DISPLAY");
      std::string path {name ? name : "wayland-0"};
      if (!path.starts_with('/')) {
        const char *const folder = std::getenv("XDG_RUNTIME_DIR");
        if (!folder || *folder != '/') {
          return {nullptr, UnavailableReason::SessionLocked};
        }
        path = std::string {folder} + "/" + path;
      }
      sockaddr_un address {.sun_family = AF_UNIX, .sun_path = {}};
      if (path.size() >= sizeof(address.sun_path)) {
        return {nullptr, UnavailableReason::SessionLocked};
      }
      path.copy(address.sun_path, path.size());

      // The descriptor can stay nonblocking, because libwayland reads and writes with MSG_DONTWAIT.
      const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
      if (fd < 0) {
        return {nullptr, UnavailableReason::SessionLocked};
      }
      if (::connect(fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0) {
        // A Unix socket never gives EINPROGRESS. EAGAIN means that the listen queue is full.
        const auto reason = errno == EAGAIN ? UnavailableReason::BackendBusy : UnavailableReason::SessionLocked;
        ::close(fd);
        return {nullptr, reason};
      }
      DisplayPtr display {wl_display_connect_to_fd(fd)};
      const auto reason = display ? UnavailableReason::None : UnavailableReason::SessionLocked;
      return {std::move(display), reason};
    }

    /**
     * @brief The last state of each output this backend made, for callers on any thread.
     */
    class PublishedOutputs {
    public:
      std::optional<KwinOutputState> get(const std::string_view name) const {
        std::scoped_lock lock {mutex_};
        const auto it = outputs_.find(name);
        return it == outputs_.end() ? std::nullopt : std::optional {it->second};
      }

      void replace(std::map<std::string, KwinOutputState, std::less<>> outputs) {
        std::scoped_lock lock {mutex_};
        outputs_ = std::move(outputs);
      }

    private:
      mutable std::mutex mutex_;
      std::map<std::string, KwinOutputState, std::less<>> outputs_;
    };

    class KwinConnection;

    /**
     * @brief Commands for the worker thread, with a file descriptor that wakes its poll.
     */
    class CommandQueue {
    public:
      using Command = std::function<void(KwinConnection &)>;

      ~CommandQueue() {
        if (wake_fd_ >= 0) {
          ::close(wake_fd_);
        }
      }

      void push(Command command) {
        {
          std::scoped_lock lock {mutex_};
          commands_.push_back(std::move(command));
        }
        wake();
      }

      std::deque<Command> take() {
        std::scoped_lock lock {mutex_};
        return std::exchange(commands_, {});
      }

      void stop() {
        {
          std::scoped_lock lock {mutex_};
          stopped_ = true;
        }
        wake();
      }

      bool stopped() const {
        std::scoped_lock lock {mutex_};
        return stopped_;
      }

      int wake_fd() const {
        return wake_fd_;
      }

      void drain() const {
        eventfd_t count {};
        static_cast<void>(::eventfd_read(wake_fd_, &count));
      }

    private:
      void wake() const {
        static_cast<void>(::eventfd_write(wake_fd_, 1));
      }

      const int wake_fd_ {::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)};
      mutable std::mutex mutex_;
      std::deque<Command> commands_;
      bool stopped_ {false};
    };

    struct Session;
    struct Device;

    struct Mode {
      Device *device {};
      ModePtr proxy;
      KwinCustomMode value {};
      bool custom {false};

      bool complete() const {
        return value.mode.width != 0 && value.mode.height != 0 && value.mode.refresh_rate_millihz != 0;
      }
    };

    struct Device {
      Session *session {};
      std::list<Mode> modes;
      DevicePtr proxy;
      std::uint64_t number {0};  ///< Position in the order in which KWin announced the outputs.
      std::string name;
      bool enabled {false};
      PhysicalSize physical_size {};
      kde_output_device_mode_v2 *current_mode {};

      // KWin sends changes in groups. These hold the values at the end of the last group.
      bool changing {true};  ///< Whether a group began, and its end is still to come.
      KwinOutputState committed {};
    };

    struct Stream {
      Session *session {};
      StreamPtr proxy;
      Device *device {};  ///< The output KWin made for the stream.
      bool had_device {false};  ///< KWin allows equal names, so a later output with the name is not the stream's.
      std::optional<std::string> error {};
      CallbackPtr fence;  ///< Answered before KWin handles the stream request.
      std::optional<std::uint64_t> first_number {};  ///< Set when KWin answers the fence. Outputs with a lower number belong to other clients.
    };

    /**
     * @brief Everything that lives as long as one Wayland connection. Members are destroyed before the display.
     */
    struct Session {
      PublishedOutputs &published;
      DisplayPtr display;
      RegistryPtr registry {};
      ScreencastPtr screencast {};
      ManagementPtr management {};
      DevicesPtr device_registry {};
      std::uint32_t screencast_version {0};  ///< What KWin offers, zero if nothing.
      std::uint32_t management_version {0};
      std::uint32_t devices_version {0};
      std::uint64_t announced {0};  ///< Number of outputs that KWin announced so far.
      std::list<Device> devices {};
      std::map<std::string, Stream, std::less<>> streams {};

      ~Session() {
        published.replace({});
      }

      /**
       * @brief The output that a stream made, unless it is gone or another output has the same name.
       */
      const Device *owned_device(const std::string_view name) const {
        const auto stream = streams.find(name);
        if (stream == streams.end() || stream->second.error || !stream->second.device) {
          return nullptr;
        }
        // Count unfinished outputs too, because KWin sends the name before the end of the group.
        return std::ranges::count(devices, name, &Device::name) == 1 ? stream->second.device : nullptr;
      }

      void publish() const {
        std::map<std::string, KwinOutputState, std::less<>> outputs;
        for (const auto &[name, stream] : streams) {
          if (const auto *device = owned_device(name)) {
            outputs.emplace(name, device->committed);
          }
        }
        published.replace(std::move(outputs));
      }

      void commit(Device &device) {
        device.changing = false;
        auto earlier_custom_modes = std::move(device.committed.custom_modes);
        device.committed = {.enabled = device.enabled, .physical_size = device.physical_size};
        for (const auto &mode : device.modes) {
          if (!mode.complete()) {
            continue;
          }
          if (mode.proxy.get() == device.current_mode) {
            device.committed.current_mode = mode.value.mode;
          }
          if (mode.custom) {
            device.committed.custom_modes.push_back(mode.value);
          }
        }
        // A capture client can resize the output. KWin can then stop announcing the custom modes, but it keeps them
        // saved, and a change that leaves them out deletes them. When a user deletes modes, KWin still announces a
        // current custom mode. If the output is at another mode and the user deletes all custom modes, this looks like
        // a resize, and the deleted modes come back.
        if (device.committed.custom_modes.empty()) {
          device.committed.custom_modes = std::move(earlier_custom_modes);
        }
        if (const auto stream = streams.find(device.name); stream != streams.end() && stream->second.first_number && device.number >= *stream->second.first_number && !stream->second.had_device) {
          stream->second.device = &device;
          stream->second.had_device = true;
        }
        publish();
      }

      void remove(const Device &device) {
        for (auto &[_, stream] : streams) {
          if (stream.device == &device) {
            stream.device = nullptr;
          }
        }
        devices.remove_if([&device](const Device &entry) {
          return &entry == &device;
        });
        publish();
      }
    };

    /**
     * @brief Get the output for an event that starts or extends a group of changes.
     */
    Device &changed(void *data) {
      auto &device = *static_cast<Device *>(data);
      device.changing = true;
      return device;
    }

    constexpr kde_output_device_mode_v2_listener kModeListener {
      .size = [](void *data, kde_output_device_mode_v2 *, const std::int32_t width, const std::int32_t height) {
        auto &mode = static_cast<Mode *>(data)->value.mode;
        mode.width = static_cast<std::uint32_t>(std::max(width, 0));
        mode.height = static_cast<std::uint32_t>(std::max(height, 0));
      },
      .refresh = [](void *data, kde_output_device_mode_v2 *, const std::int32_t refresh) {
        static_cast<Mode *>(data)->value.mode.refresh_rate_millihz = static_cast<std::uint32_t>(std::max(refresh, 0));
      },
      .preferred = kIgnore,
      .removed = [](void *data, kde_output_device_mode_v2 *proxy) {
        auto &device = changed(static_cast<Mode *>(data)->device);
        if (device.current_mode == proxy) {
          device.current_mode = nullptr;
        }
        device.modes.remove_if([proxy](const Mode &mode) {
          return mode.proxy.get() == proxy;
        });
      },
      .flags = [](void *data, kde_output_device_mode_v2 *, const std::uint32_t flags) {
        static_cast<Mode *>(data)->custom = (flags & KDE_OUTPUT_DEVICE_MODE_V2_FLAGS_CUSTOM) != 0;
      },
      .cvt = [](void *data, kde_output_device_mode_v2 *, const std::uint32_t dot_clock, const std::uint32_t hdisplay, const std::uint32_t hsync_start, const std::uint32_t hsync_end, const std::uint32_t htotal, const std::uint32_t hskew, const std::uint32_t vdisplay, const std::uint32_t vsync_start, const std::uint32_t vsync_end, const std::uint32_t vtotal, const std::uint32_t vscan, const std::uint32_t flags) {
        static_cast<Mode *>(data)->value.timings = KwinModeTimings {
          .dot_clock_khz = dot_clock,
          .hdisplay = static_cast<std::uint16_t>(hdisplay),
          .hsync_start = static_cast<std::uint16_t>(hsync_start),
          .hsync_end = static_cast<std::uint16_t>(hsync_end),
          .htotal = static_cast<std::uint16_t>(htotal),
          .hskew = static_cast<std::uint16_t>(hskew),
          .vdisplay = static_cast<std::uint16_t>(vdisplay),
          .vsync_start = static_cast<std::uint16_t>(vsync_start),
          .vsync_end = static_cast<std::uint16_t>(vsync_end),
          .vtotal = static_cast<std::uint16_t>(vtotal),
          .vscan = static_cast<std::uint16_t>(vscan),
          .flags = flags,
        };
      },
    };

    constexpr kde_output_device_v2_listener kDeviceListener {
      .geometry = [](void *data, kde_output_device_v2 *, std::int32_t, std::int32_t, const std::int32_t width_mm, const std::int32_t height_mm, std::int32_t, const char *, const char *, std::int32_t) {
        changed(data).physical_size = {static_cast<std::uint32_t>(std::max(width_mm, 0)), static_cast<std::uint32_t>(std::max(height_mm, 0))};
      },
      .current_mode = [](void *data, kde_output_device_v2 *, kde_output_device_mode_v2 *mode) {
        changed(data).current_mode = mode;
      },
      .mode = [](void *data, kde_output_device_v2 *, kde_output_device_mode_v2 *proxy) {
        auto &device = changed(data);
        auto &mode = device.modes.emplace_back(Mode {.device = &device, .proxy = ModePtr {proxy}});
        kde_output_device_mode_v2_add_listener(proxy, &kModeListener, &mode);
      },
      .done = [](void *data, kde_output_device_v2 *) {
        auto &device = *static_cast<Device *>(data);
        device.session->commit(device);
      },
      .scale = kIgnore,
      .edid = kIgnore,
      .enabled = [](void *data, kde_output_device_v2 *, const std::int32_t enabled) {
        changed(data).enabled = enabled != 0;
      },
      .uuid = kIgnore,
      .serial_number = kIgnore,
      .eisa_id = kIgnore,
      .capabilities = kIgnore,
      .overscan = kIgnore,
      .vrr_policy = kIgnore,
      .rgb_range = kIgnore,
      .name = [](void *data, kde_output_device_v2 *, const char *name) {
        auto &device = changed(data);
        device.name = name;
        // A second output with the name makes the name ambiguous for a capture at once, not at the end of the group.
        device.session->publish();
      },
      .high_dynamic_range = kIgnore,
      .sdr_brightness = kIgnore,
      .wide_color_gamut = kIgnore,
      .auto_rotate_policy = kIgnore,
      .icc_profile_path = kIgnore,
      .brightness_metadata = kIgnore,
      .brightness_overrides = kIgnore,
      .sdr_gamut_wideness = kIgnore,
      .color_profile_source = kIgnore,
      .brightness = kIgnore,
      .color_power_tradeoff = kIgnore,
      .dimming = kIgnore,
      .replication_source = kIgnore,
      .ddc_ci_allowed = kIgnore,
      .max_bits_per_color = kIgnore,
      .max_bits_per_color_range = kIgnore,
      .automatic_max_bits_per_color_limit = kIgnore,
      .edr_policy = kIgnore,
      .sharpness = kIgnore,
      .priority = kIgnore,
      .auto_brightness = kIgnore,
      .removed = [](void *data, kde_output_device_v2 *) {
        auto &device = *static_cast<Device *>(data);
        device.session->remove(device);
      },
      .hdr_icc_profile_path = kIgnore,
      .hdr_color_profile_source = kIgnore,
      .abm_level = kIgnore,
    };

    constexpr kde_output_device_registry_v2_listener kDeviceRegistryListener {
      .finished = kIgnore,
      .output = [](void *data, kde_output_device_registry_v2 *, kde_output_device_v2 *proxy) {
        auto &session = *static_cast<Session *>(data);
        auto &device = session.devices.emplace_back();
        device.session = &session;
        device.number = session.announced++;
        device.proxy.reset(proxy);
        kde_output_device_v2_add_listener(proxy, &kDeviceListener, &device);
      },
    };

    constexpr wl_registry_listener kRegistryListener {
      .global = [](void *data, wl_registry *registry, const std::uint32_t name, const char *interface_name, const std::uint32_t version) {
        auto &session = *static_cast<Session *>(data);
        const auto bind = [&](const wl_interface &interface, const std::uint32_t min_version, const std::uint32_t max_version, std::uint32_t &offered) -> void * {
          if (std::string_view {interface_name} != interface.name) {
            return nullptr;
          }
          offered = version;
          return version < min_version ? nullptr : wl_registry_bind(registry, name, &interface, std::min(version, max_version));
        };
        if (auto *const screencast = bind(zkde_screencast_unstable_v1_interface, kScreencastMinVersion, kScreencastMaxVersion, session.screencast_version)) {
          session.screencast.reset(static_cast<zkde_screencast_unstable_v1 *>(screencast));
        } else if (auto *const management = bind(kde_output_management_v2_interface, kManagementMinVersion, kManagementMaxVersion, session.management_version)) {
          session.management.reset(static_cast<kde_output_management_v2 *>(management));
        } else if (auto *const devices = bind(kde_output_device_registry_v2_interface, kDevicesMinVersion, kDevicesMaxVersion, session.devices_version)) {
          session.device_registry.reset(static_cast<kde_output_device_registry_v2 *>(devices));
          kde_output_device_registry_v2_add_listener(session.device_registry.get(), &kDeviceRegistryListener, &session);
        }
      },
      .global_remove = kIgnore,
    };

    constexpr zkde_screencast_stream_unstable_v1_listener kStreamListener {
      .closed = kIgnore,  // KWin keeps the output until the client closes the stream.
      .created = kIgnore,
      .failed = [](void *data, zkde_screencast_stream_unstable_v1 *, const char *error) {
        auto &stream = *static_cast<Stream *>(data);
        stream.error = *error != '\0' ? error : "KWin screencast failed";
        stream.session->publish();
      },
      .serial = kIgnore,
    };

    /**
     * @brief The Wayland connection to KWin. Only the worker thread uses it.
     */
    class KwinConnection {
    public:
      KwinConnection(PublishedOutputs &published, const CommandQueue &queue, const std::function<bool()> &is_session_active):
          published_ {published},
          queue_ {queue},
          is_session_active_ {is_session_active} {
      }

      void set_deadline(const KwinDeadline deadline) {
        deadline_ = deadline;
        timed_out_ = false;
      }

      /**
       * @brief Whether KWin did not do something before the deadline. It can still do it later.
       */
      bool timed_out() const {
        return timed_out_;
      }

      /**
       * @brief Close the connection. KWin then removes the outputs made with it.
       */
      void disconnect() {
        session_.reset();
        lost_ = false;
      }

      /**
       * @brief Clean up a lost connection, once no operation holds objects that belong to it.
       */
      void finish() {
        if (lost_) {
          disconnect();
        }
      }

      /**
       * @brief Wait for Wayland events or a new command, and handle the events.
       * @param timeout How long to wait, or a negative time for no limit.
       */
      void pump(std::chrono::milliseconds timeout) {
        short events = POLLIN;
        if (session_) {
          auto *const display = session_->display.get();
          if (wl_display_prepare_read(display) != 0) {
            // Events are waiting. The caller checks its condition before it waits for more.
            if (wl_display_dispatch_pending(display) < 0) {
              lost_ = true;
            }
            return;
          }
          if (wl_display_flush(display) < 0) {
            if (errno != EAGAIN) {
              wl_display_cancel_read(display);
              lost_ = true;
              return;
            }
            events |= POLLOUT;
          }
        }
        if (queue_.wake_fd() < 0 && (timeout < 0ms || timeout > 250ms)) {
          timeout = 250ms;  // No descriptor announces a command, so look for one regularly.
        }

        // poll() skips a negative descriptor and sets its revents to zero.
        pollfd fds[2] {
          {.fd = session_ ? wl_display_get_fd(session_->display.get()) : -1, .events = events, .revents = 0},
          {.fd = queue_.wake_fd(), .events = POLLIN, .revents = 0},
        };
        const bool ready = ::poll(fds, 2, static_cast<int>(timeout.count())) > 0;
        if (session_) {
          auto *const display = session_->display.get();
          if (ready && (fds[0].revents & POLLIN) != 0) {
            if (wl_display_read_events(display) < 0 || wl_display_dispatch_pending(display) < 0) {
              lost_ = true;
            }
          } else {
            wl_display_cancel_read(display);
            if (ready && (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
              lost_ = true;
            }
          }
        }
        if (ready && (fds[1].revents & POLLIN) != 0) {
          queue_.drain();
        }
      }

      /**
       * @brief Check KWin's protocols.
       * @return Their availability, and why outputs cannot be made now.
       */
      std::pair<KwinAvailability, UnavailableReason> probe() {
        // A session that is not there can come back, so it does not make the backend unavailable for good.
        auto reason = is_session_active_() ? connect() : UnavailableReason::SessionLocked;
        if (reason == UnavailableReason::None && !sync()) {
          reason = no_answer();
        }
        const char *const session_type = std::getenv("XDG_SESSION_TYPE");
        if (reason == UnavailableReason::SessionLocked && !session_ && session_type && std::string_view {session_type} == "x11") {
          return {{.status = BackendStatus::Unsupported, .detail = "the session uses X11, not Wayland"}, UnavailableReason::None};
        }
        if (reason != UnavailableReason::None) {
          return {{.status = BackendStatus::Success, .detail = {}}, reason};
        }
        return {check_protocols(), UnavailableReason::None};
      }

      OperationResult create_output(const std::string &name, const std::string &description, const std::uint32_t width, const std::uint32_t height) {
        if (const auto reason = connect(); reason != UnavailableReason::None) {
          return {.status = BackendStatus::TemporarilyUnavailable, .reason = reason, .detail = "no connection to KWin"};
        }
        if (const auto availability = check_protocols(); availability.status != BackendStatus::Success) {
          return {.status = availability.status, .reason = UnavailableReason::None, .detail = availability.detail};
        }
        if (session_->streams.contains(name) || std::ranges::find(session_->devices, name, &Device::name) != session_->devices.end()) {
          return {.status = BackendStatus::AlreadyExists, .reason = UnavailableReason::None, .detail = "an output named " + name + " already exists"};
        }

        // KWin puts "Virtual-" before the name.
        constexpr std::string_view prefix {"Virtual-"};
        const auto short_name = name.starts_with(prefix) ? name.substr(prefix.size()) : name;
        auto &stream = session_->streams[name];
        stream.session = session_.get();
        static constexpr wl_callback_listener fence_listener {
          .done = [](void *data, wl_callback *, std::uint32_t) {
            auto &pending = *static_cast<Stream *>(data);
            pending.first_number = pending.session->announced;
          },
        };
        stream.fence.reset(wl_display_sync(session_->display.get()));
        wl_callback_add_listener(stream.fence.get(), &fence_listener, &stream);
        stream.proxy.reset(zkde_screencast_unstable_v1_stream_virtual_output_with_description(session_->screencast.get(), short_name.c_str(), description.c_str(), static_cast<std::int32_t>(width), static_cast<std::int32_t>(height), wl_fixed_from_int(1), ZKDE_SCREENCAST_UNSTABLE_V1_POINTER_HIDDEN));
        zkde_screencast_stream_unstable_v1_add_listener(stream.proxy.get(), &kStreamListener, &stream);

        dispatch_until([&stream]() {
          return stream.error || stream.had_device;
        });
        if (lost_) {
          return failure("the connection to KWin closed");
        }
        if (session_->owned_device(name)) {
          return {.status = BackendStatus::Success, .reason = UnavailableReason::None, .detail = {}};
        }
        auto result = failure(stream.error.value_or("KWin did not make a unique output named " + name));
        close_output(name);
        return result;
      }

      OperationResult set_custom_modes(const std::string &name, const std::vector<KwinCustomMode> &custom_modes) {
        const auto *const device = owned_device(name);
        if (!device) {
          return failure("the KWin output " + name + " is gone");
        }
        auto *const management = session_->management.get();
        const ModeListPtr list {kde_output_management_v2_create_mode_list(management)};
        for (const auto &[mode, timings] : custom_modes) {
          if (timings) {
            kde_mode_list_v2_add_cvt(list.get(), timings->dot_clock_khz, timings->hdisplay, timings->hsync_start, timings->hsync_end, timings->htotal, timings->hskew, timings->vdisplay, timings->vsync_start, timings->vsync_end, timings->vtotal, timings->vscan, timings->flags);
          } else {
            kde_mode_list_v2_set_resolution(list.get(), mode.width, mode.height);
            kde_mode_list_v2_set_refresh_rate(list.get(), mode.refresh_rate_millihz);
            kde_mode_list_v2_set_reduced_blanking(list.get(), 0);
            kde_mode_list_v2_add_mode(list.get());
          }
        }
        auto result = apply(name, [&](kde_output_configuration_v2 *configuration) {
          kde_output_configuration_v2_set_custom_modes(configuration, device->proxy.get(), list.get());
        });
        if (result.ok() && custom_modes.empty()) {
          // commit() cannot tell this from a resize that hides the modes.
          session_->streams.at(name).device->committed.custom_modes.clear();
          session_->publish();
        }
        return result;
      }

      OperationResult set_mode(const std::string &name, const std::vector<KwinCustomMode> &custom_modes, const KwinModeTimings &target) {
        if (auto result = set_custom_modes(name, custom_modes); !result.ok()) {
          return result;
        }

        // KWin sends the new modes before it confirms the change.
        const auto *const device = owned_device(name);
        const auto mode = std::ranges::find_if(device->modes, [&target](const Mode &entry) {
          return entry.custom && entry.value.timings == target;
        });
        if (mode == device->modes.end()) {
          return failure("KWin did not add the requested custom mode");
        }
        return apply(name, [&](kde_output_configuration_v2 *configuration) {
          kde_output_configuration_v2_mode(configuration, device->proxy.get(), mode->proxy.get());
          // KWin restores the rotation and the mirroring of an earlier virtual output. A rotated picture has swapped
          // sides, and applications cannot find an output that mirrors another.
          kde_output_configuration_v2_transform(configuration, device->proxy.get(), WL_OUTPUT_TRANSFORM_NORMAL);
          kde_output_configuration_v2_set_replication_source(configuration, device->proxy.get(), "");
        });
      }

      void close_output(const std::string &name) {
        if (!session_ || session_->streams.erase(name) == 0) {
          return;
        }
        session_->publish();
        static_cast<void>(sync());
      }

    private:
      /**
       * @brief Handle events until a condition holds. The deadline also limits how long the destructor waits.
       * @return False if the time is up or the connection is lost.
       */
      template<class Condition>
      bool dispatch_until(const Condition &condition) {
        while (!lost_) {
          if (condition()) {
            return true;
          }
          const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline_ - Clock::now());
          if (remaining <= 0ms) {
            timed_out_ = true;
            return false;
          }
          pump(remaining);
        }
        return false;
      }

      /**
       * @brief Wait until KWin handled all requests so far.
       * @return False if it did not in time.
       */
      bool sync() {
        static constexpr wl_callback_listener listener {
          .done = [](void *data, wl_callback *, std::uint32_t) {
            *static_cast<bool *>(data) = true;
          },
        };
        bool done = false;
        const CallbackPtr callback {wl_display_sync(session_->display.get())};
        wl_callback_add_listener(callback.get(), &listener, &done);
        return dispatch_until([&done]() {
          return done;
        });
      }

      /**
       * @brief Why KWin did not answer: the connection broke, or KWin is slow.
       */
      UnavailableReason no_answer() const {
        return lost_ ? UnavailableReason::SessionLocked : UnavailableReason::BackendBusy;
      }

      /**
       * @brief Connect to KWin, unless there is a connection.
       * @return None on success, else why there is no connection.
       */
      UnavailableReason connect() {
        if (session_) {
          return UnavailableReason::None;
        }
        auto [display, unavailable] = open_display();
        if (!display) {
          return unavailable;
        }
        session_ = std::unique_ptr<Session> {new Session {.published = published_, .display = std::move(display)}};
        session_->registry.reset(wl_display_get_registry(session_->display.get()));
        wl_registry_add_listener(session_->registry.get(), &kRegistryListener, session_.get());
        // The first sync brings the globals, the second one the outputs with their state.
        if (sync() && sync()) {
          return UnavailableReason::None;
        }
        const auto reason = no_answer();
        disconnect();
        return reason;
      }

      KwinAvailability check_protocols() const {
        if (session_->screencast_version == 0 && (session_->management_version != 0 || session_->devices_version != 0)) {
          return {.status = BackendStatus::PermissionDenied, .detail = "KWin does not offer zkde_screencast_unstable_v1 to this process"};
        }

        struct Requirement {
          const wl_interface &interface;
          std::uint32_t offered;
          std::uint32_t required;
        };

        for (const auto &[interface, offered, required] : {
               Requirement {zkde_screencast_unstable_v1_interface, session_->screencast_version, kScreencastMinVersion},
               Requirement {kde_output_management_v2_interface, session_->management_version, kManagementMinVersion},
               Requirement {kde_output_device_registry_v2_interface, session_->devices_version, kDevicesMinVersion},
             }) {
          if (offered == 0) {
            return {.status = BackendStatus::Unsupported, .detail = std::string {"the compositor does not have "} + interface.name};
          }
          if (offered < required) {
            return {.status = BackendStatus::Incompatible, .detail = std::string {interface.name} + " has version " + std::to_string(offered) + ", but version " + std::to_string(required) + " is required"};
          }
        }
        return {.status = BackendStatus::Success, .detail = {}};
      }

      const Device *owned_device(const std::string_view name) const {
        return session_ && !lost_ ? session_->owned_device(name) : nullptr;
      }

      /**
       * @brief Apply an output configuration, and wait until the output's new state is published.
       * @param name The output that changes.
       * @param fill Adds the changes to the configuration.
       */
      template<class Fill>
      OperationResult apply(const std::string_view name, const Fill &fill) {
        struct Reply {
          std::optional<bool> applied {};
          std::string reason {};
        };

        static constexpr kde_output_configuration_v2_listener listener {
          .applied = [](void *data, kde_output_configuration_v2 *) {
            static_cast<Reply *>(data)->applied = true;
          },
          .failed = [](void *data, kde_output_configuration_v2 *) {
            static_cast<Reply *>(data)->applied = false;
          },
          .failure_reason = [](void *data, kde_output_configuration_v2 *, const char *reason) {
            static_cast<Reply *>(data)->reason = reason;
          },
        };
        Reply reply;
        const ConfigurationPtr configuration {kde_output_management_v2_create_configuration(session_->management.get())};
        kde_output_configuration_v2_add_listener(configuration.get(), &listener, &reply);
        fill(configuration.get());
        kde_output_configuration_v2_apply(configuration.get());
        dispatch_until([&reply]() {
          return reply.applied.has_value();
        });
        if (!reply.applied) {
          return failure(lost_ ? "the connection to KWin closed" : "KWin did not answer an output change in time");
        }
        if (!*reply.applied) {
          return failure(reply.reason.empty() ? "KWin rejected an output change" : reply.reason);
        }
        // KWin sends the changed values before its reply, but ends the group later, from a timer.
        if (!dispatch_until([&]() {
              const auto *const device = owned_device(name);
              return !device || !device->changing;
            })) {
          return failure(lost_ ? "the connection to KWin closed" : "KWin did not report the output's new state in time");
        }
        if (!owned_device(name)) {
          return failure("the KWin output " + std::string {name} + " disappeared");
        }
        return {.status = BackendStatus::Success, .reason = UnavailableReason::None, .detail = {}};
      }

      PublishedOutputs &published_;
      const CommandQueue &queue_;
      const std::function<bool()> &is_session_active_;
      KwinDeadline deadline_ {};
      bool timed_out_ {false};
      std::unique_ptr<Session> session_;
      bool lost_ {false};  ///< The connection broke. finish() closes the session.
    };

    /**
     * @brief Runs each operation on a worker thread, which also follows KWin's events between operations.
     */
    class KwinWaylandOutputSystem final: public KwinOutputSystem {
    public:
      explicit KwinWaylandOutputSystem(std::function<bool()> is_session_active):
          is_session_active_ {std::move(is_session_active)} {
      }

      ~KwinWaylandOutputSystem() override {
        queue_.stop();
        worker_.join();
      }

      KwinWaylandOutputSystem(const KwinWaylandOutputSystem &) = delete;
      KwinWaylandOutputSystem &operator=(const KwinWaylandOutputSystem &) = delete;

      KwinAvailability availability(const KwinDeadline deadline) const override {
        return run<KwinAvailability>(deadline, Expiry::KeepConnection, {.status = BackendStatus::Success, .detail = {}}, [](KwinConnection &connection) {
          return connection.probe().first;
        });
      }

      UnavailableReason unavailable_reason(const KwinDeadline deadline) const override {
        return run<UnavailableReason>(deadline, Expiry::KeepConnection, UnavailableReason::BackendBusy, [](KwinConnection &connection) {
          return connection.probe().second;
        });
      }

      OperationResult create_output(const std::string_view name, const std::string_view description, const std::uint32_t width, const std::uint32_t height, const KwinDeadline deadline) override {
        return change(deadline, [name = std::string {name}, description = std::string {description}, width, height](KwinConnection &connection) {
          return connection.create_output(name, description, width, height);
        });
      }

      OperationResult set_mode(const std::string_view name, const std::vector<KwinCustomMode> &custom_modes, const KwinModeTimings &target_timings, const KwinDeadline deadline) override {
        return change(deadline, [name = std::string {name}, custom_modes, target_timings](KwinConnection &connection) {
          return connection.set_mode(name, custom_modes, target_timings);
        });
      }

      OperationResult set_custom_modes(const std::string_view name, const std::vector<KwinCustomMode> &custom_modes, const KwinDeadline deadline) override {
        return change(deadline, [name = std::string {name}, custom_modes](KwinConnection &connection) {
          return connection.set_custom_modes(name, custom_modes);
        });
      }

      std::optional<KwinOutputState> output(const std::string_view name) const override {
        return published_.get(name);
      }

      void close_output(const std::string_view name, const KwinDeadline deadline) override {
        static_cast<void>(run<bool>(deadline, Expiry::StillRun, false, [name = std::string {name}](KwinConnection &connection) {
          connection.close_output(name);
          return true;
        }));
      }

    private:
      /**
       * @brief What to do with the connection if an operation is late.
       */
      enum class Expiry {
        KeepConnection,  ///< A late query changes nothing, and must not remove an output in use.
        Disconnect,  ///< The caller already reported a failure. KWin removes the output with the connection.
        StillRun,  ///< Like Disconnect, but also run the operation if it is late before it starts.
      };

      template<class Function>
      OperationResult change(const KwinDeadline deadline, Function function) {
        return run<OperationResult>(deadline, Expiry::Disconnect, failure("KWin did not finish in time"), std::move(function));
      }

      template<class Result, class Function>
      Result run(const KwinDeadline deadline, const Expiry expiry, Result late, Function function) const {
        static_assert(std::atomic<bool>::is_always_lock_free);

        struct Operation {
          std::promise<Result> result;
          std::atomic<bool> settled {false};  ///< Set by the side that comes first: the worker's result or the caller's timeout.
        };

        const auto operation = std::make_shared<Operation>();
        auto future = operation->result.get_future();
        queue_.push([deadline, expiry, operation, function = std::move(function)](KwinConnection &connection) {
          connection.set_deadline(deadline);
          std::optional<Result> result;
          if (!operation->settled || expiry == Expiry::StillRun) {
            result = function(connection);
            connection.finish();
          }
          const bool abandoned = operation->settled.exchange(true);
          // An operation that did not start changed nothing.
          if (expiry != Expiry::KeepConnection && result && (abandoned || connection.timed_out())) {
            connection.disconnect();
          }
          if (!abandoned) {
            operation->result.set_value(std::move(*result));
          }
        });
        if (future.wait_until(deadline) != std::future_status::ready && !operation->settled.exchange(true)) {
          return late;
        }
        return future.get();
      }

      void work() {
        KwinConnection connection {published_, queue_, is_session_active_};
        while (!queue_.stopped()) {
          const auto commands = queue_.take();
          for (const auto &command : commands) {
            command(connection);
          }
          // An operation can consume the wake-up for a command that came meanwhile, so look again before waiting.
          if (commands.empty()) {
            connection.pump(-1ms);
            connection.finish();
          }
        }
      }

      const std::function<bool()> is_session_active_;
      mutable CommandQueue queue_;
      PublishedOutputs published_;
      std::thread worker_ {&KwinWaylandOutputSystem::work, this};
    };

    /**
     * @brief Ask logind if the user's graphical session is on the screen.
     */
    bool is_graphical_session_active() {
      char *session = nullptr;
      if (sd_uid_get_display(getuid(), &session) < 0) {
        return true;  // logind does not know the session, so let KWin decide.
      }
      const bool active = sd_session_is_active(session) != 0;
      std::free(session);
      return active;
    }
  }  // namespace

  std::shared_ptr<KwinOutputSystem> make_kwin_output_system(std::function<bool()> is_session_active) {
    return std::make_shared<KwinWaylandOutputSystem>(is_session_active ? std::move(is_session_active) : is_graphical_session_active);
  }
}  // namespace virtual_display::driver

#endif
