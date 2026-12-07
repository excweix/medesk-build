/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-20
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef CROSSDESK_VIRTUALDRIVERS_VIRTUAL_DISPLAY_H_
#define CROSSDESK_VIRTUALDRIVERS_VIRTUAL_DISPLAY_H_

#include <Windows.h>

#include <filesystem>
#include <string>

#include "virtualdrivers_policy.h"

namespace crossdesk {

// Remember an attached display's current pixel mode for GUI/SYSTEM startup.
// Phantom targets and our own fallback monitor must not overwrite that mode.
VirtualDisplayMode ResolveVirtualDisplayMode(bool remember_attached = true);
// An explicit controller-chosen virtual display mode. When set, it takes
// precedence over the auto-remembered physical screen mode and is applied when
// the VDD is provisioned, before any remote session starts. Pass {0,0} to
// clear the override and return to automatic mode.
void SavePreferredVirtualDisplayMode(VirtualDisplayMode mode);
VirtualDisplayMode LoadPreferredVirtualDisplayMode();
// A real active monitor's current mode, or {0, 0} for headless/RDP desktops.
// This probe does not update the remembered mode or change display settings.
VirtualDisplayMode QueryAttachedPhysicalDisplayMode(
    std::wstring* device_name = nullptr);
// After a headless/virtual-display handoff, recover each real screen's native
// preferred pixel mode. Keep rotation and layout; never persist fallback modes.
// Returns false while topology/EDID is settling, so the owner can retry.
bool RestoreAttachedPhysicalDisplayModes(std::string* error = nullptr);

// Adapters attached to the desktop, i.e. monitors currently plugged in.
int CountVirtualDriversMonitors();
// GDI device name of an attached VirtualDrivers VDD output, or empty while settling.
std::wstring FindVirtualDriversDisplayDeviceName();
bool IsVirtualDriversDisplayDevice(const std::wstring& device_name);

}  // namespace crossdesk

#endif
