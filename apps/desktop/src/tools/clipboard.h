/*
 * @Author: DI JUNKUN
 * @Date: 2025-12-28
 * Copyright (c) 2025 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _CLIPBOARD_H_
#define _CLIPBOARD_H_

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace crossdesk {

class Clipboard {
 public:
  using OnClipboardChanged = std::function<int(const char* data, size_t size)>;

  // A file that only exists on the other computer. The clipboard describes it
  // and fetches the bytes when the user actually pastes, so copying is instant
  // and nothing is staged on this disk.
  struct VirtualFile {
    // Path relative to what was copied, UTF-8 and '/'-separated.
    std::string name;
    uint64_t size = 0;
    bool directory = false;
    int64_t mtime_unix = 0;
  };
  // Called on a shell thread while pasting: fill `buffer` with at most
  // `capacity` bytes starting at `offset`. Return the byte count, 0 at end of
  // file, or -1 when the data can no longer be fetched.
  using VirtualFileReader = std::function<int64_t(size_t index, uint64_t offset,
                                                  void* buffer,
                                                  size_t capacity)>;
  // Called once the shell is done with an entry (also on failure).
  using VirtualFileCloser = std::function<void(size_t index)>;

  Clipboard() = default;
  ~Clipboard() = default;

  static std::string GetText();

  static bool SetText(const std::string& text);

  static bool HasText();

  // Windows file clipboard (CF_HDROP). Other platforms return empty/false and
  // the GUI keeps using text-only clipboard sync there.
  static std::vector<std::string> GetFiles();

  static bool SetFiles(const std::vector<std::string>& paths);

  static bool HasFiles();

  // Publish remote files as a Windows "file group": Explorer pastes them as
  // normal files and folders, but the bytes are pulled through `reader` only
  // when the paste happens. Windows only.
  static bool SetVirtualFiles(std::vector<VirtualFile> files,
                              VirtualFileReader reader,
                              VirtualFileCloser closer);

  // True while this process owns such a file group.
  static bool HasVirtualFiles();

  static void ClearVirtualFiles();

  static void StartMonitoring(int check_interval_ms = 100,
                              OnClipboardChanged on_changed = nullptr);

  static void StopMonitoring();

  static bool IsMonitoring();
};

}  // namespace crossdesk

#endif