#include "runtime/connection_route_labels.h"

#include <iostream>

int main() {
  using crossdesk::ConnectionRouteLabels;
  using enum MiniRtcConnectionStatus;
  using enum MiniRtcTraversalMode;
  const auto check = [](MiniRtcConnectionStatus status, bool lan,
                        MiniRtcTraversalMode mode, int language,
                        std::string_view route, std::string_view transport) {
    const auto labels = ConnectionRouteLabels(status, lan, mode, language);
    if (labels.first == route && labels.second == transport)
      return true;
    std::cerr << "Unexpected route/transport: " << labels.first << " / "
              << labels.second << '\n';
    return false;
  };
  const bool ok =
      check(MiniRtcConnectionConnected, true, MiniRtcTraversalUnknown, 0, "内网连接", "直连") &&
      check(MiniRtcConnectionConnected, false, MiniRtcTraversalUnknown, 0, "互联网连接（ID）", "—") &&
      check(MiniRtcConnectionConnected, false, MiniRtcTraversalP2P, 0, "互联网连接（ID）", "直连") &&
      check(MiniRtcConnectionConnected, false, MiniRtcTraversalRelay, 0, "互联网连接（ID）", "中继") &&
      check(MiniRtcConnectionConnecting, true, MiniRtcTraversalP2P, 0, "—", "—") &&
      check(MiniRtcConnectionDisconnected, false, MiniRtcTraversalRelay, 0, "—", "—") &&
      check(MiniRtcConnectionConnected, true, MiniRtcTraversalP2P, 3, "內網連線", "直連") &&
      check(MiniRtcConnectionConnected, false, MiniRtcTraversalRelay, 1, "Internet connection (ID)", "Relay");
  return ok ? 0 : 1;
}
