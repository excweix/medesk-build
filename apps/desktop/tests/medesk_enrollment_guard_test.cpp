#include "config_center.h"

#include <cassert>
#include <chrono>
#include <filesystem>
#include <string>

int main() {
  using crossdesk::ConfigCenter;
  const auto path = std::filesystem::temp_directory_path() /
      ("medesk-enrollment-guard-" + std::to_string(
          std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directory(path);
  {
    ConfigCenter host((path / "host.ini").string());
    ConfigCenter frontend((path / "frontend.ini").string());
    assert(!host.IsTrustedDevicesOnly());
    assert(host.SetMedeskEnrollmentGuard(true) != 0);
    assert(host.SetTrustedDevicesOnly(true) == 0);
    assert(host.SetMedeskEnrollmentGuard(true) == 0);
    assert(host.SetTrustedDevicesOnly(false) != 0);
    assert(host.ApplySharedHostConfig(frontend.ExportSharedHostConfig(), true) != 0);
    assert(host.MedeskEnrollmentGuard() && host.IsTrustedDevicesOnly());
    assert(frontend.ApplySharedHostConfig(host.ExportSharedHostConfig()) == 0);
    assert(frontend.MedeskEnrollmentGuard() && frontend.IsTrustedDevicesOnly());

    ConfigCenter restarted((path / "host.ini").string());
    assert(restarted.MedeskEnrollmentGuard() && restarted.IsTrustedDevicesOnly());
    // The real caller may release this only after a committed public-password rotation.
    assert(restarted.SetMedeskEnrollmentGuard(false) == 0);
    assert(restarted.SetTrustedDevicesOnly(false) == 0);
    assert(!restarted.IsTrustedDevicesOnly());
  }
  std::filesystem::remove_all(path);
}
