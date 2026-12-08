/**
 * @file src/driver/macos_display_system.mm
 * @brief The MacDisplaySystem that uses CoreGraphics' private CGVirtualDisplay API.
 *
 * There is no public API for creating a display; the other macOS virtual display tools use this one too. The
 * classes are looked up at runtime, so a macOS without them reports is_available() == false. Built with ARC.
 */
#include "virtual_display/driver/macos_display_system.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <IOKit/pwr_mgt/IOPMLib.h>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#if !__has_feature(objc_arc)
  #error "macos_display_system.mm must be built with -fobjc-arc"
#endif

// ---- Private CoreGraphics API -------------------------------------------------------------------

@interface CGVirtualDisplayDescriptor: NSObject
@property (retain, nonatomic) NSString *name;
@property (nonatomic) unsigned int maxPixelsWide;
@property (nonatomic) unsigned int maxPixelsHigh;
@property (nonatomic) CGSize sizeInMillimeters;
@property (nonatomic) unsigned int serialNum;
@property (nonatomic) unsigned int productID;
@property (nonatomic) unsigned int vendorID;
@property (retain, nonatomic) dispatch_queue_t queue;
@end

@interface CGVirtualDisplayMode: NSObject
- (instancetype)initWithWidth:(NSUInteger)width height:(NSUInteger)height refreshRate:(double)refreshRate;
@end

@interface CGVirtualDisplaySettings: NSObject
@property (nonatomic) unsigned int hiDPI;
@property (retain, nonatomic) NSArray<CGVirtualDisplayMode *> *modes;
@end

@interface CGVirtualDisplay: NSObject
@property (readonly, nonatomic) CGDirectDisplayID displayID;
- (instancetype)initWithDescriptor:(CGVirtualDisplayDescriptor *)descriptor;
- (BOOL)applySettings:(CGVirtualDisplaySettings *)settings;
@end

// --------------------------------------------------------------------------------------------------

namespace virtual_display::driver {
  namespace {
    using namespace std::chrono_literals;

    constexpr auto kOnlineTimeout = 5s;  ///< How long a new display may take to come online.
    constexpr auto kOfflineTimeout = 10s;  ///< How long a removed display may take to go offline.
    constexpr auto kModeTimeout = 2s;  ///< How long to wait for a new display's modes to be listed.
    constexpr auto kPollInterval = 50ms;  ///< Interval between display state checks.

    /**
     * @brief CGVirtualDisplay's callback queue. It finishes a removal there, so nothing may block on it.
     */
    dispatch_queue_t callback_queue() {
      static dispatch_queue_t queue = dispatch_queue_create("libvirtualdisplay.macos", DISPATCH_QUEUE_SERIAL);
      return queue;
    }

    /**
     * @brief Check whether a display is in the online list. CGDisplayIsOnline keeps answering true for a removed display.
     */
    bool is_online(const CGDirectDisplayID display_id) {
      std::array<CGDirectDisplayID, 32> ids {};
      std::uint32_t count = 0;
      if (CGGetOnlineDisplayList(static_cast<std::uint32_t>(ids.size()), ids.data(), &count) != kCGErrorSuccess) {
        return false;
      }
      return std::find(ids.begin(), ids.begin() + count, display_id) != ids.begin() + count;
    }

    bool wait_offline(const CGDirectDisplayID display_id) {
      const auto deadline = std::chrono::steady_clock::now() + kOfflineTimeout;
      while (is_online(display_id) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(kPollInterval);
      }
      return !is_online(display_id);
    }

    /**
     * @brief Select a display's mode at exactly the requested size, retrying while its modes aren't listed yet.
     *
     * Right after a display with the same serial was removed, a new one can come online before its modes are listed.
     */
    bool select_mode(const CGDirectDisplayID display_id, const MacDisplayParams &params, std::string &detail) {
      const double refresh_rate = params.refresh_rate_millihz / 1000.0;
      CGError error = kCGErrorFailure;
      CFIndex mode_count = 0;
      bool found = false;
      const auto deadline = std::chrono::steady_clock::now() + kModeTimeout;
      do {
        NSDictionary *options = @{(__bridge NSString *) kCGDisplayShowDuplicateLowResolutionModes: @YES};
        const CFArrayRef modes = CGDisplayCopyAllDisplayModes(display_id, (__bridge CFDictionaryRef) options);
        mode_count = modes ? CFArrayGetCount(modes) : 0;
        CGDisplayModeRef chosen = nullptr;
        for (CFIndex i = 0; i < mode_count; ++i) {
          const auto candidate = (CGDisplayModeRef) CFArrayGetValueAtIndex(modes, i);
          const bool same_size = CGDisplayModeGetPixelWidth(candidate) == params.width && CGDisplayModeGetPixelHeight(candidate) == params.height && CGDisplayModeGetWidth(candidate) == params.width;
          if (same_size && (!chosen || std::fabs(CGDisplayModeGetRefreshRate(candidate) - refresh_rate) < std::fabs(CGDisplayModeGetRefreshRate(chosen) - refresh_rate))) {
            chosen = candidate;
          }
        }
        found = chosen != nullptr;
        if (chosen) {
          CGDisplayConfigRef config = nullptr;
          error = CGBeginDisplayConfiguration(&config);
          if (error == kCGErrorSuccess) {
            error = CGConfigureDisplayWithDisplayMode(config, display_id, chosen, nullptr);
            if (error == kCGErrorSuccess) {
              error = CGCompleteDisplayConfiguration(config, kCGConfigureForAppOnly);
            } else {
              CGCancelDisplayConfiguration(config);
            }
          }
        }
        if (modes) {
          CFRelease(modes);
        }
        if (error == kCGErrorSuccess) {
          return true;
        }
        std::this_thread::sleep_for(kPollInterval);
      } while (std::chrono::steady_clock::now() < deadline);

      detail = std::to_string(mode_count) + " modes listed, " + (found ? "selecting " : "none at ") +
               std::to_string(params.width) + "x" + std::to_string(params.height) + " failed (CGError " +
               std::to_string(error) + ")";
      return false;
    }

    class CoreGraphicsDisplaySystem final: public MacDisplaySystem {
    public:
      CoreGraphicsDisplaySystem() = default;

      ~CoreGraphicsDisplaySystem() override {
        std::vector<std::uint32_t> display_ids;
        {
          std::lock_guard lock {mutex_};
          for (const auto &[display_id, display] : displays_) {
            display_ids.push_back(display_id);
          }
        }
        for (const auto display_id : display_ids) {
          remove_display(display_id);
        }
      }

      CoreGraphicsDisplaySystem(const CoreGraphicsDisplaySystem &) = delete;
      CoreGraphicsDisplaySystem &operator=(const CoreGraphicsDisplaySystem &) = delete;

      bool is_available() const override {
        return NSClassFromString(@"CGVirtualDisplay") && NSClassFromString(@"CGVirtualDisplayDescriptor") &&
               NSClassFromString(@"CGVirtualDisplaySettings") && NSClassFromString(@"CGVirtualDisplayMode");
      }

      bool is_session_locked() const override {
        const CFDictionaryRef session = CGSessionCopyCurrentDictionary();
        if (!session) {
          return true;  // No GUI session, e.g. at the login window.
        }
        const auto locked = (CFBooleanRef) CFDictionaryGetValue(session, CFSTR("CGSSessionScreenIsLocked"));
        const bool result = locked && CFBooleanGetValue(locked);
        CFRelease(session);
        return result;
      }

      bool are_displays_asleep() const override {
        return CGDisplayIsAsleep(CGMainDisplayID());
      }

      std::optional<std::uint32_t> create_display(const MacDisplayParams &params, std::string &detail) override {
        @autoreleasepool {
          if (!is_available()) {
            detail = "CGVirtualDisplay isn't available on this version of macOS";
            return std::nullopt;
          }

          CGVirtualDisplayDescriptor *descriptor = [[NSClassFromString(@"CGVirtualDisplayDescriptor") alloc] init];
          descriptor.name = [NSString stringWithUTF8String:params.display_name.c_str()];
          descriptor.maxPixelsWide = params.width;
          descriptor.maxPixelsHigh = params.height;
          // Claim a 96 ppi panel: macOS marks the "default" mode from the physical size, and games and Wine reset to
          // that default on fullscreen changes. At 96 ppi the default is the native mode; denser panels default to a
          // smaller mode (2560x1440 at 163 ppi defaulted to 1280x720). At 3840x2160 macOS marks 1920x1080 as the
          // default at any density.
          constexpr double mm_per_pixel = 25.4 / 96.0;
          descriptor.sizeInMillimeters = params.physical_width_mm != 0 ? CGSizeMake(params.physical_width_mm, params.physical_height_mm) : CGSizeMake(params.width * mm_per_pixel, params.height * mm_per_pixel);
          descriptor.vendorID = params.vendor_id;
          descriptor.productID = params.product_id;
          descriptor.serialNum = params.serial_number;
          descriptor.queue = callback_queue();

          CGVirtualDisplay *display = [[NSClassFromString(@"CGVirtualDisplay") alloc] initWithDescriptor:descriptor];
          if (!display || display.displayID == kCGNullDirectDisplay) {
            detail = "WindowServer refused to create the display";
            return std::nullopt;
          }
          const CGDirectDisplayID display_id = display.displayID;

          const auto fail = [&display, &detail, display_id](const std::string &reason) -> std::optional<std::uint32_t> {
            detail = "display " + std::to_string(display_id) + ": " + reason;
            display = nil;
            wait_offline(display_id);
            return std::nullopt;
          };

          // One mode at exactly the requested size. macOS adds its own standard modes up to the maximum.
          CGVirtualDisplaySettings *settings = [[NSClassFromString(@"CGVirtualDisplaySettings") alloc] init];
          settings.hiDPI = 0;
          settings.modes = @[[[NSClassFromString(@"CGVirtualDisplayMode") alloc] initWithWidth:params.width height:params.height refreshRate:params.refresh_rate_millihz / 1000.0]];
          if (![display applySettings:settings]) {
            return fail("failed to apply the mode");
          }

          const auto deadline = std::chrono::steady_clock::now() + kOnlineTimeout;
          while (!is_online(display_id)) {
            if (std::chrono::steady_clock::now() >= deadline) {
              return fail("it didn't come online in time");
            }
            std::this_thread::sleep_for(kPollInterval);
          }

          // A new display can land in a mirror set with an existing one; break that.
          if (CGDisplayIsInMirrorSet(display_id)) {
            CGDisplayConfigRef config = nullptr;
            if (CGBeginDisplayConfiguration(&config) == kCGErrorSuccess) {
              CGConfigureDisplayMirrorOfDisplay(config, display_id, kCGNullDirectDisplay);
              CGCompleteDisplayConfiguration(config, kCGConfigureForAppOnly);
            }
          }

          if (std::string mode_detail; !select_mode(display_id, params, mode_detail)) {
            return fail(mode_detail);
          }

          std::lock_guard lock {mutex_};
          displays_[display_id] = display;
          return display_id;
        }
      }

      bool is_display_online(const std::uint32_t os_display_id) const override {
        return is_online(os_display_id);
      }

      std::optional<MacDisplayInfo> display_info(const std::uint32_t os_display_id) const override {
        const CGDisplayModeRef mode = CGDisplayCopyDisplayMode(os_display_id);
        if (!mode) {
          return std::nullopt;
        }
        const double refresh_rate = CGDisplayModeGetRefreshRate(mode);
        const auto [width_mm, height_mm] = CGDisplayScreenSize(os_display_id);
        MacDisplayInfo info {
          .width = static_cast<std::uint32_t>(CGDisplayModeGetPixelWidth(mode)),
          .height = static_cast<std::uint32_t>(CGDisplayModeGetPixelHeight(mode)),
          .refresh_rate_millihz = refresh_rate > 0 ? static_cast<std::uint32_t>(std::lround(refresh_rate * 1000.0)) : 0,
          .physical_width_mm = width_mm > 0 ? static_cast<std::uint32_t>(std::lround(width_mm)) : 0,
          .physical_height_mm = height_mm > 0 ? static_cast<std::uint32_t>(std::lround(height_mm)) : 0,
        };
        CGDisplayModeRelease(mode);
        return info;
      }

      bool remove_display(const std::uint32_t os_display_id) override {
        {
          std::lock_guard lock {mutex_};
          // Erasing releases the object, which removes the display.
          if (displays_.erase(os_display_id) == 0) {
            return true;
          }
        }
        return wait_offline(os_display_id);
      }

      std::optional<std::uint32_t> prevent_display_sleep() override {
        IOPMAssertionID assertion_id = kIOPMNullAssertionID;
        if (IOPMAssertionCreateWithName(kIOPMAssertPreventUserIdleDisplaySleep, kIOPMAssertionLevelOn, CFSTR("libvirtualdisplay virtual display"), &assertion_id) != kIOReturnSuccess) {
          return std::nullopt;
        }
        return assertion_id;
      }

      void allow_display_sleep(const std::uint32_t assertion_id) override {
        IOPMAssertionRelease(assertion_id);
      }

      bool wake_displays() override {
        // Declaring user activity wakes the displays the way a key press would.
        IOPMAssertionID assertion_id = kIOPMNullAssertionID;
        if (IOPMAssertionDeclareUserActivity(CFSTR("libvirtualdisplay wake"), kIOPMUserActiveLocal, &assertion_id) != kIOReturnSuccess) {
          return false;
        }
        IOPMAssertionRelease(assertion_id);
        return true;
      }

    private:
      std::mutex mutex_;
      std::unordered_map<std::uint32_t, CGVirtualDisplay *> displays_;  ///< Each display exists while its object is held here.
    };
  }  // namespace

  std::shared_ptr<MacDisplaySystem> make_macos_display_system() {
    return std::make_shared<CoreGraphicsDisplaySystem>();
  }
}  // namespace virtual_display::driver
