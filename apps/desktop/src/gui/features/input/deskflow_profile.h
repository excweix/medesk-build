#pragma once

#include <charconv>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace crossdesk::deskflow_share {

inline constexpr unsigned kPort = 52890;

inline std::optional<uint32_t> PrivateV4(std::string_view text) {
  uint32_t ip = 0;
  for (unsigned i = 0; i < 4; ++i) {
    const auto dot = text.find('.');
    if ((i == 3) != (dot == std::string_view::npos)) return {};
    const auto part = text.substr(0, dot);
    if (part.empty()) return {};
    unsigned octet = 0;
    const auto [end, error] = std::from_chars(part.data(), part.data() + part.size(), octet);
    if (error != std::errc{} || end != part.data() + part.size() ||
        octet > 255 || (part.size() > 1 && part.front() == '0')) return {};
    ip = (ip << 8) | octet;
    if (i != 3) text.remove_prefix(dot + 1);
  }
  if ((ip >> 24) == 10 || (ip >> 20) == 0xac1 || (ip >> 16) == 0xc0a8)
    return ip;
  return {};
}

inline std::string Pin(std::string_view text) {
  if (text.size() > 128) return {};
  std::string canonical;
  for (unsigned char c : text) {
    if (c == ':' || c == ' ' || c == '\n' || c == '\r' || c == '\t') continue;
    if ('A' <= c && c <= 'F') c += 'a' - 'A';
    if (!('0' <= c && c <= '9') && !('a' <= c && c <= 'f')) return {};
    canonical.push_back(static_cast<char>(c));
  }
  return canonical.size() == 64 ? canonical : std::string{};
}

inline int Direction(int value) { return value >= 0 && value <= 3 ? value : 1; }

inline std::string Layout(int value) {
  static constexpr const char* edges[] = {"left", "right", "up", "down"};
  const int direction = Direction(value);
  return std::string("section: screens\n\tmedesk-primary:\n\tmedesk-secondary:\nend\n"
    "section: links\n\tmedesk-primary:\n\t\t") + edges[direction] +
    " = medesk-secondary\n\tmedesk-secondary:\n\t\t" + edges[direction ^ 1] +
    " = medesk-primary\nend\nsection: options\n\tclipboardSharing = false\nend\n";
}

inline std::string Settings(bool receive, const std::string& local,
                            const std::string& peer) {
  if (!PrivateV4(local) || !PrivateV4(peer) || local == peer)
    throw std::invalid_argument("Invalid LAN profile addresses");
  const std::string port = std::to_string(kPort);
  return std::string("[core]\nprocessMode=1\ncomputerName=") +
    (receive ? "medesk-secondary" : "medesk-primary") +
    "\ninterface=" + local + "\nport=" + port +
    "\n[client]\nremoteHost=" + peer + ":" + port +
    "\n[security]\ntlsEnabled=true\ncheckPeerFingerprints=true\n";
}

}  // namespace crossdesk::deskflow_share
