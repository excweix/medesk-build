/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-20
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef CROSSDESK_VIRTUAL_DISPLAY_PROVISIONER_H_
#define CROSSDESK_VIRTUAL_DISPLAY_PROVISIONER_H_

#include <Windows.h>

#include <atomic>
#include <string>

#include "virtualdrivers_policy.h"

namespace crossdesk {

class VirtualDisplayProvisioner {
 public:
  VirtualDisplayProvisioner() = default;
  ~VirtualDisplayProvisioner() { Release(); }
  VirtualDisplayProvisioner(const VirtualDisplayProvisioner&) = delete;
  VirtualDisplayProvisioner& operator=(const VirtualDisplayProvisioner&) =
      delete;

  bool Acquire(VirtualDisplayMode mode, std::string* error);
  // Owner calls this before launching an Acquire worker. Clearing cancellation
  // inside the worker would lose a Stop() racing with thread startup.
  void PrepareAcquire() { cancel_.store(false, std::memory_order_relaxed); }
  void Release();
  bool active() const { return active_.load(std::memory_order_relaxed); }
  // Only local tracking is cleared; medesk never unplugs a shared display.
  bool NeedsRelease() const {
    return active();
  }
  // Cancels a pending capture re-probe before it starts.
  void RequestCancel() { cancel_.store(true, std::memory_order_relaxed); }

 private:
  bool Cancelled() const { return cancel_.load(std::memory_order_relaxed); }
  std::atomic<bool> active_{false};
  std::atomic<bool> cancel_{false};
};
}  // namespace crossdesk
#endif
