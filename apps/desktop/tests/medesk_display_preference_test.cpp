#include "runtime/medesk_display_preference.h"
#include "virtualdrivers_policy.h"

#include <cassert>

int main() {
  using namespace crossdesk;
  const DisplayResolution primary{2560, 1440};
  const DisplayResolution hd{1920, 1080};
  assert(MedeskDisplayPreference(0, primary) == primary);
  assert(MedeskDisplayPreference(2, {}) == hd);
  assert(!ValidDisplayResolution(MedeskDisplayPreference(0, {})));
  assert(!ValidDisplayResolution(MedeskDisplayPreference(5, primary)));
  assert(PickMedeskVirtualMode({hd, primary}, primary) == primary);
  assert(PickMedeskVirtualMode({{1280, 720}, hd, {4096, 2160}}, primary) == hd);
  assert(!ValidDisplayResolution(PickMedeskVirtualMode({{1024, 768}}, primary)));
  assert(IsVirtualDriversAdapter(L"Virtual Display Driver", L""));
  assert(IsVirtualDriversAdapter(L"", L"Root\\MttVDD"));
  assert(!IsVirtualDriversAdapter(L"Virtual Display Driver OTHER", L""));
  assert(!IsVirtualDriversAdapter(L"USB Mobile Monitor Virtual Display", L"usbmmidd"));
  assert(!IsVirtualDriversAdapter(L"Physical GPU", L"PCI\\VEN_1234"));
}
