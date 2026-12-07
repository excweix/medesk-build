#include "features/input/deskflow_profile.h"

#undef NDEBUG
#include <cassert>

int main() {
  using namespace crossdesk::deskflow_share;
  assert(PrivateV4("10.0.0.1") == 0x0a000001);
  assert(PrivateV4("172.16.2.1"));
  assert(PrivateV4("172.31.255.1"));
  assert(PrivateV4("192.168.10.6"));
  for (const auto* bad : {"172.15.2.1", "172.32.2.1", "127.0.0.1", "192.168.0.256",
                          "192.168.00.1", "192.168.0.1:52890", "192.168.0.1\n",
                          "192.168.0", "192.168..1", "192.168.0.", "localhost", "::1", ""})
    assert(!PrivateV4(bad));
  assert(Pin(std::string(64, 'A')) == std::string(64, 'a'));
  assert(Pin(std::string(64, 'z')).empty());
  assert(Pin(std::string(63, 'a')).empty());
  assert(Pin(std::string(64, 'a') + "=malicious").empty());
  for (int i = 0; i < 4; ++i) {
    const char* side[] = {"left", "right", "up", "down"};
    const auto layout = Layout(i);
    assert(layout.find(std::string(side[i]) + " = medesk-secondary") != std::string::npos);
    assert(layout.find(std::string(side[i^1]) + " = medesk-primary") != std::string::npos);
    assert(layout.find("clipboardSharing = false") != std::string::npos);
  }
  assert(Layout(-1) == Layout(1));
  const auto settings = Settings(true, "192.168.10.6", "192.168.10.5");
  for (const auto* required : {"processMode=1", "computerName=medesk-secondary", "tlsEnabled=true",
                              "checkPeerFingerprints=true", "interface=192.168.10.6",
                              "remoteHost=192.168.10.5:52890"})
    assert(settings.find(required) != std::string::npos);
  assert(Settings(false, "192.168.10.5", "192.168.10.6").find("computerName=medesk-primary") != std::string::npos);
  bool threw = false;
  try { Settings(false, "0.0.0.0", "192.168.10.5"); }
  catch (const std::invalid_argument&) { threw = true; }
  assert(threw);
}
