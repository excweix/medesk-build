#pragma once

#include <string_view>
#include <utility>

#include "localization.h"
#include "minirtc.h"

namespace crossdesk {

// Connection family (dedicated LAN or signaling via ID) and observed media
// transport are separate. An ID session may select P2P on the same network.
inline std::pair<std::string_view, std::string_view> ConnectionRouteLabels(
    MiniRtcConnectionStatus status, bool lan, MiniRtcTraversalMode mode, int language) {
  if (status != MiniRtcConnectionStatus::MiniRtcConnectionConnected)
    return {"—", "—"};
  if (lan)
    return {localization::connection_route_lan[language],
            localization::connection_mode_direct[language]};
  const auto& route = localization::connection_route_internet[language];
  switch (mode) {
    case MiniRtcTraversalMode::MiniRtcTraversalP2P:
      return {route, localization::connection_mode_direct[language]};
    case MiniRtcTraversalMode::MiniRtcTraversalRelay:
      return {route, localization::connection_mode_relay[language]};
    default:
      return {route, "—"};
  }
}

}  // namespace crossdesk
