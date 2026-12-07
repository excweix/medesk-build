#pragma once

#include <Windows.h>
#include <cfg.h>
#include <cfgmgr32.h>
#include <newdev.h>
#include <setupapi.h>
#include <filesystem>
#include <cwchar>

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "newdev.lib")
#pragma comment(lib, "cfgmgr32.lib")

namespace crossdesk {

// Only called upon explicit selection in the elevated Windows installer.
// Scope the operation to a fixed sibling INF and exact hardware IDs. Let
// Windows enforce catalog trust; never force a downgrade or install a cert.
inline int InstallBundledVirtualDisplay(const std::filesystem::path& inf) {
  constexpr GUID display_class{0x4d36e968, 0xe325, 0x11ce,
      {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}};
  constexpr wchar_t hardware_id[] = L"Root\\MttVDD\0";
  const auto devices = SetupDiGetClassDevsW(&display_class, nullptr, nullptr, 0);
  if (devices == INVALID_HANDLE_VALUE) return 1;
  for (DWORD i = 0;; ++i) {
    SP_DEVINFO_DATA dev{};
    dev.cbSize = sizeof(dev);
    if (!SetupDiEnumDeviceInfo(devices, i, &dev)) {
      const bool finished = GetLastError() == ERROR_NO_MORE_ITEMS;
      SetupDiDestroyDeviceInfoList(devices);
      if (!finished) return 2;
      break;
    }
    wchar_t ids[4096]{};
    DWORD type = 0;
    if (!SetupDiGetDeviceRegistryPropertyW(devices, &dev, SPDRP_HARDWAREID,
          &type, reinterpret_cast<PBYTE>(ids), sizeof(ids) - sizeof(wchar_t),
          nullptr) || type != REG_MULTI_SZ) continue;
    for (const auto* id = ids; *id; id += std::wcslen(id) + 1) {
      if (_wcsicmp(id, hardware_id) != 0 && _wcsicmp(id, L"MttVDD") != 0)
        continue;
      ULONG status = 0, problem = 0;
      const bool started = CM_Get_DevNode_Status(&status, &problem, dev.DevInst,
                      0) == CR_SUCCESS && (status & DN_STARTED);
      SetupDiDestroyDeviceInfoList(devices);
      return started ? 0 : 3;  // Don't change another application's driver.
    }
  }

  const auto new_devices = SetupDiCreateDeviceInfoList(&display_class, nullptr);
  if (new_devices == INVALID_HANDLE_VALUE) return 4;
  SP_DEVINFO_DATA device{};
  device.cbSize = sizeof(device);
  if (!SetupDiCreateDeviceInfoW(new_devices, L"Display", &display_class,
         L"Virtual Display Driver", nullptr, DICD_GENERATE_ID, &device) ||
      !SetupDiSetDeviceRegistryPropertyW(new_devices, &device, SPDRP_HARDWAREID,
         reinterpret_cast<const BYTE*>(hardware_id), sizeof(hardware_id)) ||
      !SetupDiCallClassInstaller(DIF_REGISTERDEVICE, new_devices, &device)) {
    SetupDiDestroyDeviceInfoList(new_devices);
    return 5;
  }

  BOOL reboot = FALSE;
  const bool installed = UpdateDriverForPlugAndPlayDevicesW(nullptr, hardware_id,
      inf.c_str(), INSTALLFLAG_NONINTERACTIVE, &reboot) != FALSE;
  if (!installed) {
    // This is only the newly registered node from this operation.
    SetupDiCallClassInstaller(DIF_REMOVE, new_devices, &device);
  }
  SetupDiDestroyDeviceInfoList(new_devices);
  return installed ? (reboot ? 10 : 0) : 6;
}
}  // namespace crossdesk
