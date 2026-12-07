#include "runtime/trusted_devices.h"

#undef NDEBUG
#include <cassert>
#include <filesystem>

int main() {
  using crossdesk::TrustedDevices;
  using nlohmann::json;
  struct Clean { std::filesystem::path path; ~Clean() {
    std::error_code e; std::filesystem::remove_all(path, e);
  }} temp{std::filesystem::temp_directory_path() / ("medesk-unified-" + TrustedDevices::Nonce())};
  TrustedDevices host(temp.path / "host" / "trust", temp.path / "host" / "state");
  TrustedDevices controller(temp.path / "ctrl" / "trust", temp.path / "ctrl" / "state");
  TrustedDevices stranger(temp.path / "other" / "trust", temp.path / "other" / "state");
  const TrustedDevices::LocalEndpoint client_ip{"192.168.0.10", std::string(32, 'b'),
      std::string(64, 'c'), std::string(64, 'd'), 52889};
  const TrustedDevices::LocalEndpoint host_ip{"192.168.0.11", std::string(32, 'e'),
      std::string(64, 'f'), std::string(64, '1'), 52889};
  const auto request = controller.CreateUnifiedRequest("", "Controller", client_ip);
  const auto parsed = TrustedDevices::ParseEnrollmentRequest(request);
  assert(parsed && parsed->endpoint == client_ip && parsed->device.device_id.empty());
  auto changed = json::parse(request);
  changed["body"]["endpoint"]["deskflow_pin"] = std::string(64, '9');
  assert(!TrustedDevices::ParseEnrollmentRequest(changed.dump()));
  auto allowed = parsed->device;
  allowed.desktop_in = allowed.desktop_out = false;
  allowed.endpoint = client_ip;
  const auto issue = [&](bool desktop, bool share) {
    return host.CreateUnifiedGrant(request, "", "Host", "", 0, "", host_ip, desktop, share);
  };
  const auto reject = [&](bool desktop, bool share) {
    try { issue(desktop, share); } catch (const std::runtime_error&) { return true; }
    return false;
  };
  assert(reject(false, true));
  allowed.share_in = true;
  host.Add(allowed);
  assert(host.Contains(allowed.public_key) && !host.AllowsDesktop(allowed.public_key));
  assert(reject(true, false));
  const auto share_code = issue(false, true);
  const auto share = controller.OpenEnrollmentGrant(share_code);
  assert(share && share->share && !share->desktop && share->password.empty() &&
         share->host.share_out && !share->host.lan_desktop_out && share->host.endpoint == host_ip);
  assert(!stranger.OpenEnrollmentGrant(share_code));
  changed = json::parse(share_code);
  changed["envelope"]["body"]["desktop"] = true;
  assert(!controller.OpenEnrollmentGrant(changed.dump()));

  allowed.desktop_in = allowed.lan_desktop_in = true;
  host.Add(allowed);
  auto both = controller.OpenEnrollmentGrant(issue(true, true));
  assert(both && both->desktop && both->share && both->host.lan_desktop_out && both->password.empty());
  allowed.share_in = false;
  host.Add(allowed);
  assert(reject(true, true));
  auto desktop = controller.OpenEnrollmentGrant(issue(true, false));
  assert(desktop && desktop->host.lan_desktop_out && !desktop->host.share_out);
  assert(host.AllowsDesktop(allowed.public_key));
  TrustedDevices reopened(temp.path / "host" / "trust", temp.path / "host" / "state");
  assert(reopened.Find(allowed.public_key) == allowed);

  const auto challenge = TrustedDevices::Nonce();
  const auto lan_nonce = TrustedDevices::LanProofNonce(challenge, host_ip.lan_id);
  const auto proof = controller.Prove(lan_nonce, "", "Controller", true);
  assert(TrustedDevices::Verify(proof, lan_nonce, true));
  assert(!TrustedDevices::Verify(proof, lan_nonce));
  assert(!TrustedDevices::Verify(controller.Prove(lan_nonce, "", "Controller"), lan_nonce, true));
  assert(!TrustedDevices::Verify(proof, TrustedDevices::LanProofNonce(challenge, client_ip.lan_id), true));
  assert(!TrustedDevices::Verify(proof, TrustedDevices::LanProofNonce(TrustedDevices::Nonce(), host_ip.lan_id), true));
  reopened.Remove(allowed.public_key);
  assert(!reopened.AllowsDesktop(allowed.public_key) && !reopened.Find(allowed.public_key));
}
