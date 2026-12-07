#include "virtual_display_provisioner.h"
#include "virtualdrivers_display.h"

#include "../screen_capturer/display_resolution_win.h"
#include "rd_log.h"

namespace crossdesk {
bool VirtualDisplayProvisioner::Acquire(VirtualDisplayMode mode, std::string* error) {
  if (Cancelled()) {
    if (error) *error = "cancelled";
    return false;
  }
  const auto device = FindVirtualDriversDisplayDeviceName();
  if (device.empty()) {
    active_.store(false, std::memory_order_relaxed);
    if (error) *error = "virtualdrivers_monitor_not_active";
    return false;
  }
  if (!active_.exchange(true, std::memory_order_relaxed) && !Cancelled()) {
    // Set a usable baseline only when starting to use this virtual monitor.
    // Do not override a controller's later choice on periodic probes.
    const auto requested = ValidDisplayResolution({mode.width, mode.height})
        ? mode : kDefaultVirtualDisplayMode;
    if (!ApplyWindowsResolutionMode(device.c_str(), {requested.width, requested.height}) &&
        requested != kDefaultVirtualDisplayMode) {
      ApplyWindowsResolutionMode(device.c_str(),
          {kDefaultVirtualDisplayMode.width, kDefaultVirtualDisplayMode.height});
    }
  }
  if (error) error->clear();
  return true;
}

void VirtualDisplayProvisioner::Release() {
  // The separately installed driver and monitor are not owned by this process.
  active_.store(false, std::memory_order_relaxed);
}
}  // namespace crossdesk
