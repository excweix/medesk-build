/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-20
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef CROSSDESK_VIRTUALDRIVERS_POLICY_H_
#define CROSSDESK_VIRTUALDRIVERS_POLICY_H_

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <cwctype>
#include <string>
#include <vector>

namespace crossdesk {

inline constexpr wchar_t kVirtualDriversSettingsKey[] = L"SOFTWARE\\medesk";

struct VirtualDisplayMode {
  int width = 0;
  int height = 0;
  bool operator==(const VirtualDisplayMode& other) const {
    return width == other.width && height == other.height;
  }
  bool operator!=(const VirtualDisplayMode& other) const {
    return !(*this == other);
  }
};

inline constexpr VirtualDisplayMode kDefaultVirtualDisplayMode{1920, 1080};

inline bool ContainsCaseInsensitive(const std::wstring& haystack,
                                    const std::wstring& needle) {
  if (needle.empty()) return true;
  if (haystack.size() < needle.size()) return false;
  const auto it = std::search(
      haystack.begin(), haystack.end(), needle.begin(), needle.end(),
      [](wchar_t a, wchar_t b) { return std::towlower(a) == std::towlower(b); });
  return it != haystack.end();
}

// EnumDisplayDevices reports the adapter description plus a PnP id such as
// "PCI\VEN_..." or "ROOT\DISPLAY\0000". The IDD adapter carries the hardware
// id in its device id; the description is a second signal for older packages.
inline bool IsVirtualDriversAdapter(const std::wstring& device_string,
                              const std::wstring& device_id) {
  const auto same = [](const std::wstring& value, const std::wstring& expected) {
    return value.size() == expected.size() && ContainsCaseInsensitive(value, expected);
  };
  return same(device_string, L"Virtual Display Driver") ||
         same(device_id, L"Root\\MttVDD") || same(device_id, L"MttVDD");
}

}  // namespace crossdesk

#endif
