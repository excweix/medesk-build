#include "runtime/trusted_devices.h"

#include <cassert>
#include <chrono>
#include <filesystem>
#include <stdexcept>

namespace {
struct Scratch {
  std::filesystem::path root = std::filesystem::temp_directory_path() /
      ("medesk-enrollment-" + crossdesk::TrustedDevices::Nonce());
  ~Scratch() {
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
  }
};
template <class Callable>
bool Rejected(Callable&& action) {
  try { action(); } catch (const std::runtime_error&) { return true; }
  return false;
}
} // namespace

int main() {
  using crossdesk::TrustedDevices;
  using nlohmann::json;
  Scratch dirs;
  const auto host_dir = dirs.root / "host";
  const auto controller_dir = dirs.root / "controller";
  const auto outsider_dir = dirs.root / "outsider";
  TrustedDevices host(host_dir / "trust", host_dir / "cache");
  TrustedDevices controller(controller_dir / "trust", controller_dir / "cache");
  TrustedDevices outsider(outsider_dir / "trust", outsider_dir / "cache");

  const std::string password = "M7vP2q";
  const auto request = controller.CreateEnrollmentRequest("012345678", "控制电脑");
  const auto parsed = TrustedDevices::ParseEnrollmentRequest(request);
  assert(parsed && parsed->device.public_key == controller.PublicKey());
  assert(parsed->device.device_id == "012345678");
  assert(TrustedDevices::ParsePairingInfo(controller.PairingInfo("012345678", "控制电脑")));
  assert(!TrustedDevices::ParsePairingInfo(request));
  assert(!TrustedDevices::ParseEnrollmentRequest(std::string(8193, 'x')));
  assert(!TrustedDevices::ParseEnrollmentRequest("[]"));
  auto altered_request = json::parse(request);
  altered_request["body"]["device_id"] = "223456789";
  assert(!TrustedDevices::ParseEnrollmentRequest(altered_request.dump()));
  const auto issue = [&] {
    return host.CreateEnrollmentGrant(request, "987654321", "受控电脑",
        "signal.example.test", 443, password);
  };
  assert(Rejected(issue));                       // The request alone grants nothing.
  host.Add(parsed->device);
  const auto grant = issue();
  assert(grant != issue());                      // Fresh session key and GCM nonce.
  assert(grant.find(password) == std::string::npos);
  const auto opened = controller.OpenEnrollmentGrant(grant);
  assert(opened && opened->host.device_id == "987654321" &&
         opened->host.public_key == host.PublicKey() && opened->password == password &&
         opened->server_host == "signal.example.test" && opened->server_port == 443);

  // Previously enrolled identity can reopen the grant after app restart.
  TrustedDevices controller_reopened(controller_dir / "trust", controller_dir / "cache");
  assert(controller_reopened.OpenEnrollmentGrant(grant));
  assert(!outsider.OpenEnrollmentGrant(grant));
  assert(!host.OpenEnrollmentGrant(grant));
  assert(!controller.OpenEnrollmentGrant(request));
  assert(!controller.OpenEnrollmentGrant(std::string(8193, 'x')));

  const auto now = std::chrono::system_clock::now();
  assert(!controller.OpenEnrollmentGrant(grant, now + std::chrono::minutes(16)));
  assert(!controller.OpenEnrollmentGrant(grant, now - std::chrono::minutes(2)));

  auto altered = json::parse(grant);
  altered["envelope"]["body"]["server_port"] = 8443;
  assert(!controller.OpenEnrollmentGrant(altered.dump()));   // Host signature mismatch.
  altered["signature"] = host.Sign(altered.at("envelope").dump());
  assert(!controller.OpenEnrollmentGrant(altered.dump()));   // GCM authenticated context.
  altered = json::parse(grant);
  auto& ciphertext = altered["envelope"]["ciphertext"].get_ref<std::string&>();
  ciphertext[0] = ciphertext[0] == '0' ? '1' : '0';
  altered["signature"] = host.Sign(altered.at("envelope").dump());
  assert(!controller.OpenEnrollmentGrant(altered.dump()));   // GCM tag mismatch.

  host.Remove(parsed->device.public_key);
  assert(Rejected(issue));                       // No new grant after revocation.
}
