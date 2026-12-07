#ifndef MEDESK_DISPLAY_PREFERENCE_H
#define MEDESK_DISPLAY_PREFERENCE_H

#include <display_resolution.h>

namespace crossdesk {

inline constexpr char kMedeskVirtualDisplayPreference[] =
    "medesk:virtualdrivers-startup-mode:v1";

inline DisplayResolution MedeskDisplayPreference(int index,
                                                 DisplayResolution primary) {
  switch (index) {
    case 0: return ValidDisplayResolution(primary) ? primary : DisplayResolution{};
    case 1: return {1280, 720};
    case 2: return {1920, 1080};
    case 3: return {2560, 1440};
    case 4: return {3840, 2160};
    default: return {};  // Keep mode or invalid setting.
  }
}

// Keep an exact match when possible. Otherwise use the closest smaller mode
// with the same aspect ratio. Never stretch or switch to a different screen.
inline DisplayResolution PickMedeskVirtualMode(
    const std::vector<DisplayResolution>& modes, DisplayResolution requested) {
  if (!ValidDisplayResolution(requested)) return {};
  DisplayResolution best;
  for (const auto& candidate : modes) {
    if (!ValidDisplayResolution(candidate)) continue;
    if (candidate == requested) return candidate;
    if (candidate.width <= requested.width && candidate.height <= requested.height &&
        candidate.width * requested.height == candidate.height * requested.width &&
        candidate.width * candidate.height > best.width * best.height)
      best = candidate;
  }
  return best;
}
}  // namespace crossdesk

#endif
