#include "application/gui_application.h"

#include <SDL3/SDL.h>
#include <openssl/rand.h>
#include <remote_action.h>
#include <slint.h>
#include <tinyfiledialogs.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <random>
#include <set>
#include <shared_mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "crossdesk_ui.h"
#include "fa_solid_900.h"
#include "features/about/about_catalog.h"
#include "features/feedback/diagnostic_export.h"
#include "features/file_transfer/transfer_notification_layout.h"
#include "features/file_transfer/transfer_notification_state.h"
#include "features/file_transfer/file_browser_window.h"
#include "features/gallery/gallery_window_state.h"
#include "features/gallery/gallery_workspace.h"
#include "features/gallery/preview_resolution.h"
#include "features/input/stream_keyboard_focus.h"
#include "filesystem_utf8.h"
#include "localization.h"
#include "platform.h"
#ifndef __OHOS__
#include "platform/instance_activation.h"
#endif
#include "platform/video_renderer.h"
#include "rendering/slint_video_presenter.h"
#include "rendering/video_geometry.h"
#include "runtime/connection_route_labels.h"
#include "runtime/medesk_display_preference.h"
#include "runtime/privacy_control_state.h"
#if _WIN32
#include <windows.h>

#include "platform/windows/gui/slint_backend.h"
#include "platform/windows/gui/deskflow/deskflow_runtime.h"
#include "features/input/deskflow_profile.h"
#include "platform/windows/gui/session_end_observer.h"
#include "platform/windows/virtual_display/virtualdrivers_display.h"
#include "platform/windows/gui/tray/win_tray.h"
#include "platform/windows/gui/window_icons.h"
#include "platform/windows/gui/window_taskbar.h"
#include "platform/windows/service/autostart_control.h"
#include "platform/windows/service/interactive_desktop.h"
#include "platform/windows/service/unattended_config.h"
#elif defined(__APPLE__)
#include "platform/macos/gui/tray/mac_tray.h"
#include "platform/window_drag.h"
#elif defined(__OHOS__)
#include "platform/harmony/harmony_autostart.h"
#include "platform/harmony/gui/tray/harmony_tray.h"
#include "platform/harmony/gui/window_state.h"
#include "tools/file_transfer.h"
#elif (defined(__linux__) && !defined(__OHOS__))
#include <GL/gl.h>
#include <X11/Xatom.h>
#include <X11/Xcursor/Xcursor.h>
#include <X11/Xlib.h>
#include <unistd.h>

#include "platform/linux/gui/cuda_graphics.h"
#include "platform/linux/gui/tray/linux_tray.h"
#include "platform/linux/gui/wayland_activation.h"
#include "platform/linux/headless/headless_console.h"
// Xlib defines Status as a macro, which collides with UpdateChecker::Status.
#undef Status
#endif
#include "rd_log.h"
#include "server_window_state.h"
#include "signal_server_settings.h"
#include <minirtc.h>
#include "ui/announcement_text.h"
#include "ui/model_update.h"
#include "ui/release_notes_text.h"
#include "ui/ui_localization.h"
#include "update_checker.h"
#if CROSSDESK_HAS_UPDATER
#include "updater/update_controller.h"
#endif
#include "window_geometry.h"
#include "window_presentation.h"

namespace crossdesk {
namespace {

using namespace std::chrono_literals;

#if defined(_WIN32)
// Keeps the machine and its display awake while a remote session is live.
// A controlled PC that sleeps or powers the monitor down cannot answer the
// login screen afterwards, which is what leaves the remote view stuck.
void KeepSystemAwake(bool active) {
  static bool current = false;
  if (active == current) return;
  current = active;
  SetThreadExecutionState(
      active ? ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED
             : ES_CONTINUOUS);
}
#endif

bool SupportsControlHandCursor([[maybe_unused]] const slint::Window& window) {
#if defined(_WIN32)
  return LoadCursorW(nullptr, IDC_HAND) != nullptr;
#elif defined(__linux__) && !defined(__OHOS__)
  // Match winit's pointer aliases, without using any move/grab fallback.
  constexpr const char* names[] = {"pointer", "hand2", "hand1", "hand",
                                  "pointing_hand"};
  if (window.wayland_surface()) {
    const char* theme = std::getenv("XCURSOR_THEME");
    for (const char* name : names) {
      if (auto* images = XcursorLibraryLoadImages(name, theme, 24)) {
        const bool available = images->nimage > 0;
        XcursorImagesDestroy(images);
        if (available) return true;
      }
    }
    return false;
  }
  std::unique_ptr<Display, decltype(&XCloseDisplay)> display{
      XOpenDisplay(nullptr), XCloseDisplay};
  if (!display) return false;
  for (const char* name : names) {
    const Cursor cursor = XcursorLibraryLoadCursor(display.get(), name);
    if (cursor != None) {
      XFreeCursor(display.get(), cursor);
      return true;
    }
  }
  return false;
#else
  // AppKit supplies pointingHandCursor; other adapters resolve pointer.
  return true;
#endif
}

std::optional<std::string> GenerateRandomPassword(std::string_view current) {
  constexpr std::string_view alphabet =
      "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
  constexpr auto unbiased_limit = 256 - 256 % alphabet.size();
  std::string password;
  do {
    password.clear();
    while (password.size() < 6) {
      unsigned char value;
      if (RAND_bytes(&value, sizeof(value)) != 1) {
        return std::nullopt;
      }
      // Reject the incomplete bucket so every character is equally likely.
      if (value < unbiased_limit) {
        password.push_back(alphabet[value % alphabet.size()]);
      }
    }
  } while (password == current ||
           password.find_first_not_of("0123456789") == std::string::npos);
  return password;
}

std::string CreatePasswordChangeRequestId(uint64_t sequence) {
  const auto timestamp = std::chrono::system_clock::now()
                             .time_since_epoch()
                             .count();
  std::random_device random;
  return std::to_string(timestamp) + "-" + std::to_string(random()) + "-" +
         std::to_string(sequence);
}

#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
bool HasNonEmptyEnvironmentVariable(const char* name) {
  const char* value = std::getenv(name);
  return value != nullptr && value[0] != '\0';
}

class ScopedUnsetEnvironmentVariable {
 public:
  explicit ScopedUnsetEnvironmentVariable(const char* name) : name_(name) {
    if (const char* value = std::getenv(name_)) {
      original_value_ = value;
    }
    unsetenv(name_);
  }

  ~ScopedUnsetEnvironmentVariable() {
    if (original_value_) {
      setenv(name_, original_value_->c_str(), 1);
    } else {
      unsetenv(name_);
    }
  }

  ScopedUnsetEnvironmentVariable(const ScopedUnsetEnvironmentVariable&) =
      delete;
  ScopedUnsetEnvironmentVariable& operator=(
      const ScopedUnsetEnvironmentVariable&) = delete;

 private:
  const char* name_;
  std::optional<std::string> original_value_;
};

::Window X11GetActiveWindow(Display* display) {
  if (!display) {
    return 0;
  }

  const ::Window root = DefaultRootWindow(display);
  const Atom active_window_atom =
      XInternAtom(display, "_NET_ACTIVE_WINDOW", True);
  if (active_window_atom != None) {
    Atom actual_type = None;
    int actual_format = 0;
    unsigned long item_count = 0;
    unsigned long bytes_after = 0;
    unsigned char* data = nullptr;
    if (XGetWindowProperty(display, root, active_window_atom, 0, 1, False,
                           XA_WINDOW, &actual_type, &actual_format, &item_count,
                           &bytes_after, &data) == Success &&
        actual_type == XA_WINDOW && actual_format == 32 && item_count == 1 &&
        data) {
      const ::Window active_window = *reinterpret_cast<const ::Window*>(data);
      XFree(data);
      return active_window;
    }
    if (data) {
      XFree(data);
    }
  }

  ::Window focused_window = 0;
  int revert_to = RevertToNone;
  XGetInputFocus(display, &focused_window, &revert_to);
  return focused_window == None || focused_window == PointerRoot
             ? 0
             : focused_window;
}

std::optional<unsigned long> X11GetWindowProcessId(Display* display,
                                                   ::Window x11_window) {
  if (!display || !x11_window) {
    return std::nullopt;
  }

  const Atom process_id_atom = XInternAtom(display, "_NET_WM_PID", True);
  if (process_id_atom == None) {
    return std::nullopt;
  }

  Atom actual_type = None;
  int actual_format = 0;
  unsigned long item_count = 0;
  unsigned long bytes_after = 0;
  unsigned char* data = nullptr;
  const int status = XGetWindowProperty(
      display, x11_window, process_id_atom, 0, 1, False, XA_CARDINAL,
      &actual_type, &actual_format, &item_count, &bytes_after, &data);
  if (status != Success || actual_type != XA_CARDINAL || actual_format != 32 ||
      item_count != 1 || !data) {
    if (data) {
      XFree(data);
    }
    return std::nullopt;
  }

  const auto process_id = *reinterpret_cast<const unsigned long*>(data);
  XFree(data);
  return process_id;
}

bool X11WindowMatches(Display* display, ::Window x11_window,
                      const slint::Window& slint_window) {
  if (!display || !x11_window) {
    return false;
  }

  XWindowAttributes attributes;
  if (!XGetWindowAttributes(display, x11_window, &attributes)) {
    return false;
  }

  int root_x = 0;
  int root_y = 0;
  ::Window child = 0;
  if (!XTranslateCoordinates(display, x11_window, DefaultRootWindow(display), 0,
                             0, &root_x, &root_y, &child)) {
    return false;
  }

  const auto position = slint_window.position();
  const auto size = slint_window.size();
  constexpr int kGeometryTolerance = 4;
  return std::abs(root_x - position.x) <= kGeometryTolerance &&
         std::abs(root_y - position.y) <= kGeometryTolerance &&
         std::abs(attributes.width - static_cast<int>(size.width)) <=
             kGeometryTolerance &&
         std::abs(attributes.height - static_cast<int>(size.height)) <=
             kGeometryTolerance;
}

bool X11ActivateWindow(Display* display, const slint::Window& target,
                      bool gallery_window) {
  if (!display) return false;
  Atom type = None;
  int format = 0;
  unsigned long count = 0, remaining = 0;
  unsigned char* data = nullptr;
  const auto root = DefaultRootWindow(display);
  if (XGetWindowProperty(display, root, XInternAtom(display, "_NET_CLIENT_LIST", False),
                         0, 4096, False, XA_WINDOW, &type, &format, &count,
                         &remaining, &data) != Success || !data) {
    if (data) XFree(data);
    return false;
  }
  bool activated = false;
  if (type == XA_WINDOW && format == 32) {
    const auto* windows = reinterpret_cast<const ::Window*>(data);
    for (unsigned long i = 0; i < count; ++i) {
      if (X11GetWindowProcessId(display, windows[i]) !=
          static_cast<unsigned long>(getpid())) continue;
      if (!gallery_window && !X11WindowMatches(display, windows[i], target)) continue;
      unsigned char* name = nullptr;
      unsigned long length = 0;
      Atom name_type = None;
      int name_format = 0;
      XGetWindowProperty(display, windows[i], XInternAtom(display, "_NET_WM_NAME", False),
                         0, 256, False, XInternAtom(display, "UTF8_STRING", False),
                         &name_type, &name_format, &length, &remaining, &name);
      const std::string_view title = name && name_format == 8
          ? std::string_view(reinterpret_cast<char*>(name), length)
          : std::string_view{};
      const bool matches = gallery_window ? title.starts_with("medesk ")
                                          : title == "medesk";
      if (name) XFree(name);
      if (!matches) continue;
      XEvent event{};
      event.xclient.type = ClientMessage;
      event.xclient.window = windows[i];
      event.xclient.message_type = XInternAtom(display, "_NET_ACTIVE_WINDOW", False);
      event.xclient.format = 32;
      event.xclient.data.l[0] = 1;
      event.xclient.data.l[1] = CurrentTime;
      activated = XSendEvent(display, root, False,
                             SubstructureRedirectMask | SubstructureNotifyMask,
                             &event) != 0;
      XFlush(display);
      break;
    }
  }
  XFree(data);
  return activated;
}

#endif

#if _WIN32
HICON LoadSlintTrayIcon() {
  HMODULE module = GetModuleHandleW(nullptr);
  HICON icon = reinterpret_cast<HICON>(
      LoadImageW(module, L"IDI_ICON1", IMAGE_ICON, 0, 0, LR_DEFAULTSIZE));
  return icon ? icon : LoadIconW(nullptr, IDI_APPLICATION);
}
#endif

slint::SharedString UiText(std::string_view value) {
  return slint::SharedString(value);
}

slint::SharedString TrustFingerprint(std::string fingerprint) {
  for (size_t i = 8; i < fingerprint.size(); i += 9) fingerprint.insert(i, " ");
  return UiText(fingerprint);
}

ui::TrustedDeviceEntry TrustRow(const TrustedDevices::Device& device,
                               const std::string& remote = {}) {
  auto id = device.device_id;
  if (id.rfind("C-", 0) == 0) id.erase(0, 2);
  return {UiText(remote), UiText(device.public_key),
      UiText(device.name.empty() ? id : device.name), UiText(id), {},
      device.desktop_in || device.desktop_out, device.share_in || device.share_out, device.share_in};
}

void RegisterFontAwesome(slint::Window& window) {
  if (const auto error = window.window_handle().register_font_from_data(
          fa_solid_900_ttf, fa_solid_900_ttf_len)) {
    LOG_ERROR("Failed to register Font Awesome for Slint window: {}",
              error->data());
  }
}

std::string FormatPeerId(const char* id) {
  if (!id) {
    return {};
  }
  std::string compact(id);
  if (compact.size() != 9) {
    return compact;
  }
  compact.insert(3, " ");
  compact.insert(7, " ");
  return compact;
}

std::string FormatRemotePeerIdInput(std::string_view input) {
  std::string digits = gallery::Workspace::NormalizeId(std::string(input));
  digits.erase(std::remove_if(digits.begin(), digits.end(),
                              [](unsigned char c) {
                                return c < '0' || c > '9';
                              }),
               digits.end());
  if (digits.size() > 9) {
    digits.resize(9);
  }
  if (digits.size() > 3) {
    digits.insert(3, " ");
  }
  if (digits.size() > 7) {
    digits.insert(7, " ");
  }
  return digits;
}

std::string CompactPeerId(std::string id) {
  return gallery::Workspace::NormalizeId(id);
}

std::string Trim(std::string value) {
  const auto first =
      std::find_if_not(value.begin(), value.end(),
                       [](unsigned char ch) { return std::isspace(ch) != 0; });
  const auto last =
      std::find_if_not(value.rbegin(), value.rend(), [](unsigned char ch) {
        return std::isspace(ch) != 0;
      }).base();
  if (first >= last) {
    return {};
  }
  return std::string(first, last);
}

std::string DecodeDroppedPath(std::string text) {
  const size_t line_end = text.find_first_of("\r\n");
  if (line_end != std::string::npos) {
    text.resize(line_end);
  }
  text = Trim(std::move(text));
  if (text.rfind("file://localhost/", 0) == 0) {
    text.erase(0, 16);
    text.insert(text.begin(), '/');
  } else if (text.rfind("file://", 0) == 0) {
    text.erase(0, 7);
  }

  std::string decoded;
  decoded.reserve(text.size());
  auto hex_value = [](char value) -> int {
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
  };
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '%' && i + 2 < text.size()) {
      const int high = hex_value(text[i + 1]);
      const int low = hex_value(text[i + 2]);
      if (high >= 0 && low >= 0) {
        decoded.push_back(static_cast<char>((high << 4) | low));
        i += 2;
        continue;
      }
    }
    decoded.push_back(text[i]);
  }
#if defined(_WIN32)
  if (decoded.size() >= 3 && decoded[0] == '/' &&
      std::isalpha(static_cast<unsigned char>(decoded[1])) &&
      decoded[2] == ':') {
    decoded.erase(decoded.begin());
  }
#endif
  return decoded;
}

std::optional<int> ParsePort(const slint::SharedString& text) {
  const std::string value(text);
  int port = 0;
  const auto [end, error] =
      std::from_chars(value.data(), value.data() + value.size(), port);
  if (error != std::errc{} || end != value.data() + value.size() || port <= 0 ||
      port > 65535) {
    return std::nullopt;
  }
  return port;
}

std::string ConnectionStatusText(MiniRtcConnectionStatus status, int language) {
  switch (status) {
    case MiniRtcConnectionStatus::MiniRtcConnectionConnected:
      return localization::p2p_connected[language];
    case MiniRtcConnectionStatus::MiniRtcConnectionConnecting:
      return localization::p2p_connecting[language];
    case MiniRtcConnectionStatus::MiniRtcConnectionGathering:
      return localization::p2p_gathering[language];
    case MiniRtcConnectionStatus::MiniRtcConnectionDisconnected:
      return localization::p2p_disconnected[language];
    case MiniRtcConnectionStatus::MiniRtcConnectionNoSuchTransmissionId:
      return localization::no_such_id[language];
    case MiniRtcConnectionStatus::MiniRtcConnectionIncorrectPassword:
      return localization::reinput_password[language];
    case MiniRtcConnectionStatus::MiniRtcConnectionClosed:
      return localization::p2p_closed[language];
    case MiniRtcConnectionStatus::MiniRtcConnectionRemoteUnavailable:
      return localization::device_offline[language];
    case MiniRtcConnectionStatus::MiniRtcConnectionFailed:
    default:
      return localization::p2p_failed[language];
  }
}

std::string FormatResolution(int width, int height) {
  return std::to_string(width) + " × " + std::to_string(height);
}

std::string FormatBitrate(uint32_t bits_per_second) {
  char text[48];
  if (bits_per_second < 1000) {
    std::snprintf(text, sizeof(text), "%u bps", bits_per_second);
  } else if (bits_per_second < 1000000) {
    std::snprintf(text, sizeof(text), "%u kbps", bits_per_second / 1000);
  } else {
    std::snprintf(text, sizeof(text), "%.1f Mbps", bits_per_second / 1000000.0);
  }
  return text;
}

std::string FormatTransferRate(uint32_t bits_per_second) {
  return bits_per_second == 0 ? std::string{} : FormatBitrate(bits_per_second);
}

std::string FormatLossRate(float loss_rate) {
  if (loss_rate < 0.01f) {
    return "0%";
  }
  char text[24];
  std::snprintf(text, sizeof(text), "%.0f%%", loss_rate * 100.0f);
  return text;
}

std::string FormatFileSize(uint64_t bytes) {
  char text[48];
  if (bytes < 1024) {
    std::snprintf(text, sizeof(text), "%llu B",
                  static_cast<unsigned long long>(bytes));
  } else if (bytes < 1024 * 1024) {
    std::snprintf(text, sizeof(text), "%.2f KB", bytes / 1024.0);
  } else if (bytes < 1024ULL * 1024ULL * 1024ULL) {
    std::snprintf(text, sizeof(text), "%.2f MB", bytes / (1024.0 * 1024.0));
  } else {
    std::snprintf(text, sizeof(text), "%.2f GB",
                  bytes / (1024.0 * 1024.0 * 1024.0));
  }
  return text;
}

uint32_t DecodeFirstUtf8CodePoint(const std::string& text) {
  if (text.empty()) {
    return 0;
  }
  const auto* bytes = reinterpret_cast<const unsigned char*>(text.data());
  if (bytes[0] < 0x80) {
    return bytes[0];
  }
  if ((bytes[0] & 0xE0) == 0xC0 && text.size() >= 2) {
    return ((bytes[0] & 0x1F) << 6) | (bytes[1] & 0x3F);
  }
  if ((bytes[0] & 0xF0) == 0xE0 && text.size() >= 3) {
    return ((bytes[0] & 0x0F) << 12) | ((bytes[1] & 0x3F) << 6) |
           (bytes[2] & 0x3F);
  }
  if ((bytes[0] & 0xF8) == 0xF0 && text.size() >= 4) {
    return ((bytes[0] & 0x07) << 18) | ((bytes[1] & 0x3F) << 12) |
           ((bytes[2] & 0x3F) << 6) | (bytes[3] & 0x3F);
  }
  return 0;
}

int SlintKeyToWindowsVk(const std::string& text) {
  const uint32_t key = DecodeFirstUtf8CodePoint(text);
  if (key >= 'a' && key <= 'z') {
    return static_cast<int>(key - 'a' + 'A');
  }
  if ((key >= 'A' && key <= 'Z') || (key >= '0' && key <= '9')) {
    return static_cast<int>(key);
  }
  if (key >= 0xF704 && key <= 0xF71B) {
    return 0x70 + static_cast<int>(key - 0xF704);
  }

  switch (key) {
    case 0x08:
      return 0x08;
    case 0x09:
    case 0x19:
      return 0x09;
    case 0x0A:
      return 0x0D;
    case 0x1B:
      return 0x1B;
    case 0x7F:
      return 0x2E;
    case 0x10:
      return 0xA0;
    case 0x15:
      return 0xA1;
    case 0x11:
      return 0xA2;
    case 0x16:
      return 0xA3;
    case 0x12:
      return 0xA4;
    case 0x13:
      return 0xA5;
    case 0x17:
      return 0x5B;
    case 0x18:
      return 0x5C;
    case 0x14:
      return 0x14;
    case 0x20:
      return 0x20;
    case 0xF700:
      return 0x26;
    case 0xF701:
      return 0x28;
    case 0xF702:
      return 0x25;
    case 0xF703:
      return 0x27;
    case 0xF727:
      return 0x2D;
    case 0xF729:
      return 0x24;
    case 0xF72B:
      return 0x23;
    case 0xF72C:
      return 0x21;
    case 0xF72D:
      return 0x22;
    case 0xF72F:
      return 0x91;
    case 0xF730:
      return 0x13;
    case 0xF731:
      return 0x2C;
    case 0xF734:
      return 0xB2;
    case 0xF735:
      return 0x5D;
    case 0xF748:
      return 0xA6;
    case ';':
    case ':':
      return 0xBA;
    case '\'':
    case '"':
      return 0xDE;
    case '`':
    case '~':
      return 0xC0;
    case ',':
    case '<':
      return 0xBC;
    case '.':
    case '>':
      return 0xBE;
    case '/':
    case '?':
      return 0xBF;
    case '\\':
    case '|':
      return 0xDC;
    case '[':
    case '{':
      return 0xDB;
    case ']':
    case '}':
      return 0xDD;
    case '-':
    case '_':
      return 0xBD;
    case '=':
    case '+':
      return 0xBB;
    case '!':
      return '1';
    case '@':
      return '2';
    case '#':
      return '3';
    case '$':
      return '4';
    case '%':
      return '5';
    case '^':
      return '6';
    case '&':
      return '7';
    case '*':
      return '8';
    case '(':
      return '9';
    case ')':
      return '0';
    default:
      return -1;
  }
}

struct WindowDragState {
  bool active = false;
  bool use_global_pointer = false;
  float pointer_start_x = 0;
  float pointer_start_y = 0;
  float last_local_x = 0;
  float last_local_y = 0;
  float global_to_physical_scale = 1;
  slint::PhysicalPosition window_start;
  slint::PhysicalPosition last_target;
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
  std::unique_ptr<Display, decltype(&XCloseDisplay)> x11_display{nullptr,
                                                              XCloseDisplay};
  slint::Timer pointer_timer;
#endif

  bool ReadGlobalPointer(float* x, float* y, bool* left_pressed = nullptr) {
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
    const char* driver = SDL_GetCurrentVideoDriver();
    if (driver && std::strcmp(driver, "x11") == 0) {
      // Slint can dispatch motion before SDL pumps its XInput2 events, and
      // pointer warps do not emit raw motion at all. Query X11 directly so
      // dragging never depends on SDL's cached global pointer position.
      if (!x11_display) {
        x11_display.reset(XOpenDisplay(nullptr));
      }
      if (!x11_display) {
        return false;
      }
      ::Window root, child;
      int root_x, root_y, local_x, local_y;
      unsigned int buttons;
      if (!XQueryPointer(x11_display.get(), DefaultRootWindow(x11_display.get()),
                         &root, &child, &root_x, &root_y, &local_x, &local_y,
                         &buttons)) {
        return false;
      }
      if (left_pressed) *left_pressed = (buttons & Button1Mask) != 0;
      *x = static_cast<float>(root_x);
      *y = static_cast<float>(root_y);
      return true;
    }
#endif
    const auto buttons = SDL_GetGlobalMouseState(x, y);
    if (left_pressed) *left_pressed = (buttons & SDL_BUTTON_LMASK) != 0;
    return true;
  }
};

bool CanUseGlobalPointerPosition() {
  const char* driver = SDL_GetCurrentVideoDriver();
  if (driver == nullptr) {
    return false;
  }
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
  // Wayland deliberately does not expose global pointer coordinates or allow
  // clients to position top-level windows.
  return std::strcmp(driver, "wayland") != 0;
#else
  return true;
#endif
}

constexpr float kStreamWindowLogicalWidth = 1280.0f;
constexpr float kStreamWindowLogicalHeight = 720.0f;
constexpr float kWaylandTitlebarLogicalHeight = 32.0f;

float StreamWindowLogicalHeight(bool custom_titlebar) {
  return kStreamWindowLogicalHeight +
         (custom_titlebar ? kWaylandTitlebarLogicalHeight : 0.0f);
}

SDL_DisplayID DisplayForSlintWindow(const slint::Window& window) {
  const auto position = window.position();
  const auto size = window.size();
#if defined(__APPLE__)
  const float scale = std::max(window.scale_factor(), 0.01f);
  const SDL_Point center{
      static_cast<int>(
          std::lround(position.x / scale + size.width / (2.0f * scale))),
      static_cast<int>(
          std::lround(position.y / scale + size.height / (2.0f * scale)))};
#else
  const SDL_Point center{
      position.x + static_cast<int>(size.width / 2),
      position.y + static_cast<int>(size.height / 2)};
#endif
  const SDL_DisplayID display = SDL_GetDisplayForPoint(&center);
  return display != 0 ? display : SDL_GetPrimaryDisplay();
}

#if !defined(__APPLE__)
window_geometry::PhysicalSize PhysicalWindowSize(const slint::Window& window,
                                                 float logical_width,
                                                 float logical_height) {
  const auto size = window.size();
  if (size.width > 0 && size.height > 0) {
    return {static_cast<int>(size.width), static_cast<int>(size.height)};
  }

  const float scale = std::max(window.scale_factor(), 0.01f);
  return {std::max(1, static_cast<int>(std::lround(logical_width * scale))),
          std::max(1, static_cast<int>(std::lround(logical_height * scale)))};
}

window_geometry::PhysicalRect PhysicalDisplayBounds(const SDL_Rect& bounds) {
  return {bounds.x, bounds.y, bounds.w, bounds.h};
}
#endif

bool PositionWindowAtCenter(slint::Window& window, const slint::Window& anchor,
                            float logical_width, float logical_height) {
  if (!CanUseGlobalPointerPosition()) {
    return false;
  }

  const SDL_DisplayID display = DisplayForSlintWindow(anchor);
  SDL_Rect usable_bounds{};
  if (display == 0 || !SDL_GetDisplayUsableBounds(display, &usable_bounds)) {
    LOG_WARN("Unable to obtain usable display bounds for stream window: {}",
             SDL_GetError());
    return false;
  }

#if defined(__APPLE__)
  const float target_x =
      static_cast<float>(usable_bounds.x) +
      (static_cast<float>(usable_bounds.w) - logical_width) / 2.0f;
  const float target_y =
      static_cast<float>(usable_bounds.y) +
      (static_cast<float>(usable_bounds.h) - logical_height) / 2.0f;
  window.set_position(
      slint::LogicalPosition(slint::Point<float>{target_x, target_y}));
#else
  const auto target = window_geometry::CenteredPosition(
      PhysicalDisplayBounds(usable_bounds),
      PhysicalWindowSize(window, logical_width, logical_height));
  window.set_position(slint::PhysicalPosition(
      slint::Point<int32_t>{target.x, target.y}));
#endif
  return true;
}

#if _WIN32
bool ConfigureWindowsServerWindow(slint::Window& window) {
  const HWND hwnd = window.win32_hwnd();
  if (!hwnd) {
    return false;
  }

  LONG_PTR ex_style = GetWindowLongPtr(hwnd, GWL_EXSTYLE);
  ex_style |= WS_EX_TOOLWINDOW;
  ex_style &= ~WS_EX_APPWINDOW;
  SetWindowLongPtr(hwnd, GWL_EXSTYLE, ex_style);
  return SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                      SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED |
                          SWP_NOACTIVATE) != FALSE;
}
#endif

template <typename WindowHandle>
void DragWindow(WindowHandle& component, int phase, float mouse_x,
                float mouse_y, WindowDragState& state) {
  if (phase == 1) {
#if defined(__APPLE__)
    // Let AppKit run the native move loop. This preserves macOS window
    // snapping, Spaces, multi-display, and high-DPI behavior without manually
    // updating the window position for every pointer event.
    if (!StartNativeWindowDrag()) {
      LOG_WARN("Unable to start native macOS window drag");
    }
    state.active = false;
    return;
#endif
    auto& window = component->window();
    state.active = true;
    state.last_local_x = mouse_x;
    state.last_local_y = mouse_y;
    state.window_start = window.position();
    state.last_target = state.window_start;
    state.use_global_pointer =
        CanUseGlobalPointerPosition() &&
        state.ReadGlobalPointer(&state.pointer_start_x, &state.pointer_start_y);
    if (state.use_global_pointer) {
#if defined(__APPLE__)
      // Cocoa reports global pointer positions in logical screen points,
      // while Slint/winit accepts physical window positions.
      state.global_to_physical_scale = window.scale_factor();
#else
      state.global_to_physical_scale = 1.0f;
#endif
    }
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
    if (state.use_global_pointer && state.x11_display) {
      // Moving the window can leave consecutive pointer events at identical
      // local coordinates, so Slint need not emit another TouchArea::moved.
      // Follow the global pointer throughout the drag, including those moves.
      state.pointer_timer.start(
          slint::TimerMode::Repeated, std::chrono::milliseconds(16),
          [weak = slint::ComponentWeakHandle(component), &state] {
            if (auto window = weak.lock()) {
              DragWindow(*window, 2, 0, 0, state);
            } else {
              state.active = false;
              state.pointer_timer.stop();
            }
          });
    }
#endif
    return;
  }
  if (phase == 0) {
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
    state.pointer_timer.stop();
    if (state.use_global_pointer && state.x11_display) {
      DragWindow(component, 2, mouse_x, mouse_y, state);
    }
#endif
    state.active = false;
    return;
  }
  if (!state.active || phase != 2) {
    return;
  }

  auto& window = component->window();
  if (state.use_global_pointer) {
    float pointer_x = 0;
    float pointer_y = 0;
    if (!state.ReadGlobalPointer(&pointer_x, &pointer_y)) {
      return;
    }
    const int delta_x = static_cast<int>(std::lround(
        (pointer_x - state.pointer_start_x) * state.global_to_physical_scale));
    const int delta_y = static_cast<int>(std::lround(
        (pointer_y - state.pointer_start_y) * state.global_to_physical_scale));
    const slint::PhysicalPosition target(slint::Point<int32_t>{
        state.window_start.x + delta_x, state.window_start.y + delta_y});
    if (target.x != state.last_target.x || target.y != state.last_target.y) {
      window.set_position(target);
      state.last_target = target;
    }
    return;
  }

  // Retain the previous behavior for backends without global pointer access.
  const float scale = window.scale_factor();
  const auto position = window.position();
  const int delta_x =
      static_cast<int>(std::lround((mouse_x - state.last_local_x) * scale));
  const int delta_y =
      static_cast<int>(std::lround((mouse_y - state.last_local_y) * scale));
  if (delta_x != 0 || delta_y != 0) {
    window.set_position(slint::PhysicalPosition(
        slint::Point<int32_t>{position.x + delta_x, position.y + delta_y}));
  }
  state.last_local_x = mouse_x;
  state.last_local_y = mouse_y;
}

}  // namespace

struct GuiApplication::SlintUi {
#if _WIN32
  SessionEndObserver session_end;
#endif
  gallery::Workspace gallery;
  std::filesystem::path gallery_path;
  struct GroupEditor {
    std::string id;
    std::shared_ptr<slint::VectorModel<ui::DeviceGroupOption>> options =
        std::make_shared<slint::VectorModel<ui::DeviceGroupOption>>();
  };
  GroupEditor group_editors[2];
  gallery::WindowState connection_window;
  int restore_ticks[1] = {};
  float loaded_window_scale[1] = {};
  float pointer_x = 0, pointer_y = 0;
  std::set<int> pressed_mouse_buttons;
  uint64_t announcement_version = UINT64_MAX;
  std::string announcement_selected_id, announcement_selected_revision;
  slint::ComponentHandle<ui::MainWindow> main = ui::MainWindow::create();
  auto& Window(bool /*gallery*/) { return main; }
  std::shared_ptr<slint::VectorModel<ui::ReleaseNoteBlock>>
      release_note_blocks_model =
          std::make_shared<slint::VectorModel<ui::ReleaseNoteBlock>>();
  std::optional<slint::ComponentHandle<ui::StreamWindow>> stream;
  std::optional<slint::ComponentHandle<ui::ServerWindow>> server;
  std::optional<slint::ComponentHandle<ui::ServerStatusBar>> server_bar;
  std::shared_ptr<slint::VectorModel<ui::RecentConnection>> recent_model =
      std::make_shared<slint::VectorModel<ui::RecentConnection>>();
  std::shared_ptr<slint::VectorModel<ui::StreamTab>> tab_model =
      std::make_shared<slint::VectorModel<ui::StreamTab>>();
  std::shared_ptr<slint::VectorModel<slint::SharedString>> display_model =
      std::make_shared<slint::VectorModel<slint::SharedString>>();
  std::shared_ptr<slint::VectorModel<slint::SharedString>> resolution_model =
      std::make_shared<slint::VectorModel<slint::SharedString>>();
  DisplayResolutionInfo resolution_choices;
  struct TransferNotification {
    std::optional<slint::ComponentHandle<ui::FileTransferNotification>> window;
    RemoteSession::FileTransferInfo info;
    transfer_notification::Presentation presentation;
  };
  std::map<uint32_t, TransferNotification> transfer_notifications;
  std::map<std::string, std::unique_ptr<FileBrowserWindow>> file_browsers;
  SDL_DisplayID transfer_display = 0;
  std::shared_ptr<slint::VectorModel<ui::NetworkStatsRow>> stats_model =
      std::make_shared<slint::VectorModel<ui::NetworkStatsRow>>();
  std::shared_ptr<slint::VectorModel<ui::ControllerEntry>> controller_model =
      std::make_shared<slint::VectorModel<ui::ControllerEntry>>();
  std::unique_ptr<SlintVideoPresenter> video_presenter;
  std::vector<std::string> tab_order;
  std::vector<std::string> tab_ids;
  std::string tab_model_signature;
  std::vector<std::string> controller_ids;
  std::string controller_model_signature;
  std::string trusted_device_signature;
  std::shared_ptr<slint::VectorModel<ui::TrustedDeviceEntry>> trusted_device_model =
      std::make_shared<slint::VectorModel<ui::TrustedDeviceEntry>>();
  std::shared_ptr<slint::VectorModel<ui::TrustedDeviceEntry>> trust_candidate_model =
      std::make_shared<slint::VectorModel<ui::TrustedDeviceEntry>>();
  std::string connection_dialog_remote_id;
  bool connection_password_initialized = false;
  bool portable_service_dialog_initialized = false;
  bool sponsorship_prompt_pending = false;
  std::string recent_model_signature;
  gallery::PreviewResolutionDebouncer recent_preview_resolution;
  gallery::PreviewResolution recent_preview_size;
  std::unordered_map<std::string, slint::Image> recent_preview_images;
  std::optional<std::string> recent_group_filter;
  std::vector<std::string> recent_filter_groups;
  slint::Timer timer;
  slint::Timer server_file_dialog_timer;
  std::shared_ptr<void> file_dialog_lifetime = std::make_shared<int>(0);
  bool file_dialog_open = false;
  std::future<feedback::ExportResult> diagnostic_export;
  std::string diagnostic_saved_path;
  WindowDragState main_drag;
  WindowDragState stream_drag;
  WindowDragState server_drag;
  int main_native_titlebar_attempts = 30;
  int stream_live_resize_configuration_attempts = 0;
  int stream_initial_position_attempts = 0;
  SDL_DisplayID server_display = 0;
  float server_anchor = 0.3f;
  float server_drag_anchor = 0.3f;
  bool server_drag_moved = false;
  bool server_pointer_pressed = false;
  bool server_file_dialog_open = false;
  bool server_suspended_for_dialog = false;
  server_window_state::EdgeLayout server_layout{};
  int localized_language = -1;
  std::chrono::steady_clock::time_point last_clipboard_poll{};
  slint::Timer video_timer;
#ifndef __OHOS__
  std::unique_ptr<platform::InstanceActivationReceiver> activation_receiver;
#endif
#if _WIN32
  std::unique_ptr<WinTray> tray;
#elif defined(__APPLE__)
  std::unique_ptr<MacTray> tray;
#elif defined(__OHOS__)
  std::unique_ptr<HarmonyTray> tray;
#elif (defined(__linux__) && !defined(__OHOS__))
  std::unique_ptr<LinuxTray> tray;
  Display* x11_focus_display = nullptr;
  int main_activation_attempts = 0;
  std::string main_activation_token;
  std::chrono::steady_clock::time_point last_x11_activation_poll{};
#endif

  ~SlintUi() {
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
    if (x11_focus_display) {
      XCloseDisplay(x11_focus_display);
    }
#endif
  }
};

GuiApplication::GuiApplication() = default;
GuiApplication::~GuiApplication() = default;

int GuiApplication::Run() {
#ifndef __OHOS__
  // Publish the GUI endpoint before configuration/media initialization, so a
  // second launch can queue activation even while this window is starting.
  auto activation_receiver =
      std::make_unique<platform::InstanceActivationReceiver>();
  std::string activation_error;
  activation_receiver->Start(activation_error);
#endif
  path_manager_ = std::make_unique<PathManager>("medesk");
  if (!path_manager_) {
    return -1;
  }
  exec_log_path_ = path_manager_->GetLogPath().string();
  dll_log_path_ = exec_log_path_;
  InitializeLogger();
#ifndef __OHOS__
  if (!activation_error.empty()) LOG_WARN("{}", activation_error);
#endif
  cache_path_ = path_manager_->GetCachePath().string();
  announcements_.SetStorageDirectory(path_manager_->GetCachePath() /
                                     "announcement_reads");
  config_center_ = std::make_unique<ConfigCenter>(cache_path_ + "/config.ini");
#ifdef _WIN32
  if (SupportsServiceAutostart() && SharedHostIdentity::Configured()) {
    // User-session features attach after unlock; the persistent host keeps
    // its transport, capture and input across this transition.
    if (IsUnattendedEnabled() && !IsCurrentSessionUserDesktopActive()) {
      LOG_INFO("Waiting for the unlocked user desktop before attaching GUI features");
      do {
        Sleep(250);
      } while (IsUnattendedEnabled() && !IsCurrentSessionUserDesktopActive());
    }
    if (!PrepareSharedGuiIdentity(true)) return -1;
  }
#endif
  InitializeTrustedDevices(path_manager_->GetConfigPath() / "trusted-devices");
#ifdef __APPLE__
  StartMacPermissionMigration(false);
#endif

  LOG_INFO("CrossDesk version: {} (Slint UI)", CROSSDESK_VERSION);

  strncpy(signal_server_ip_self_, config_center_->GetSignalServerHost().c_str(),
          sizeof(signal_server_ip_self_) - 1);
  const int signal_port = config_center_->GetSignalServerPort();
  if (signal_port > 0 && signal_port <= 65535) {
    std::snprintf(signal_server_port_self_, sizeof(signal_server_port_self_),
                  "%d", signal_port);
  }

#if defined(__linux__) && !defined(__OHOS__)
  try {
    InitializeSettings();
  } catch (const std::system_error&) {
    // Credential I/O errors are logged by SettingsManager. Exit cleanly rather
    // than initializing a new identity or crashing with an uncaught exception.
    return -1;
  }
#else
  InitializeSettings();
#endif
#ifdef _WIN32
  // Upgrade an already-enabled standalone host before the GUI opens its peer.
  // Until an identity is attached the GUI can still run on its own identity,
  // e.g. before its first connection has obtained a device ID.
  if (SupportsServiceAutostart() && IsUnattendedEnabled() && !shared_identity_) {
    if (!PrepareSharedGuiIdentity(false))
      LOG_WARN("Could not upgrade the unattended host; boot startup stays off");
    else if (config_center_->SetAutostart(true) != 0)
      return -1;  // Attached to a host that could not be configured.
  }
#endif
#if defined(__linux__) && !defined(__OHOS__)
  HeadlessConsole::Instance().BindSettings(
      config_center_.get(), [this] {
        std::lock_guard<std::mutex> lock(password_change_mutex_);
        return HasActiveSession() || password_change_pending_ || credential_recovery_in_progress_;
      }, [this](SettingEffect effect) {
        ApplySettingsFromConfig(effect == SettingEffect::reconnect);
      });
#endif
  if (!InitializeSDL()) {
    return -1;
  }
#if _WIN32
  const auto backend = ConfigureWindowsSlintBackend();
  if (!backend.success) {
    LOG_ERROR("{}", backend.diagnostic);
    SDL_Quit();
    return -1;
  }
  LOG_INFO("Slint backend: {}; {}", backend.backend, backend.diagnostic);
#endif
  InitializeModules();
  update_checker_ = std::make_unique<UpdateChecker>(CROSSDESK_VERSION);
#if CROSSDESK_HAS_UPDATER
  updater_ = std::make_unique<updater::Controller>(path_manager_->GetCachePath());
#endif
  InitializeUi();
  InitializeLan();
#ifndef __OHOS__
  ui_->activation_receiver = std::move(activation_receiver);
#endif
  // Configure the initial geometry before the native window becomes visible.
  // Subsequent ticks only acknowledge that placement and its resolved DPI.
  RestoreWindowGeometry(true);

  ui_->timer.start(slint::TimerMode::Repeated, 16ms, [this] { Tick(); });
  ScheduleNextVideoFrame();
  // The native tray icon is managed outside Slint, so Slint cannot count it
  // when deciding whether the last hidden window should stop the event loop.
  // Keep the loop alive until the tray's explicit Exit action requests quit.
  ui_->main->show();
#if _WIN32
  ConfigureWindowsWindowIcons(ui_->main->window().win32_hwnd());
#elif defined(__APPLE__)
  ConfigureMainWindowChrome(ui_->main->window().appkit_view());
  PrepareNativeFileDialog();
#endif
  slint::run_event_loop(slint::EventLoopMode::RunUntilQuit);
  Cleanup();
  return 0;
}

void GuiApplication::InitializeLogger() { InitLogger(exec_log_path_); }

void GuiApplication::InitializeSettings() {
  settings_.Load();
  if (thumbnail_->SetSavePreviews(config_center_->IsSaveRemotePreviews()) != 0) {
    LOG_ERROR("Failed to clear saved remote previews");
  }
  settings_.LoadRecentConnectionAliases();
  if (!remote_resolutions_.Load(
          std::filesystem::path(cache_path_) / "remote_display_resolutions.json"))
    LOG_WARN("Could not load remembered remote display resolutions");
  localization_language_index_ =
      localization::detail::ClampLanguageIndex(language_button_value_);
  localization_language_ =
      static_cast<ConfigCenter::LANGUAGE>(language_button_value_);
  privacy_.SetText({
      localization::privacy_screen_unlock_hint[localization_language_index_]});
}

bool GuiApplication::InitializeSDL() {
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
  ConfigureLinuxCudaGraphics();
  // Standard Wayland top-level windows cannot choose an absolute screen
  // position. Use the session's XWayland compatibility server for the GUI so
  // auxiliary windows such as the controlled-side status window can be
  // placed deterministically. Capture and input still detect the surrounding
  // Wayland session through XDG_SESSION_TYPE and continue to use the portal.
  const char* requested_video_driver = std::getenv("SDL_VIDEODRIVER");
  const bool video_driver_allows_x11 =
      requested_video_driver == nullptr || requested_video_driver[0] == '\0' ||
      std::strcmp(requested_video_driver, "x11") == 0;
  use_xwayland_gui_ = IsWaylandSession() &&
                      HasNonEmptyEnvironmentVariable("DISPLAY") &&
                      video_driver_allows_x11;
  if (use_xwayland_gui_) {
    setenv("SDL_VIDEODRIVER", "x11", 1);
    LOG_INFO(
        "Wayland session detected; using XWayland for positioned GUI "
        "windows while retaining Wayland portal capture and input");
  }
#endif
  // SDL disables the screensaver by default. A background remote desktop app
  // should leave automatic display sleep under the user's system settings.
  SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "1");
  if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO)) {
    LOG_ERROR("SDL initialization failed: {}", SDL_GetError());
    return false;
  }
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
  const char* active_video_driver = SDL_GetCurrentVideoDriver();
  // X11 permits the manual move/position operations used by the frameless
  // main window. Keep native Wayland decorations as a compatibility fallback.
  use_x11_custom_titlebar_ =
      active_video_driver != nullptr &&
      std::strcmp(active_video_driver, "x11") == 0;
#endif

  if (const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(0)) {
    screen_width_ = mode->w;
    screen_height_ = mode->h;
  }
  clipboard_.Initialize();
  return true;
}

void GuiApplication::InitializeModules() {
  if (modules_inited_) {
    return;
  }
  // Renderer construction can log device, shader, or pipeline failures.
  // Initialize it after Run() has selected the application's log directory.
  video_renderer_ = CreateVideoRenderer();
  devices_.Initialize();
  CreateConnectionPeer();
  modules_inited_ = true;
}

void GuiApplication::InitializeUi() {
#if defined(__APPLE__)
  // Slint's renderer must be selected before the first component creates the
  // process-wide backend. The macOS package contains Skia (Metal) and the
  // software fallback, but no OpenGL window renderer.
  const char* requested_slint_backend = std::getenv("SLINT_BACKEND");
  if (requested_slint_backend == nullptr ||
      requested_slint_backend[0] == '\0') {
    if (setenv("SLINT_BACKEND", "winit-skia", 1) == 0) {
      LOG_INFO("Using Slint winit-skia renderer with the macOS Metal backend");
    } else {
      LOG_WARN("Unable to select the Slint Metal backend through SLINT_BACKEND");
    }
  } else {
    LOG_INFO("Using requested Slint backend: {}", requested_slint_backend);
  }
#endif
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
  // Detect the desktop session before temporarily hiding Wayland variables
  // for the XWayland GUI backend below.
  const bool is_wayland_session = IsWaylandSession();
  // Winit prefers Wayland whenever WAYLAND_DISPLAY/WAYLAND_SOCKET is present.
  // Hide them only while Slint selects its process-wide window backend, then
  // restore the environment before the rest of the application starts.
  std::optional<ScopedUnsetEnvironmentVariable> wayland_display_guard;
  std::optional<ScopedUnsetEnvironmentVariable> wayland_socket_guard;
  if (use_xwayland_gui_) {
    wayland_display_guard.emplace("WAYLAND_DISPLAY");
    wayland_socket_guard.emplace("WAYLAND_SOCKET");
  }
  // Match crossdesk.desktop even when the Debian launcher runs crossdesk-bin.
  // Set this before creating any windows so X11 and Wayland share the same id.
  slint::set_xdg_app_id("crossdesk");
#endif
  ui_ = std::make_unique<SlintUi>();
  for (const auto& window : {ui_->main})
    window->set_ip_direct_enabled(config_center_->IsIpDirectEnabled());
  ui_->main->set_lan_mode(config_center_->GetConnectionMode() ==
                          ConfigCenter::CONNECTION_MODE::DIRECT_IP);
#if _WIN32
  ui_->session_end.Start();
#endif
  ui_->sponsorship_prompt_pending =
      config_center_->GetSponsorshipPromptDismissedVersion() != CROSSDESK_VERSION;
  ui_->video_presenter =
      std::make_unique<SlintVideoPresenter>(*video_renderer_);
#if _WIN32
  ui_->main->set_custom_titlebar(true);
#elif (defined(__linux__) && !defined(__OHOS__))
  ui_->main->set_custom_titlebar(use_x11_custom_titlebar_);
  ui_->main->set_wayland_titlebar(use_xwayland_gui_);
  // Set this only at startup so dismissing the notice lasts until exit.
  ui_->main->set_wayland_notice_open(is_wayland_session);
#endif
  ui_->main->set_release_note_blocks(ui_->release_note_blocks_model);
  RegisterFontAwesome(ui_->main->window());
  ui_->main->set_recent_connections(ui_->recent_model);
  ui_->gallery_path = std::filesystem::path(cache_path_) / "deskhub.json";
  if (!ui_->gallery.Load(ui_->gallery_path))
    LOG_WARN("Could not load DeskHub workspace; original file retained");
  try {
    // Read the old main-window position without restoring or creating a wall.
    std::ifstream file(std::filesystem::path(cache_path_) / "main-window.json");
    if (!file) {
      file.clear();
      file.open(ui_->gallery_path.string() + ".window");
    }
    if (file) {
      const auto saved = nlohmann::json::parse(file);
      const float scale = std::max(ui_->main->window().scale_factor(), 1.0f);
      if (saved.contains("connection_x") && saved.contains("connection_y")) {
        ui_->loaded_window_scale[0] = scale;
        ui_->connection_window.connection_position =
            slint::PhysicalPosition(slint::Point<int32_t>{
                int(saved.at("connection_x").get<float>() * scale),
                int(saved.at("connection_y").get<float>() * scale)});
        ui_->connection_window.BeginRestore();
      }
    }
  } catch (...) {
    LOG_WARN("Could not restore main window position");
  }
  ResetSettingsUi();
  BindMainCallbacks();
  InitializeSystemTray();
  UpdateLocalization();
  SyncMainWindow();
}

void GuiApplication::ShowMainWindow(const std::string& activation_token) {
#if !defined(__linux__) || defined(__OHOS__)
  (void)activation_token;
#endif
  if (!ui_) {
    return;
  }
  ui_->main->show();
  ui_->main->window().set_minimized(false);
#if _WIN32
  const HWND window = ui_->main->window().win32_hwnd();
  ConfigureWindowsWindowIcons(window);
  ShowWindow(window, IsIconic(window) ? SW_RESTORE : SW_SHOW);
  SetForegroundWindow(window);
#endif
#if defined(__APPLE__)
  ConfigureMainWindowChrome(ui_->main->window().appkit_view());
  MacActivateWindow(ui_->main->window().appkit_view());
  // A window restored from the tray may only obtain its NSWindow after the
  // callback returns, so let the regular UI tick configure it.
  ui_->main_native_titlebar_attempts = 30;
#elif defined(__linux__) && !defined(__OHOS__)
  // Mapping/unminimizing through Slint is asynchronous. Retry native lookup
  // after the window manager has updated its client list and geometry.
  ui_->main_activation_attempts = 30;
  ui_->main_activation_token = activation_token;
#endif
}

void GuiApplication::InitializeSystemTray() {
#if defined(_WIN32) || defined(__APPLE__) || defined(__linux__)
  if (!ui_) {
    return;
  }
  auto show_window = [this] { ShowMainWindow(); };
  auto hide_window = [this] {
    if (ui_) {
      ui_->main->hide();
    }
  };
  auto open_settings = [this, show_window] {
    if (!ui_) {
      return;
    }
    show_window();
    ui_->main->set_settings_open(true);
  };
  auto exit_app = [this] {
    exit_ = true;
  };
#if _WIN32
  ui_->tray = std::make_unique<WinTray>(
      std::move(show_window), std::move(hide_window),
      std::move(open_settings), std::move(exit_app), LoadSlintTrayIcon(),
      L"medesk", localization_language_index_);
#elif defined(__APPLE__)
  ui_->tray = std::make_unique<MacTray>(
      std::move(show_window), std::move(hide_window), std::move(open_settings),
      std::move(exit_app), "medesk", localization_language_index_);
#elif defined(__OHOS__)
  ui_->tray = std::make_unique<HarmonyTray>(
      std::move(show_window), std::move(hide_window), std::move(open_settings),
      std::move(exit_app), "medesk", localization_language_index_);
#elif (defined(__linux__) && !defined(__OHOS__))
  ui_->tray = std::make_unique<LinuxTray>(
      std::move(show_window), std::move(hide_window),
      std::move(open_settings), std::move(exit_app), "medesk",
      localization_language_index_);
#endif
#endif
}

bool GuiApplication::MinimizeMainWindowToTray() {
  if (!ui_) {
    return false;
  }
#if _WIN32 || defined(__APPLE__)
  if (!ui_->tray) {
    return false;
  }
  ui_->tray->MinimizeToTray();
  return true;
#elif defined(__linux__)
  return ui_->tray && ui_->tray->MinimizeToTray();
#else
  return false;
#endif
}

void GuiApplication::ResetSettingsUi(bool gallery_window) {
  if (!ui_) {
    return;
  }
  auto& main = ui_->Window(gallery_window);
  main->set_language_index(language_button_value_);
  main->set_codec_index(video_encode_format_button_value_);
  main->set_ip_direct_enabled_draft(config_center_->IsIpDirectEnabled());
  main->set_settings_save_error("");
  try {
    bool listen_all = true;
    if (lan_) {
      listen_all = lan_->identity().listen_all();
    } else {
      const auto directory = path_manager_->GetConfigPath() / "lan";
      if (std::filesystem::exists(directory / "identity.json")) {
        lan::Identity identity(directory);
        identity.Load();
        listen_all = identity.listen_all();
      }
    }
    main->set_lan_listen_all(listen_all);
    main->set_lan_listen_all_draft(listen_all);
  } catch (const std::exception& error) {
    main->set_settings_save_error(
        main->global<ui::LanStrings>().invoke_error_message(UiText(error.what())));
  }
  main->set_force_relay_enabled(config_center_->IsForceRelay());
  main->set_self_hosted_enabled(enable_self_hosted_);
#ifdef _WIN32
  // The machine setting can also be changed by the CLI or another admin.
  enable_autostart_ = config_center_->IsEnableAutostart();
#endif
  main->set_autostart_enabled(enable_autostart_);
#if defined(__OHOS__)
  main->set_autostart_system_managed(true);
#endif
  main->set_daemon_enabled(enable_daemon_);
  main->set_save_remote_previews(config_center_->IsSaveRemotePreviews());
  main->set_medesk_resolution(config_center_->GetMedeskResolution());
  main->set_vdd_resolution(config_center_->GetVddResolution());
#ifdef _WIN32
  main->set_vdd_resolution_available(true);
  // One resolution selector drives both the host session preference and the
  // virtual display's pre-provisioned mode. They share the same 0..4 values.
  main->set_medesk_resolution(main->get_vdd_resolution());
#endif
  main->set_medesk_confirm_each_time(config_center_->MedeskConfirmEachTime());
  const auto medesk_language = localization_language_index_;
  main->set_medesk_resolution_label(UiText(medesk_language == 0 ? "被控端分辨率" : "Remote resolution"));
  main->set_vdd_resolution_label(UiText(
      medesk_language == 0 ? "虚拟屏分辨率（被控端）" : "Virtual display resolution (host)"));
  main->set_vdd_follow_label(UiText(
      medesk_language == 0 ? "自动（匹配主屏）" : "Automatic (match primary display)"));
  main->set_medesk_follow_label(UiText(medesk_language == 0 ? "匹配主控主屏" : "Match primary display"));
  main->set_medesk_keep_label(UiText(medesk_language == 0 ? "保持被控端设置" : "Keep remote mode"));
  main->set_medesk_security_label(UiText(medesk_language == 0 ? "安全连接：每次输密码" : "Secure connect: ask for password"));
  main->set_privacy_on_connect_enabled(
      config_center_->IsEnablePrivacyScreen());
  main->set_privacy_local_unlock_allowed(config_center_->IsPrivacyLocalUnlockAllowed());
  main->set_lock_on_disconnect_enabled(config_center_->IsLockOnDisconnect());
  main->set_trusted_devices_only(config_center_->IsTrustedDevicesOnly());
#if defined(_WIN32) || defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
  main->set_privacy_setting_available(true);
  main->set_lock_on_disconnect_available(true);
#else
  main->set_privacy_setting_available(false);
  main->set_lock_on_disconnect_available(false);
#endif
#if defined(__OHOS__)
  // The sandbox default is not the system desktop. Show the actual receive
  // location until a public directory has been selected and authorized.
  main->set_file_save_path(UiText(file_transfer_save_path_buf_[0]
      ? std::string(file_transfer_save_path_buf_)
      : FileReceiver().OutputDir().string()));
#else
  main->set_file_save_path(file_transfer_save_path_buf_);
#endif
  main->set_server_host(signal_server_ip_self_);
  main->set_server_port(signal_server_port_self_);
  main->set_self_host_settings_error("");
}

void GuiApplication::BindMainCallbacks(bool gallery_window) {
  auto* main = ui_->Window(gallery_window).operator->();
  main->on_connection_mode_changed([this, main](bool lan_mode) {
    const auto mode = lan_mode ? ConfigCenter::CONNECTION_MODE::DIRECT_IP
                               : ConfigCenter::CONNECTION_MODE::DEVICE_ID;
    if (config_center_->SetConnectionMode(mode) != 0) {
      LOG_WARN("Could not save connection mode preference");
      main->set_offline_warning(UiText(
          localization::Literal("无法保存连接模式，下次启动可能不会恢复当前模式。", localization_language_index_)));
    }
  });
  main->on_device_group_action(
      [this, main](slint::SharedString action, slint::SharedString value) {
        DeviceGroupAction(std::string(action), std::string(value),
                          false);
      });
  main->on_device_group_save([this, main](slint::SharedString group) {
    return SaveDeviceGroups(std::string(group), false);
  });
  main->on_recent_group_selected([this](int index) {
    if (index == 1) ui_->recent_group_filter = "";
    else if (index >= 2 && index - 2 < int(ui_->recent_filter_groups.size()))
      ui_->recent_group_filter = ui_->recent_filter_groups[index - 2];
    else ui_->recent_group_filter.reset();
    SyncMainWindow();
  });
  main->on_delete_announcement([this](slint::SharedString id,
                                          slint::SharedString revision) {
    const auto parse = [](const slint::SharedString& value)
        -> std::optional<int64_t> {
      const std::string_view text(value.data());
      int64_t number = 0;
      const auto result =
          std::from_chars(text.data(), text.data() + text.size(), number);
      if (result.ec != std::errc{} ||
          result.ptr != text.data() + text.size() || number <= 0)
        return std::nullopt;
      return number;
    };
    const auto announcement_id = parse(id);
    const auto announcement_revision = parse(revision);
    if (!announcement_id || !announcement_revision) return;
    announcements_.Dismiss(*announcement_id, *announcement_revision);
    SyncAnnouncements();
  });
  main->on_refresh_announcements([this] { announcements_.Refresh(); });
  main->on_read_all_announcements([this] {
    announcements_.ReadAll();
    SyncAnnouncements();
  });
  main->on_open_announcement_link([this](slint::SharedString link) {
    const std::string url(link);
    if (announcement_text::IsWebUrl(url)) OpenUrl(url);
  });
  main->on_load_more_announcements([this] {
    announcements_.LoadMore();
    SyncAnnouncements();
  });
  main->on_open_announcement([this](slint::SharedString id,
                                         slint::SharedString revision) {
    const auto snapshot = announcements_.Get();
    for (const auto& item : snapshot.items) {
      if (std::to_string(item["id"].get<int64_t>()) != id.data() ||
          std::to_string(item["revision"].get<int64_t>()) != revision.data())
        continue;
      ui_->announcement_selected_id = id.data();
      ui_->announcement_selected_revision = revision.data();
      ui_->announcement_version = UINT64_MAX;
      announcements_.Read(item["id"], item["revision"]);
      SyncAnnouncements();
      break;
    }
  });
  main->window().on_close_requested([this, main] {
    // Keep the regular connection window running in the tray.
    MinimizeMainWindowToTray();
    return slint::CloseRequestResponse::HideWindow;
  });
  main->on_main_title_drag([this, main](int phase, float x, float y) {
    if (ui_) {
      DragWindow(ui_->main, phase, x, y, ui_->main_drag);
    }
  });
  main->on_minimize_main_window([this, main] {
    if (ui_) {
      main->window().set_minimized(true);
    }
  });
  main->on_close_main_window([this, main] {
    if (!ui_) {
      return;
    }
    MinimizeMainWindowToTray();
    main->hide();
  });
  main->on_copy_local_id([this] {
    if (!SDL_SetClipboardText(client_id_)) {
      LOG_WARN("Copy local id failed: {}", SDL_GetError());
      return false;
    }
    return true;
  });
  main->on_signal_reconnect_requested([this] {
    LOG_INFO("Signal reconnect requested from the status bar");
    if (ForceSignalReconnect() != 0) {
      LOG_WARN("Signal reconnect could not be started");
    }
  });
  main->on_toggle_password_visibility([this, main] {
    show_password_ = !show_password_;
    main->set_password_visible(show_password_);
  });
  main->on_reset_password([this, main](slint::SharedString value) {
    const std::string password(value);
    if (!main->get_lan_mode()) return RequestPasswordChange(password);
    if (!lan::ValidPassword(password)) return false;
    if (!LanAvailable()) return true;  // The initialization error is shown on the main view.
    try {
      lan_error_.clear();
      lan_->SetPassword(password);
      main->set_lan_password_pending(lan_->password_pending());
    } catch (const std::exception& error) {
      lan_error_ = error.what();
    }
    return true;
  });
  main->on_refresh_password([this] {
    const auto password = GenerateRandomPassword(password_saved_);
    if (!password) {
      LOG_ERROR("Could not generate a random password");
      offline_warning_text_ = localization::failed[localization_language_index_];
      show_offline_warning_window_ = true;
      return;
    }
    RequestPasswordChange(*password);
  });
  main->on_lan_select_address([this, main](slint::SharedString address) {
    if (!LanAvailable()) {
      main->set_lan_endpoint_error(UiText(lan_error_.empty() ? "Busy" : lan_error_));
      return false;
    }
    try {
      lan_->identity().SelectAddress(std::string(address));
      const auto port =
          UiText(std::to_string(lan_->PortFor(std::string(address))));
      main->set_lan_listener_ip(address);
      main->set_lan_listener_ipv6(std::string(address).find(':') !=
                                  std::string::npos);
      main->set_lan_listener_port(port);
      main->set_lan_local_port(port);
      main->set_lan_port_dirty(false);
      main->set_lan_endpoint_error("");
      return true;
    } catch (const std::exception& error) {
      main->set_lan_endpoint_error(UiText(error.what()));
      return false;
    }
  });
  main->on_lan_configure([this, main](slint::SharedString address,
                                      slint::SharedString port) {
    if (!LanAvailable()) {
      main->set_lan_endpoint_error(UiText(lan_error_.empty() ? "Busy" : lan_error_));
      return false;
    }
    try {
      const auto port_number = lan::ParsePort(std::string(port));
      lan_->Configure(std::string(address), port_number);
      const auto normalized_port = UiText(std::to_string(port_number));
      main->set_lan_listener_ip(address);
      main->set_lan_listener_ipv6(std::string(address).find(':') !=
                                  std::string::npos);
      main->set_lan_listener_port(normalized_port);
      main->set_lan_local_port(normalized_port);
      main->set_lan_port_dirty(false);
      lan_error_.clear();
      main->set_lan_endpoint_error("");
      return true;
    } catch (const std::exception& error) {
      main->set_lan_endpoint_error(UiText(error.what()));
      return false;
    }
  });
  main->on_lan_reset_password([this] {
    if (LanAvailable()) {
      lan_error_.clear();
      lan_->ResetPassword();
    }
  });
  main->on_lan_copy_text([this](slint::SharedString value) {
    if (!SDL_SetClipboardText(std::string(value).c_str())) {
      lan_error_ = "Cannot copy text";
      return false;
    }
    return true;
  });
  main->on_lan_prepare_connect([this, main](slint::SharedString endpoint) {
    try {
      const auto [address, port] = lan::ParseEndpoint(Trim(std::string(endpoint)), 52889);
      if (!LanAvailable()) return UiText(lan_error_.empty() ? "Busy" : lan_error_);
      main->set_lan_remote_address(UiText(address));
      main->set_lan_remote_port(UiText(std::to_string(port)));
      main->set_lan_retry_after(lan_->RetryAfter(address, port));
      lan_error_.clear();
      main->set_lan_message("");
      return slint::SharedString{};
    } catch (const std::exception& error) {
      return UiText(error.what());
    }
  });
  main->on_lan_cancel_connect([this, main] {
    if (lan_ && lan_connecting_) lan_->Close(lan_connecting_);
    lan_connecting_.reset();
    main->set_lan_connecting(false);
    lan_error_.clear();
    main->set_lan_message("");
  });
  main->on_lan_connect([this, main](slint::SharedString address,
                              slint::SharedString port,
                              slint::SharedString password, bool remember) {
    try {
      ConnectLan(std::string(address), lan::ParsePort(std::string(port)),
                 std::string(password), remember);
    } catch (const std::exception& error) {
      lan_error_ = error.what();
    }
    main->set_lan_connecting(lan_connecting_ != nullptr);
    main->set_lan_message(UiText(lan_error_));
  });
  main->on_lan_saved_password([this, main](slint::SharedString address) {
    // Resolve the password from the endpoint lan-prepare-connect just
    // normalised, never from the raw input: "10.0.0.5:52889" would otherwise
    // turn into "10.0.0.5:52889:52889" and never match what ConnectLan stored.
    std::string ip = std::string(main->get_lan_remote_address());
    unsigned port = 52889;
    try {
      port = lan::ParsePort(std::string(main->get_lan_remote_port()));
      if (ip.empty()) ip = lan::ParseEndpoint(Trim(std::string(address)), port).first;
    } catch (const std::exception&) {
      return slint::SharedString{};
    }
    if (ip.empty()) return slint::SharedString{};
    const auto target = MedeskLanCredentialTarget(ip + ":" + std::to_string(port));
    return slint::SharedString(MedeskReadCredentialAt(target));
  });
  main->on_connect_requested(
      [this](slint::SharedString id) { ConnectFromUi(std::string(id)); });
  main->on_format_remote_id([](slint::SharedString value) {
    return UiText(FormatRemotePeerIdInput(std::string_view(value)));
  });
  main->on_recent_connect(
      [this](slint::SharedString id) { ConnectFromUi(std::string(id)); });
#ifdef _WIN32
  try {
    if (!deskflow_)
      deskflow_ = std::make_unique<DeskflowRuntime>(path_manager_->GetLogPath().parent_path() / "deskflow");
    main->set_deskflow_available(deskflow_->available());
  } catch (const std::exception&) {
    main->set_deskflow_available(false);
  }
  main->on_deskflow_action([this](slint::SharedString action, slint::SharedString id) {
    DeskflowAction(std::string(action), std::string(id));
  });
#endif
  main->on_recent_disconnect([this](slint::SharedString id) {
    const std::string remote_id(id);
    if (auto props = FindRemoteSession(remote_id);
        props && props->connection_status_ == MiniRtcConnectionStatus::MiniRtcConnectionConnected &&
        !props->closing_) {
      CloseStreamTab(props->remote_id_);
      SyncMainWindow();
    }
  });
  main->on_recent_edit_alias(
      [this](slint::SharedString id, slint::SharedString alias) {
        const std::string remote_id(id);
        const std::string trimmed = Trim(std::string(alias));
        if (trimmed.empty()) {
          settings_.EraseRecentConnectionAlias(remote_id);
        } else {
          settings_.SetRecentConnectionAlias(remote_id, trimmed);
        }
        settings_.SaveRecentConnectionAliases();
        reload_recent_connections_ = true;
      });
  main->on_recent_delete([this](slint::SharedString id) {
    const std::string remote_id(id);
    const auto connection = std::find_if(
        recent_connections_.begin(), recent_connections_.end(),
        [&](const auto& entry) { return entry.second.remote_id == remote_id; });
    if (connection != recent_connections_.end()) {
      thumbnail_->DeleteThumbnail(connection->first);
      settings_.EraseRecentConnectionAlias(remote_id);
      settings_.SaveRecentConnectionAliases();
      reload_recent_connections_ = true;
    }
  });
  main->on_browse_save_path([this, main] {
    const char* folder = tinyfd_selectFolderDialog(
        localization::file_transfer_save_path[localization_language_index_]
            .c_str(),
        file_transfer_save_path_buf_[0] ? file_transfer_save_path_buf_
                                        : nullptr);
    if (folder) {
      main->set_file_save_path(folder);
    }
  });
  BindTrustedDeviceCallbacks(gallery_window);
  main->on_save_settings([this, main] {
    return SaveSettingsFromUi(false);
  });
  main->on_cancel_settings([this, main] {
    ResetSettingsUi(false);
  });
#if defined(__OHOS__)
  main->on_refresh_autostart_status([] { RefreshHarmonyAutostartStatus(); });
#endif
  main->on_save_self_hosted_settings([this, main] {
    // Stage the endpoint until the surrounding settings dialog is confirmed.
    return ValidateSelfHostedSettingsFromUi(false);
  });
  main->on_cancel_self_hosted_settings([this, main] {
    main->set_self_host_settings_error("");
    const std::string host = config_center_->GetSignalServerHost();
    main->set_server_host(UiText(host));
    const int signal_port = config_center_->GetSignalServerPort();
    main->set_server_port(signal_port > 0
                                   ? UiText(std::to_string(signal_port))
                                   : slint::SharedString{});
  });
  main->on_cancel_update([this] {
#if CROSSDESK_HAS_UPDATER
    if (updater_ && updater_->busy()) updater_->Cancel();
#endif
  });
  main->on_open_manual_download([this] {
    const auto& latest = update_checker_->latest();
    OpenUrl(latest && !latest->download_url.empty() ? latest->download_url
                                                   : "https://crossdesk.cn");
  });
  main->on_open_download([this, main] {
#if CROSSDESK_HAS_UPDATER
    const auto& latest = update_checker_->latest();
    if (updater_ && updater_->busy()) return;
    if (updater_ && latest && updater_->Available(latest->update_envelope)) {
      main->set_about_open(false);
      main->set_update_open(true);
      main->set_update_confirm_open(true);
      return;
    }
#endif
    main->invoke_open_manual_download();
  });
  main->on_confirm_update([this, main] {
    if (!main->get_update_confirm_open()) return;
    for (const auto& window : {ui_->main})
      window->set_update_confirm_open(false);
#if CROSSDESK_HAS_UPDATER
    const auto& latest = update_checker_->latest();
    if (!updater_ || updater_->busy() || !latest ||
        !updater_->Available(latest->update_envelope)) return;
    updater_->Start(latest->update_envelope);
    // Disable both windows immediately, before the next polling tick.
    for (const auto& window : {ui_->main}) {
      window->set_update_install_busy(updater_->busy());
      window->set_update_install_failed(
          updater_->state() == updater::Controller::State::Failed);
      window->set_update_install_status("");
    }
#endif
  });
  about::Populate(ui_->Window(gallery_window));
  main->on_open_about_link([this](slint::SharedString url) {
    const std::string link(url);
    if (link.starts_with("https://")) OpenUrl(link);
  });
  main->on_open_website([this] { OpenUrl("https://crossdesk.cn"); });
  main->on_open_feedback_github([this, main] {
    if (!OpenUrl("https://github.com/kunkundi/crossdesk/issues/new/choose")) {
      main->set_feedback_succeeded(false);
      main->set_feedback_status(UiText(localization::Literal(
          "无法打开浏览器，请访问 GitHub 项目页面。", localization_language_index_)));
    }
  });
  main->on_export_diagnostic_logs([this] { ExportDiagnosticLogs(); });
  main->on_open_afdian_sponsor([this] {
    OpenUrl("https://afdian.com/a/kunkundi");
  });
  main->on_open_github_sponsor([this] {
    OpenUrl("https://github.com/sponsors/kunkundi");
  });
  main->on_open_kofi_sponsor([this] {
    OpenUrl("https://ko-fi.com/kunkundi");
  });
  main->on_dismiss_sponsorship([this, main] {
    main->set_sponsorship_open(false);
    ui_->sponsorship_prompt_pending = false;
    if (config_center_->SetSponsorshipPromptDismissedVersion(CROSSDESK_VERSION) != 0) {
      LOG_WARN("Could not save sponsorship prompt dismissal");
    }
  });
  main->on_check_for_updates([this] {
    update_checker_->RequestCheck();
    SyncMainWindow();
  });
  main->on_connection_cancel([this] {
    const auto props = FindRemoteSession(ui_->connection_dialog_remote_id);
    if (!props) {
      show_connection_status_window_ = false;
      return;
    }
    CloseStreamTab(props->remote_id_);
    re_enter_remote_id_ = true;
    show_connection_status_window_ = false;
  });
  main->on_connection_acknowledge([this] {
    const auto props = FindRemoteSession(ui_->connection_dialog_remote_id);
    if (props) {
      const MiniRtcConnectionStatus status = props->connection_status_.load();
      if (status == MiniRtcConnectionStatus::MiniRtcConnectionNoSuchTransmissionId ||
          status == MiniRtcConnectionStatus::MiniRtcConnectionRemoteUnavailable) {
        CloseStreamTab(props->remote_id_);
        re_enter_remote_id_ = true;
      }
    }
    show_connection_status_window_ = false;
  });
  main->on_connection_submit_password([this](slint::SharedString value,
                                             bool remember) {
    const auto props = FindRemoteSession(ui_->connection_dialog_remote_id);
    const std::string password(value);
    if (!props || password.empty() || password.size() > 6) {
      return;
    }
    if (!props->connection_auth_.Begin(password)) return;
    std::memset(props->remote_password_, 0, sizeof(props->remote_password_));
    std::memcpy(props->remote_password_, password.data(), password.size());
    // Keep the user's choice. The credential is written only after the host
    // accepts the session, so a mistyped password never replaces a good one.
    props->remember_password_ = remember;
    props->rejoin_ = true;
    need_to_rejoin_ = true;
  });
  main->on_open_permissions([this, main] {
#ifdef __APPLE__
    mac_permission_dialog_dismissed_ = false;
    mac_permission_dialog_requested_ = true;
    show_request_permission_window_ = true;

#endif
  });
  main->on_dismiss_permissions([this] {
#ifdef __APPLE__
    mac_permission_dialog_dismissed_ = true;
    mac_permission_dialog_requested_ = false;
    show_request_permission_window_ = false;
#endif
  });
  main->on_retry_permission_migration([this] {
#ifdef __APPLE__
    StartMacPermissionMigration(true);
#endif
  });
  main->on_request_screen_recording_permission([this] {
#ifdef __APPLE__
    OpenScreenRecordingPreferences();
    mac_screen_recording_permission_requested_ = true;
    RefreshMacPermissionStatus(true);
#endif
  });
  main->on_request_accessibility_permission([this] {
#ifdef __APPLE__
    OpenAccessibilityPreferences();
    mac_accessibility_permission_requested_ = true;
    RefreshMacPermissionStatus(true);
#endif
  });
  main->on_open_portable_service([this] {
#if _WIN32 && CROSSDESK_PORTABLE
    if (portable_service_install_state_.load(std::memory_order_acquire) ==
        PortableServiceInstallState::installing) return;
    JoinPortableWindowsServiceInstallThread();
    portable_service_prompt_checked_ = false;
    CheckPortableWindowsService();
    portable_service_needs_repair_ =
        portable_service_needs_repair_ || portable_service_installed_;
    portable_service_install_state_.store(PortableServiceInstallState::idle,
                                          std::memory_order_release);
    show_portable_service_install_window_ = true;
    ShowMainWindow();
#endif
  });
  main->on_install_portable_service([this, main] {
#if _WIN32 && CROSSDESK_PORTABLE
    portable_service_do_not_remind_ = false;
    main->set_portable_service_do_not_remind(false);

    StartPortableWindowsServiceInstall();
#endif
  });
  main->on_cancel_portable_service([this, main] {
#if _WIN32 && CROSSDESK_PORTABLE
    if (portable_service_install_state_.load(std::memory_order_acquire) ==
        PortableServiceInstallState::installing) {
      return;
    }
    portable_service_do_not_remind_ =
        main->get_portable_service_do_not_remind();
    if (portable_service_do_not_remind_ && !portable_service_needs_repair_) {
      portable_service_prompt_suppressed_ = true;
      config_center_->SetPortableServicePromptSuppressed(true);
      show_portable_service_prompt_suppressed_window_ = true;
    }
    show_portable_service_install_window_ = false;
#endif
  });
  main->on_acknowledge_portable_service([this] {
#if _WIN32 && CROSSDESK_PORTABLE
    show_portable_service_install_window_ = false;
    portable_service_installed_ =
        portable_service_install_state_.load(std::memory_order_acquire) ==
        PortableServiceInstallState::succeeded;
    JoinPortableWindowsServiceInstallThread();
#endif
  });
  main->on_acknowledge_portable_service_suppressed([this] {
#if _WIN32 && CROSSDESK_PORTABLE
    show_portable_service_prompt_suppressed_window_ = false;
#endif
  });
}

void GuiApplication::BindStreamCallbacks() {
  if (!ui_->stream) {
    return;
  }
  auto& stream = *ui_->stream;
  stream->on_dismiss_remote_update([this] {
    if (auto props = SelectedSession()) {
      std::lock_guard lock(props->remote_version_mutex_);
      props->remote_update_dismissed_ = true;
    }
  });
  auto close_stream_sessions = [this] {
    std::vector<std::string> ids;
    {
      std::shared_lock lock(remote_sessions_mutex_);
      for (const auto& [id, _] : remote_sessions_) ids.push_back(id);
    }
    ReleaseControl();
    for (const auto& id : ids) {
      CloseStreamTab(id);
    }
    if (ui_ && ui_->stream) {
      (*ui_->stream)->hide();
    }
  };
  stream->window().on_close_requested([close_stream_sessions] {
    close_stream_sessions();
    return slint::CloseRequestResponse::HideWindow;
  });
  stream->on_stream_title_drag([this](int phase, float x, float y) {
    if (ui_ && ui_->stream) {
      DragWindow(*ui_->stream, phase, x, y, ui_->stream_drag);
    }
  });
  stream->on_minimize_stream_window([this] {
    if (ui_ && ui_->stream) {
      (*ui_->stream)->window().set_minimized(true);
    }
  });
  stream->on_toggle_maximize_stream_window([this] {
    if (!ui_ || !ui_->stream) {
      return;
    }
    auto& stream = *ui_->stream;
    auto& window = stream->window();
    const bool maximize = !window.is_maximized();
    stream->set_window_maximized(maximize);
    window.set_maximized(maximize);
  });
  stream->on_close_stream_window(close_stream_sessions);
  stream->on_select_tab([this](int index) { SelectStreamTab(index); });
  stream->on_reorder_tab([this](int from, float drop_x, float tab_width) {
    ReorderStreamTab(from, drop_x, tab_width);
  });
  stream->on_close_tab([this](slint::SharedString id) {
    CloseStreamTab(std::string(id));
  });
  stream->on_switch_display([this](int index) {
    auto props = SelectedSession();
    if (!props || !props->peer_ || index < 0) return;
    {
      std::lock_guard lock(props->remote_version_mutex_);
      if (index >= static_cast<int>(props->display_info_list_.size())) return;
    }
    props->selected_display_ = index;
    {
      std::lock_guard lock(props->remote_cursor_state_mutex_);
      props->cursor_presentation_ = {};
    }
    RemoteAction action{};
    action.type = ControlType::display_id;
    action.d = index;
    const std::string message = action.to_json();
    MiniRtcSendReliableDataFrame(props->peer_, message.c_str(), message.size(),
                          props->control_data_label_.c_str());
  });
  stream->on_send_shortcut([this](slint::SharedString shortcut) {
    auto props = SelectedSession();
    if (!props || !props->peer_ || !props->control_mouse_ ||
        props->connection_status_.load() != MiniRtcConnectionStatus::MiniRtcConnectionConnected) {
      return;
    }
    const std::string name(shortcut);
    if (name != "Ctrl+Alt+Del" && name != "Win+L") return;
    {
      std::lock_guard lock(props->remote_version_mutex_);
      if (props->remote_platform_ != HostPlatform::Windows) return;
    }
    RemoteAction action{};
    action.type = ControlType::service_command;
    action.c.flag = name == "Ctrl+Alt+Del"
                        ? ServiceCommandFlag::send_sas
                        : ServiceCommandFlag::lock_workstation;
    const std::string message = action.to_json();
    MiniRtcSendReliableDataFrame(props->peer_, message.c_str(), message.size(),
                          props->control_data_label_.c_str());
  });
  const auto send_privacy = [this](bool relock) {
    auto props = SelectedSession();
    if (!props || !props->peer_ || (!relock && !props->control_mouse_) ||
        props->connection_status_.load() != MiniRtcConnectionStatus::MiniRtcConnectionConnected) return;
    RemoteAction action{};
    action.type = ControlType::privacy_command;
    {
      std::lock_guard lock(props->privacy_status_mutex_);
      const auto& status = props->privacy_status_;
      const uint64_t now = SDL_GetTicks();
      const auto controls = GetPrivacyControlState(
          status, props->privacy_status_received_, props->privacy_command_pending_,
          now - props->privacy_status_tick_, now - props->privacy_command_tick_);
      const bool can_lock = props->privacy_status_received_ && status.supported &&
          now - props->privacy_status_tick_ <= 5000 &&
          (!props->privacy_command_pending_ || now - props->privacy_command_tick_ >= 15000);
      if (!props->privacy_desktop_available_ || !(relock ? can_lock : controls.can_toggle)) return;
      action.pc.flag = relock ? PrivacyCommandFlag::lock
          : controls.active ? PrivacyCommandFlag::disable : PrivacyCommandFlag::enable;
      action.pc.block_local_input = true;
      props->privacy_command_pending_ = true;
      props->privacy_command_tick_ = now;
      props->privacy_request_revision_ = status.revision;
    }
    const auto message = action.to_json();
    if (MiniRtcSendReliableDataFrame(props->peer_, message.data(), message.size(),
                              props->control_data_label_.c_str()) != 0) {
      std::lock_guard lock(props->privacy_status_mutex_);
      props->privacy_command_pending_ = false;
      if (!relock) props->privacy_status_received_ = false;
      LOG_WARN("Privacy command send failed");
    }
  };
  stream->on_toggle_privacy([send_privacy] { send_privacy(false); });
  stream->on_lock_privacy([send_privacy] { send_privacy(true); });
  stream->on_dismiss_privacy_unlock([this] {
    if (auto props = SelectedSession()) {
      std::lock_guard lock(props->privacy_status_mutex_);
      props->privacy_unlock_notice_ = false;
    }
  });
  stream->on_toggle_mouse_control([this] {
    auto props = SelectedSession();
    if (!props || !props->connection_established_) {
      return;
    }
    props->control_mouse_ = !props->control_mouse_;
    props->enable_mouse_control_ = props->control_mouse_;
    start_keyboard_capturer_ = props->control_mouse_;
    if (!props->control_mouse_) ReleaseControl();
  });
  stream->on_change_video_settings([this](int quality, int frame_rate_index,
                                          int preference) {
    auto props = SelectedSession();
    if (!props || !props->peer_ ||
        props->connection_status_.load() != MiniRtcConnectionStatus::MiniRtcConnectionConnected)
      return;
    RemoteAction action{};
    action.type = ControlType::video_settings;
    action.vs = {quality, frame_rate_index == 0 ? 30 : 60, preference};
    if (frame_rate_index < 0 || frame_rate_index > 1 ||
        !ValidVideoSettings(action.vs))
      return;
    {
      std::lock_guard lock(props->video_settings_mutex_);
      if (!props->video_settings_supported_) return;
      action.vs.request_id = props->video_settings_.request_id + 1;
      const auto message = action.to_json();
      if (MiniRtcSendReliableDataFrame(props->peer_, message.data(), message.size(),
                                props->control_data_label_.c_str()) != 0)
        return;
      props->video_settings_ = action.vs;
      props->video_settings_pending_ = true;
      props->video_settings_failed_ = false;
      props->video_settings_request_tick_ = SDL_GetTicks();
    }
  });
  stream->on_change_remote_resolution([this](int index) {
    auto props = SelectedSession();
    if (!props || !props->peer_ || props->closing_ || index < 0 ||
        props->connection_status_ != MiniRtcConnectionStatus::MiniRtcConnectionConnected ||
        ui_->resolution_choices.display_id != props->selected_display_ ||
        index >= int(ui_->resolution_choices.modes.size())) return;
    RemoteAction action;
    action.type = ControlType::display_resolution;
    {
      std::lock_guard lock(props->display_resolution_mutex_);
      auto& state = props->display_resolution_;
      const DisplayResolutionChange selection{props->selected_display_,
          ui_->resolution_choices.display_key, ui_->resolution_choices.modes[index]};
      // Explicitly choosing the current mode also establishes a preference.
      if (!state.pending && std::any_of(state.displays.begin(), state.displays.end(),
          [&](const auto& display) {
            return SupportsDisplayResolution(display, selection) &&
                   display.current == selection.resolution;
          })) {
        if (!remote_resolutions_.Remember(props->resolution_preference_key_,
                {selection.display_key, selection.resolution}))
          LOG_WARN("Could not save remote display resolution");
        return;
      }
      if (!state.Begin(selection, SDL_GetTicks())) return;
      action.resolution_change = state.requested;
    }
    const auto message = action.to_json();
    if (MiniRtcSendReliableDataFrame(props->peer_, message.data(), message.size(),
                                    props->control_data_label_.c_str()) != 0) {
      std::lock_guard lock(props->display_resolution_mutex_);
      if (props->display_resolution_.requested.request_id == action.resolution_change.request_id) {
        props->display_resolution_.pending = false;
        props->display_resolution_.failed = true;
      }
    }
  });
  stream->on_toggle_audio([this] {
    auto props = SelectedSession();
    if (!props || !props->connection_established_) {
      return;
    }
    if (props->audio_capture_button_pressed_)
      MuteRemoteAudio(props);
    else
      UnmuteRemoteAudio(props);
    SyncAudioPlayback();
  });
  stream->on_select_file([this] {
    if (auto props = SelectedSession()) OpenFileManager(props->remote_id_);
  });
  stream->on_can_drop_file(
      [](const slint::DataTransfer& data) { return data.has_plain_text(); });
  stream->on_file_dropped([this](const slint::DataTransfer& data) {
    const auto text = data.plain_text();
    auto props = SelectedSession();
    if (!text || !props) {
      return;
    }
    const std::string path = DecodeDroppedPath(std::string(*text));
    if (!path.empty()) {
      transfers_.ProcessSelectedFile(path, props, props->file_label_,
                                     props->remote_id_);
    }
  });
  stream->on_toggle_stats([this] {
    if (auto props = SelectedSession()) {
      props->net_traffic_stats_button_pressed_ =
          !props->net_traffic_stats_button_pressed_;
    }
  });
  stream->on_toggle_fullscreen([this] {
    auto& stream = *ui_->stream;
#if defined(__APPLE__)
    const bool enter_fullscreen = !IsStreamWindowFullscreen();
    // Update Slint's fullscreen layout before AppKit applies the new frame so
    // the first fullscreen draw cannot briefly contain the windowed tab strip.
    stream->set_fullscreen_enabled(enter_fullscreen);
    if (!SetStreamWindowFullscreen(enter_fullscreen)) {
      stream->set_fullscreen_enabled(!enter_fullscreen);
      return;
    }
#else
    auto& window = stream->window();
    const bool enter_fullscreen = !window.is_fullscreen();
#endif
    fullscreen_button_pressed_ = enter_fullscreen;

#if defined(__APPLE__)
    video_frame_dirty_.store(true, std::memory_order_release);
#else
    stream->set_fullscreen_enabled(enter_fullscreen);
    window.request_redraw();
    window.set_fullscreen(enter_fullscreen);
#endif
  });
  stream->on_disconnect([this] {
    if (auto props = SelectedSession()) {
      CloseStreamTab(props->remote_id_);
    }
  });
  stream->on_pointer_input([this](slint::PointerEventButton button,
                                  slint::PointerEventKind kind, float x,
                                  float y) {
    SendPointerInput(static_cast<int>(button), static_cast<int>(kind), x, y);
  });
  stream->on_scroll_input([this](float dx, float dy, float x, float y) {
    SendScrollInput(dx, dy, x, y);
  });
  stream->on_key_input([this](slint::SharedString text, bool pressed,
                              bool control, bool alt, bool shift, bool meta) {
    SendKeyInput(std::string(text), pressed, control, alt, shift, meta);
  });
  stream->on_keyboard_focus_changed([this](bool focused) {
    SetStreamKeyboardFocus(focused);
  });
}

void GuiApplication::BindServerCallbacks() {
  if (!ui_->server) {
    return;
  }
  auto& server = *ui_->server;
  auto& bar = *ui_->server_bar;
  bar->on_title_drag([this](int phase, float, float) {
    auto& drag = ui_->server_drag;
    if (phase == 1) {
      ui_->server_drag_moved = false;
      (*ui_->server_bar)->set_dragged(false);
      drag.active = CanUseGlobalPointerPosition() &&
          drag.ReadGlobalPointer(&drag.pointer_start_x, &drag.pointer_start_y);
      ui_->server_drag_anchor = ui_->server_anchor;
    } else if (phase == 0) {
      PositionServerWindows();
      drag.active = false;
    }
  });
  bar->on_toggle_panel([this] {
    SetServerPanelExpanded(server_window_collapsed_);
  });
  bar->on_move_anchor([this](float delta) {
    ui_->server_anchor = std::clamp(ui_->server_anchor + delta, 0.0f, 1.0f);
    PositionServerWindows();
  });
  const auto dismiss = [this] { SetServerPanelExpanded(false); };
  bar->on_dismiss_panel(dismiss);
  server->on_dismiss_panel(dismiss);
  server->window().on_close_requested([dismiss] {
    dismiss();
    return slint::CloseRequestResponse::KeepWindowShown;
  });
  bar->window().on_close_requested([dismiss] {
    dismiss();
    return slint::CloseRequestResponse::KeepWindowShown;
  });
  server->on_controller_selected([this](int index) {
    if (index < 0 || index >= static_cast<int>(ui_->controller_ids.size())) {
      return;
    }
    selected_server_remote_id_ = ui_->controller_ids[index];
  });
  server->on_select_file([this] {
    if (!selected_server_remote_id_.empty()) OpenFileManager(selected_server_remote_id_);
  });
  server->on_disconnect_controller([this](slint::SharedString id) {
    CloseServerController(std::string(id));
  });
  server->on_disconnect_all([this] {
    // Work from the confirmed UI snapshot; a later arrival is a new session.
    const auto ids = ui_->controller_ids;
    for (const auto& id : ids) CloseServerController(id);
  });
}

void GuiApplication::Tick() {
#if _WIN32
  if (ui_) {
    ui_->session_end.Start();  // Retry a transient native-window creation failure.
    if (ui_->session_end.Ending()) exit_ = true;
  }
#endif
  if (exit_) {
    BeginShutdown();
    if (ShutdownDrained()) {
#if defined(_WIN32)
      KeepSystemAwake(false);
#endif
      slint::quit_event_loop();
    }
    return;
  }
  PollDiagnosticExport();
#ifdef _WIN32
  TickLocalHost();
#endif
  TickLan();
  TickControllerTrust();
#if defined(_WIN32)
  // Hold the system awake for the whole session, including the lock screen.
  KeepSystemAwake(RemoteDesktopBusy());
#endif
  if (LanAvailable()) {
    const auto address = lan_->identity().settings().value("address", "");
    ui_->main->set_lan_listen_all(lan_->identity().listen_all());
    ui_->main->set_lan_password_pending(lan_->password_pending());
    ui_->main->set_lan_listening(lan_->listening());
    if (lan_connecting_ && lan_connecting_->authorized) {
      ui_->main->set_lan_open(false);
      lan_connecting_.reset();
    } else if (lan_connecting_ && lan_connecting_->closing) {
      lan_connecting_.reset();
    }
    ui_->main->set_lan_connecting(lan_connecting_ != nullptr);
    int retry_after = 0;
    if (ui_->main->get_lan_open()) {
      try {
        retry_after = lan_->RetryAfter(
            std::string(ui_->main->get_lan_remote_address()),
            lan::ParsePort(std::string(ui_->main->get_lan_remote_port())));
      } catch (const std::exception&) {
        // An incomplete address has no cooldown; input validation handles it.
      }
    }
    ui_->main->set_lan_retry_after(retry_after);
    if (auto password = lan_->TakeNewPassword(); !password.empty())
      ui_->main->set_lan_new_password(UiText(password));
    const auto& available_interfaces = lan_->interfaces();
    const auto previous = ui_->main->get_lan_interfaces();
    bool changed = !previous || previous->row_count() != available_interfaces.size();
    for (size_t i = 0; !changed && i < available_interfaces.size(); ++i)
      changed = std::string_view(previous->row_data(i).value()) !=
                available_interfaces[i].address;
    if (changed) {
      std::vector<slint::SharedString> addresses;
      addresses.reserve(available_interfaces.size());
      std::vector<slint::SharedString> labels;
      labels.reserve(available_interfaces.size());
      for (const auto& network_interface : available_interfaces) {
        const auto& ip = network_interface.address;
        addresses.push_back(UiText(ip));
        labels.push_back(
            UiText(ip.find(':') == std::string::npos ? ip : "[" + ip + "]"));
      }
      ui_->main->set_lan_interface_labels(
          std::make_shared<slint::VectorModel<slint::SharedString>>(
              std::move(labels)));
      ui_->main->set_lan_interfaces(
          std::make_shared<slint::VectorModel<slint::SharedString>>(std::move(addresses)));
    }
    // Keep the current displayed address while it remains available, including
    // when a previously missing preferred address returns during a port edit.
    const auto previous_address = std::string(ui_->main->get_lan_listener_ip());
    auto display_address = previous_address.empty() ? address : previous_address;
    int interface_index = -1;
    for (size_t i = 0; i < available_interfaces.size(); ++i)
      if (available_interfaces[i].address == display_address) {
        interface_index = static_cast<int>(i);
        break;
      }
    if (interface_index < 0) {
      interface_index = available_interfaces.empty() ? -1 : 0;
      display_address = interface_index == 0
          ? available_interfaces.front().address : "";
    }
    const auto port =
        UiText(std::to_string(lan_->PortFor(display_address)));
    if (previous_address != display_address) {
      // A disappearing address must not transfer its unfinished port edit to
      // another interface. Explicit selection commits the old edit first.
      if (!previous_address.empty() && ui_->main->get_lan_port_dirty()) {
        ui_->main->set_lan_access_warning_endpoint(UiText(previous_address));
        ui_->main->set_lan_access_warning("Selected LAN interface is unavailable");
      }
      ui_->main->set_lan_port_dirty(false);
      ui_->main->set_lan_endpoint_error("");
      ui_->main->set_lan_local_port(port);
    }
    ui_->main->set_lan_listener_ip(UiText(display_address));
    ui_->main->set_lan_listener_ipv6(display_address.find(':') !=
                                     std::string::npos);
    ui_->main->set_lan_listener_port(port);
    ui_->main->set_lan_interface_index(interface_index);
    ui_->main->set_lan_interface_draft_index(interface_index);
    if (!ui_->main->get_lan_port_editing() && !ui_->main->get_lan_port_dirty())
      ui_->main->set_lan_local_port(port);
    ui_->main->set_lan_listener_error(UiText(
        display_address.empty() && !lan_->identity().listen_all()
                                ? "Selected LAN interface is unavailable"
                                : lan_->ListenerError(display_address)));
    // Show failures one address at a time, without interrupting edits or another
    // dialog. A working listener must not clear another address's error.
    if (ui_->main->get_lan_mode() && ui_->main->get_can_show_sponsorship() &&
        !ui_->main->get_lan_port_editing() && !ui_->main->get_lan_port_dirty()) {
      if (auto issue = lan_->TakeListenerWarning()) {
        ui_->main->set_lan_access_warning_endpoint(
            UiText(lan::FormatEndpoint(issue->address, issue->port)));
        ui_->main->set_lan_access_warning(UiText(issue->error));
      }
    }
  }
  const auto lan_message = lan_error_.rfind("ConnectionFailed", 0) == 0
                               ? std::string("ConnectionFailed")
                               : lan_error_;
  ui_->main->set_lan_message(UiText(lan_message));
  // medesk uses no upstream CrossDesk release channel.
  HandleSessionCleanup();
  HandlePasswordChangeResult();
  HandleCredentialRecovery();
  if (!peer_) {
    signal_connection_indicator_.Reset();
    CreateConnectionPeer();
  }
#if defined(__linux__) && !defined(__OHOS__)
  HeadlessConsole::Instance().Poll(
      signal_connected_.load(),
      [this](const std::string& password) { RequestPasswordChange(password); },
      [this] {
        const auto password = GenerateRandomPassword(password_saved_);
        if (password) RequestPasswordChange(*password);
        else HeadlessConsole::Instance().NotifyKey("console_random_failed");
      },
      [this] { exit_ = true; });
#endif

  SDL_Event event;
#if defined(__APPLE__)
  // Slint's winit backend owns the macOS AppKit event loop. SDL_PollEvent()
  // implicitly pumps Cocoa events, so calling it from this Slint timer would
  // re-enter winit's event handler and abort the process. Only drain events
  // that are already in SDL's queue; clipboard changes are polled below and
  // tray/window actions use direct Slint callbacks on macOS.
  while (SDL_PeepEvents(&event, 1, SDL_GETEVENT, SDL_EVENT_FIRST,
                        SDL_EVENT_LAST) > 0) {
#else
  while (SDL_PollEvent(&event)) {
#endif
    if (event.type == SDL_EVENT_QUIT) {
      exit_ = true;
    } else if (event.type == SDL_EVENT_CLIPBOARD_UPDATE) {
      clipboard_.HandleLocalUpdate();
    }
  }
  clipboard_.ApplyPendingRemoteText();
  ProcessAutomationRequests();
#ifndef __OHOS__
  std::string activation_token;
  bool activation_requested =
      ui_->activation_receiver && ui_->activation_receiver->TakeRequest(&activation_token);
#ifdef __APPLE__
  if (ui_->tray && ui_->tray->TakeReopenRequest()) activation_requested = true;
#endif
  if (activation_requested) ShowMainWindow(activation_token);
#endif
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
  if (ui_->main_activation_attempts > 0) {
    --ui_->main_activation_attempts;
    const auto& window = ui_->main->window();
    if (window.wayland_surface()) {
      if (platform::ActivateWaylandWindow(window.wayland_display(),
              window.wayland_surface(), ui_->main_activation_token))
        ui_->main_activation_attempts = 0;
    } else {
      if (!ui_->x11_focus_display) ui_->x11_focus_display = XOpenDisplay(nullptr);
      if (X11ActivateWindow(ui_->x11_focus_display, window, false))
        ui_->main_activation_attempts = 0;
    }
    if (ui_->main_activation_attempts == 0) ui_->main_activation_token.clear();
  }
  if (ui_->tray) {
    ui_->tray->ProcessEvents();
  }
#endif
  const auto now = std::chrono::steady_clock::now();
  if (now - ui_->last_clipboard_poll >= 250ms) {
    clipboard_.HandleLocalUpdate();
    ui_->last_clipboard_poll = now;
  }

  if (need_to_rejoin_ && now - last_rejoin_check_time_ >= 1s) {
    last_rejoin_check_time_ = now;
    HandlePendingRejoins();
  }

  const bool was_reloading_recent_connections = reload_recent_connections_;
  HandleRecentConnections();
  if (was_reloading_recent_connections && !reload_recent_connections_) {
    ui_->recent_model_signature.clear();
    ui_->recent_preview_images.clear();
  }
  HandleConnectionStatusChange();
#ifdef _WIN32
  TickDeskflowPairing();
  TickDeskflow();
#endif
  HandlePendingPresenceProbe();
  HandlePresenceProbeTimeout();
  HandlePrivacy();
  if (privacy_settings_changed_) {
    for (const auto& window : {ui_->main})
      window->set_privacy_local_unlock_allowed(config_center_->IsPrivacyLocalUnlockAllowed());
    privacy_settings_changed_ = false;
  }
  HandleScreenLock();
  HandleWindowsServiceIntegration();
#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
  SyncXWaylandWindowActivation();
#else
  SyncStreamKeyboardFocus();
#endif
  devices_.UpdateInteractions();
  ShareLocalCursorState();

  CloseRemoteClosedTabs();
  UpdateLocalization();
  SyncMainWindow();
  SyncAudioPlayback();
  SyncWindowGeometry(false);
  SyncConnectionDialog();
  SyncPlatformDialogs();
  // Wait for startup notices and user interactions to finish. Once shown,
  // never reopen it during this run, even if saving the dismissal fails.
  if (ui_->sponsorship_prompt_pending &&
      ui_->main->window().is_visible() &&
      !ui_->main->window().is_minimized() &&
      ui_->main->get_can_show_sponsorship() &&
      !ui_->file_dialog_open && !HasActiveSession()) {
    ui_->sponsorship_prompt_pending = false;
    ui_->main->set_sponsorship_open(true);
  }
  SyncStreamWindow();
  SyncServerWindow();
  SyncTrustedDevices();
  for (auto it = ui_->file_browsers.begin(); it != ui_->file_browsers.end();) {
    if (!it->second->Tick()) it = ui_->file_browsers.erase(it);
    else {
      if (it->second->Visible())
        it->second->SetPeerName(FileManagerPeerName(it->first));
      ++it;
    }
  }
  SyncFileTransferNotifications();
#if defined(__APPLE__)
  // Native hide/show may complete after its callback. Re-evaluate after all
  // session windows have been synchronized, including the last session close.
  if (ui_->tray) ui_->tray->SyncDockVisibility();
#endif
}

void GuiApplication::PollUpdateCheck() {
#if CROSSDESK_HAS_UPDATER
  if (updater_) {
    // The event loop is running and initialization has completed.
    static bool startup_confirmed = false;
    if (!startup_confirmed) {
      updater_->ConfirmStartup();
      startup_confirmed = true;
    }
    if (updater_->Poll()) {
      exit_ = true;
      return;
    }
    const auto& latest = update_checker_->latest();
    const bool can_install = latest && updater_->Available(latest->update_envelope);
    const bool failed = updater_->state() == updater::Controller::State::Failed;
    const int language = localization::detail::ClampLanguageIndex(localization_language_index_);
    std::string status;
    if (updater_->busy()) {
      status = localization::update_preparing[language];
      if (updater_->state() == updater::Controller::State::Downloading)
        status += " " + std::to_string(updater_->progress()) + "%";
    } else if (failed) {
      status = (can_install ? localization::update_install_failed[language]
                            : localization::update_install_failed_manual[language]) +
               "\n" + updater_->error();
    }
    for (const auto& main : {ui_->main}) {
      main->set_update_install_available(can_install);
      main->set_update_install_busy(updater_->busy());
      main->set_update_install_failed(failed);
      main->set_update_install_status(UiText(status));
    }
  }
#endif
  // The first tick runs after show()/event-loop startup. Poll never waits for
  // networking and all application/model changes remain on this UI thread.
  if (!update_checker_->Poll() ||
      update_checker_->status() == UpdateChecker::Status::Failed) {
    return;
  }
  const auto& info = *update_checker_->latest();
  latest_version_ = "v" + info.version;
  release_name_ = info.release_name;
  release_notes_ = info.release_notes;
  release_date_ = info.release_date;
  update_available_ = update_checker_->update_available();
  std::vector<ui::ReleaseNoteBlock> blocks;
  for (const auto& parsed : release_notes_text::Parse(release_notes_)) {
    ui::ReleaseNoteBlock block;
    block.content = parsed.content;
    block.section_gap = parsed.section_gap;
    blocks.push_back(std::move(block));
  }
  ui_->release_note_blocks_model->set_vector(std::move(blocks));
}

void GuiApplication::ShareLocalCursorState() {
  constexpr auto kCursorEchoSuppressionInterval = 300ms;
  constexpr auto kCursorStateHeartbeatInterval = 500ms;
  constexpr auto kCursorPositionShareInterval = 16ms;
  constexpr float kCursorPositionEpsilon = 0.00005f;

  std::vector<std::string> connected_controllers;
  {
    std::shared_lock lock(connection_status_mutex_);
    connected_controllers.reserve(connection_status_.size());
    for (const auto& [remote_id, status] : connection_status_) {
      if (managed_host_frontend_ && remote_id.rfind("lan/", 0) != 0) continue;
      if (status == MiniRtcConnectionStatus::MiniRtcConnectionConnected) {
        connected_controllers.push_back(remote_id);
      }
    }
  }
  if (!is_server_mode_ || connected_controllers.empty()) {
    cursor_delivery_states_.clear();
    return;
  }

  CursorState sampled{};
  const bool sample_ok = cursor_state_provider_.Sample(
      devices_.display_info_list(), selected_display_, &sampled);
  if (!sample_ok) {
    sampled.render_mode = CursorRenderMode::unknown;
    if (sampled.hidden_reason == CursorHiddenReason::unspecified) {
      sampled.hidden_reason = CursorHiddenReason::sampling_failed;
    }
  } else if (sampled.render_mode == CursorRenderMode::legacy) {
    // Providers without platform-specific presentation metadata only need to
    // sample visible/shape; normalize that common case once for every peer.
    sampled.render_mode = sampled.visible ? CursorRenderMode::separate
                                          : CursorRenderMode::hidden;
    sampled.hidden_reason = sampled.visible ? CursorHiddenReason::unspecified
                                            : CursorHiddenReason::system_hidden;
  }

  const auto now = std::chrono::steady_clock::now();

  std::unordered_map<std::string, std::chrono::steady_clock::time_point>
      last_input_times;
  {
    std::lock_guard lock(remote_pointer_input_mutex_);
    for (const auto& remote_id : connected_controllers) {
      const auto input_it = last_remote_pointer_input_time_.find(remote_id);
      if (input_it != last_remote_pointer_input_time_.end()) {
        last_input_times.emplace(remote_id, input_it->second);
      }
    }
  }

  std::unordered_set<std::string> connected_ids(connected_controllers.begin(),
                                                connected_controllers.end());
  std::erase_if(cursor_delivery_states_, [&](const auto& entry) {
    return connected_ids.find(entry.first) == connected_ids.end();
  });

  struct CursorRecipient {
    std::string remote_id;
    bool include_position = true;
  };
  std::vector<CursorRecipient> recipients;
  for (const auto& remote_id : connected_controllers) {
    auto& delivery = cursor_delivery_states_[remote_id];
    const auto input_it = last_input_times.find(remote_id);
    const bool suppress_position =
        input_it != last_input_times.end() &&
        now - input_it->second < kCursorEchoSuppressionInterval;
    delivery.feedback_pending =
        delivery.feedback_pending || suppress_position;

    const CursorState& previous = delivery.last_sent;
    const bool shape_changed =
        !delivery.has_sent || sampled.render_mode != previous.render_mode ||
        sampled.hidden_reason != previous.hidden_reason ||
        (sample_ok &&
         (sampled.visible != previous.visible || sampled.shape != previous.shape ||
          std::abs(sampled.visual_offset_x - previous.visual_offset_x) >
              kCursorPositionEpsilon ||
          std::abs(sampled.visual_offset_y - previous.visual_offset_y) >
              kCursorPositionEpsilon));
    // Preserve sub-point cursor motion. At 10x client zoom, the old roughly
    // one-logical-pixel threshold became several visible phone points.
    const bool position_changed =
        sample_ok &&
        (!delivery.has_sent || sampled.position_valid != previous.position_valid ||
         sampled.display_id != previous.display_id ||
         (sampled.position_valid && previous.position_valid &&
          (std::abs(sampled.x - previous.x) > kCursorPositionEpsilon ||
           std::abs(sampled.y - previous.y) > kCursorPositionEpsilon)));
    const bool position_update_due =
        position_changed &&
        (delivery.last_sent_time.time_since_epoch().count() == 0 ||
         now - delivery.last_sent_time >= kCursorPositionShareInterval);
    const bool heartbeat_due =
        delivery.last_sent_time.time_since_epoch().count() == 0 ||
        now - delivery.last_sent_time >= kCursorStateHeartbeatInterval;
    // Position feedback waits for a good sample and the echo-suppression
    // interval. Appearance changes and heartbeats are independent of both.
    const bool include_position = sample_ok && !suppress_position;
    if (shape_changed || heartbeat_due ||
        (include_position && (delivery.feedback_pending || position_update_due))) {
      recipients.push_back({remote_id, include_position});
    }
  }
  if (recipients.empty()) return;

  sampled.seq = ++cursor_state_sequence_;
  for (const auto& recipient : recipients) {
    auto& delivery = cursor_delivery_states_[recipient.remote_id];
    CursorState outgoing = sampled;
    if (!sample_ok) {
      // Explicitly report unknown to new receivers, but retain the last
      // presentation for peers that only understand visible/shape.
      outgoing = delivery.has_sent ? delivery.last_sent : CursorState{};
      if (!delivery.has_sent) {
        outgoing.visible = true;
        outgoing.shape = RemoteCursorShape::default_cursor;
      }
      outgoing.seq = sampled.seq;
      outgoing.render_mode = sampled.render_mode;
      outgoing.hidden_reason = sampled.hidden_reason;
    }
    outgoing.position_update = recipient.include_position;
    if (!recipient.include_position) {
      // Keep legacy receivers at their last acknowledged position as well.
      // New receivers honor position_update=false and leave their optimistic
      // local position untouched.
      outgoing.position_valid =
          delivery.has_sent && delivery.last_sent.position_valid;
      outgoing.x = delivery.has_sent ? delivery.last_sent.x : 0.5f;
      outgoing.y = delivery.has_sent ? delivery.last_sent.y : 0.5f;
      outgoing.display_id = delivery.has_sent
                                ? delivery.last_sent.display_id
                                : -1;
    }

    RemoteAction action{};
    action.type = ControlType::cursor_state;
    action.cs = outgoing;
    const std::string message = action.to_json();
    const int result = SendControllerData(recipient.remote_id, message.c_str(),
                                          message.size(), mouse_label_.c_str());
    if (result != 0) {
      LOG_WARN("Send cursor state failed, ret={}", result);
      continue;
    }

    if (!delivery.has_sent ||
        delivery.last_sent.render_mode != outgoing.render_mode ||
        delivery.last_sent.hidden_reason != outgoing.hidden_reason) {
      LOG_INFO("Send cursor presentation: mode={}, reason={}",
               static_cast<int>(outgoing.render_mode),
               static_cast<int>(outgoing.hidden_reason));
    }
    delivery.last_sent = outgoing;
    delivery.has_sent = true;
    if (recipient.include_position) {
      delivery.feedback_pending = false;
    }
    delivery.last_sent_time = now;
  }
}

bool GuiApplication::RequestPasswordChange(const std::string &password) {
#ifdef _WIN32
  if (managed_host_frontend_) {
    if (password.size() != 6 || password.find_first_not_of(
        "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz") != std::string::npos)
      return false;
    if (!SendLocalHostCommand({{"op", "password"}, {"password", password}})) {
      offline_warning_text_ = localization::signal_disconnected[localization_language_index_];
      show_offline_warning_window_ = true;
    }
    return true;
  }
#endif
  const auto notify = [](const std::string& message) {
#if defined(__linux__) && !defined(__OHOS__)
    HeadlessConsole::Instance().NotifyKey(message.c_str());
#else
    (void)message;
#endif
  };
  if (password.size() != 6 ||
      password.find_first_not_of("0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz") !=
          std::string::npos) {
    notify("console_password_invalid");
    return false;
  }

  if (!peer_ || !signal_connected_) {
    offline_warning_text_ =
        localization::signal_disconnected[localization_language_index_];
    show_offline_warning_window_ = true;
    notify("console_password_offline");
    return true;
  }

  std::string request_id;
  {
    std::lock_guard<std::mutex> lock(password_change_mutex_);
    if (password_change_pending_) {
      notify("console_password_pending");
      return true;
    }
    request_id =
        CreatePasswordChangeRequestId(++next_password_change_request_id_);
    password_change_pending_ = true;
    password_change_result_ready_ = false;
    password_change_succeeded_ = false;
    password_change_result_uncertain_ = false;
    password_change_recovery_ = false;
    password_change_requested_at_ = std::chrono::steady_clock::now();
    pending_password_change_request_id_ = request_id;
    pending_local_password_ = password;
    password_change_error_.clear();
  }

  const bool self_hosted = config_center_->IsSelfHosted();
  const std::string server_host =
      self_hosted ? config_center_->GetSignalServerHost()
                  : config_center_->GetDefaultServerHost();
  const int server_port =
      self_hosted ? config_center_->GetSignalServerPort()
                  : config_center_->GetDefaultSignalServerPort();
  const std::string pending_identity = std::string(client_id_) + "@" + password;
  if (!settings_.StagePendingPasswordChange(
          pending_identity, self_hosted, server_host, server_port, request_id)) {
    std::lock_guard<std::mutex> lock(password_change_mutex_);
    password_change_pending_ = false;
    pending_password_change_request_id_.clear();
    pending_local_password_.clear();
    password_change_error_.clear();
    offline_warning_text_ = localization::failed[localization_language_index_];
    show_offline_warning_window_ = true;
    LOG_ERROR("Could not durably stage password change");
    notify("console_password_stage_failed");
    return true;
  }

  const nlohmann::json request = {{"type", "change_password"},
                                {"request_id", request_id},
                                {"new_password", password}};
  const std::string message = request.dump();
  if (PeerSendSignalMessage(peer_, message.data(), message.size()) != 0) {
    {
      std::lock_guard<std::mutex> lock(password_change_mutex_);
      password_change_pending_ = false;
      pending_password_change_request_id_.clear();
      pending_local_password_.clear();
      offline_warning_text_ =
          localization::signal_disconnected[localization_language_index_];
      show_offline_warning_window_ = true;
    }
    if (!settings_.ClearPendingPasswordChange()) {
      LOG_WARN("Could not clear unsent pending password change");
    }
    notify("console_password_send_failed");
  } else {
    notify("console_password_submitted");
  }
  return true;
}

void GuiApplication::HandlePasswordChangeResult() {
  if (managed_host_frontend_) return;
  bool succeeded = false;
  bool uncertain = false;
  std::string error;

  {
    std::lock_guard<std::mutex> lock(password_change_mutex_);
    if (password_change_pending_ && !password_change_result_ready_ &&
        std::chrono::steady_clock::now() - password_change_requested_at_ >=
            std::chrono::seconds(10)) {
      password_change_result_ready_ = true;
      password_change_succeeded_ = false;
      password_change_result_uncertain_ = true;
      password_change_error_ = "Server did not respond";
    }

    if (!password_change_result_ready_) {
      return;
    }

    succeeded = password_change_succeeded_;
    uncertain = password_change_result_uncertain_;
    error = password_change_error_;
    password_change_pending_ = false;
    password_change_result_ready_ = false;
    password_change_succeeded_ = false;
    password_change_result_uncertain_ = false;
    password_change_recovery_ = false;
    pending_password_change_request_id_.clear();
    pending_local_password_.clear();
    password_change_error_.clear();
  }

  if (!succeeded) {
#if defined(__linux__) && !defined(__OHOS__)
    HeadlessConsole::Instance().NotifyKey(
        uncertain ? "console_password_uncertain" : "console_password_rejected");
#endif
    if (uncertain) {
      LOG_WARN("Password change outcome is unknown; re-authenticating");
    } else {
      LOG_WARN("Password change failed");
      if (!settings_.ClearPendingPasswordChange()) {
        LOG_WARN("Could not clear rejected pending password change");
      }
    }
    offline_warning_text_ = localization::failed[localization_language_index_];
    if (!error.empty()) {
      offline_warning_text_ += ": " + error;
    }
    show_offline_warning_window_ = true;
    if (uncertain && peer_) {
      CloseConnectionPeer();
    }
    return;
  }

  if (!settings_.PromotePendingPasswordChange()) {
    // The pending credential was persisted before the request was sent, so it
    // remains sufficient for recovery even when promotion cannot be written.
    LOG_WARN("Password changed on server; pending recovery record retained");
  }

  LOG_INFO("Password changed successfully");
#if defined(__linux__) && !defined(__OHOS__)
  HeadlessConsole::Instance().NotifyKey("console_password_confirmed");
#endif
  if (peer_) {
    CloseConnectionPeer();
  }
}

void GuiApplication::HandleCredentialRecovery() {
  if (managed_host_frontend_) return;
  CredentialRecoveryAction action;
  {
    std::lock_guard<std::mutex> lock(password_change_mutex_);
    action = std::exchange(credential_recovery_action_, CredentialRecoveryAction::Idle);
    if (action == CredentialRecoveryAction::RetryActive) {
      credential_recovery_attempt_pending_ = false;
    }
  }

  if (action == CredentialRecoveryAction::ResumePending) {
    // Key authentication proves device ownership, not which password committed.
    // Replay the durable request and promote only its successful server reply.
    const bool self_hosted = config_center_->IsSelfHosted();
    std::string request_id;
    const auto identity = settings_.PendingPasswordChangeIdentity(self_hosted,
        self_hosted ? config_center_->GetSignalServerHost() : config_center_->GetDefaultServerHost(),
        self_hosted ? config_center_->GetSignalServerPort() : config_center_->GetDefaultSignalServerPort(),
        &request_id);
    const auto at = identity.find('@');
    if (!peer_ || !signal_connected_ || at == std::string::npos || request_id.empty() ||
        identity.substr(0, at) != client_id_) return;
    const auto password = identity.substr(at + 1);
    {
      std::lock_guard lock(password_change_mutex_);
      if (password_change_pending_) return;
      password_change_pending_ = true;
      password_change_result_ready_ = false;
      password_change_succeeded_ = false;
      password_change_result_uncertain_ = false;
      password_change_recovery_ = true;
      password_change_requested_at_ = std::chrono::steady_clock::now();
      pending_password_change_request_id_ = request_id;
      pending_local_password_ = password;
      password_change_error_.clear();
    }
    const auto message = nlohmann::json{{"type", "change_password"},
        {"request_id", request_id}, {"new_password", password}}.dump();
    if (PeerSendSignalMessage(peer_, message.data(), message.size()) != 0) {
      std::lock_guard lock(password_change_mutex_);
      password_change_result_ready_ = true;
      password_change_result_uncertain_ = true;
      password_change_error_ = "Password recovery connection unavailable";
    }
    return;
  }

  if (action == CredentialRecoveryAction::RetryActive) {
    LOG_INFO("Pending credential was not accepted; retrying active credential");
    if (peer_) {
      CloseConnectionPeer();
    }
    return;
  }

  if (action == CredentialRecoveryAction::PromotePending) {
#if defined(__linux__) && !defined(__OHOS__)
    HeadlessConsole::Instance().NotifyKey("console_password_recovered");
#endif
    if (!settings_.PromotePendingPasswordChange()) {
      LOG_WARN("Recovered credential is active but promotion remains pending");
    } else {
      LOG_INFO("Recovered password change with pending credential");
    }
  } else if (action == CredentialRecoveryAction::ClearPending) {
#if defined(__linux__) && !defined(__OHOS__)
    HeadlessConsole::Instance().NotifyKey("console_password_retained");
#endif
    if (!settings_.ClearPendingPasswordChange()) {
      LOG_WARN("Active credential recovered but pending record could not be "
               "cleared");
    } else {
      LOG_INFO("Password change was not committed; retained active credential");
    }
  } else {
    return;
  }

  std::lock_guard<std::mutex> lock(password_change_mutex_);
  credential_recovery_in_progress_ = false;
  credential_recovery_attempt_pending_ = false;
}

void GuiApplication::UpdateLocalization() {
  const int language =
      localization::detail::ClampLanguageIndex(localization_language_index_);
  if (!ui_ || ui_->localized_language == language) {
    return;
  }
#if _WIN32
  const bool available = SupportsServiceAutostart();
  for (const auto& main : {ui_->main}) {
    main->set_service_autostart_platform(true);
    main->set_autostart_available(available);
    main->set_service_autostart_hint(UiText(localization::Literal(available
        ? "开机后无需登录即可连接；登录后继续使用同一 ID、密码和完整功能。"
        : "开机自启需要安装版 Release；便携版和 Debug 不支持无人值守服务。", language)));
  }
#endif
  ui_localization::ApplyMainWindowStrings(ui_->main, language);
  ui_localization::ApplyStreamWindowStrings(ui_->main, language);
  if (ui_->stream) {
    ui_localization::ApplyStreamWindowStrings(*ui_->stream, language);
  }
  for (auto& [_, browser] : ui_->file_browsers)
    browser->UpdateActionLabels(language);
  ui_->localized_language = language;
}

void GuiApplication::SyncAnnouncements() {
  if (signal_connected_) {
    announcements_.Configure(params_.signal_server_ip,
                             params_.signal_server_port, client_id_);
  }
  const auto request = announcements_.TakePendingRequest();
  if (!request.is_null()) {
    const auto payload = request.dump();
    if (!peer_ || PeerSendSignalMessage(peer_, payload.data(), payload.size()) != 0)
      announcements_.Failed(request["request_id"]);
  }
  if (ui_->announcement_version == announcements_.Version()) return;
  const auto state = announcements_.Get();
  ui_->announcement_version = state.version;
  for (const auto& main : {ui_->main}) {
    main->set_announcement_unread(state.unread);
    main->set_announcement_total(state.total);
    main->set_announcement_loading(state.loading);
    main->set_announcement_failed(state.failed);
    main->set_announcement_read_save_failed(state.read_save_failed);
    main->set_announcement_delete_failed(state.delete_failed);
    main->set_announcement_loaded(state.loaded);
    std::vector<ui::AnnouncementItem> rows;
    bool selected_found = false;
    for (const auto& item : state.items) {
      ui::AnnouncementItem row;
      const auto id = std::to_string(item["id"].get<int64_t>());
      const auto revision = std::to_string(item["revision"].get<int64_t>());
      row.id = UiText(id);
      row.revision = UiText(revision);
      row.title = UiText(item["title"].get<std::string>());
      const auto timestamp =
          static_cast<time_t>(item["updated_at"].get<int64_t>());
      std::tm local{};
  #ifdef _WIN32
      localtime_s(&local, &timestamp);
  #else
      localtime_r(&timestamp, &local);
  #endif
      char date[32]{};
      std::strftime(date, sizeof(date), "%Y-%m-%d %H:%M", &local);
      row.date = UiText(date);
      row.read = item["read"].get<bool>();
      if (id == ui_->announcement_selected_id &&
          revision == ui_->announcement_selected_revision) {
        selected_found = true;
        main->set_announcement_selected_id(row.id);
        main->set_announcement_selected_revision(row.revision);
        main->set_announcement_selected_title(row.title);
        main->set_announcement_selected_body(
            announcement_text::Format(item["body"].get<std::string>()));
        main->set_announcement_selected_date(row.date);
        main->set_announcement_selected_read(row.read);
      }
      rows.push_back(std::move(row));
    }
    if (!selected_found) {
      ui_->announcement_selected_id.clear();
      main->set_announcement_selected_id("");
      main->set_announcement_selected_revision("");
      main->set_announcement_selected_body(slint::StyledText{});
    }
    main->set_announcements(
        std::make_shared<slint::VectorModel<ui::AnnouncementItem>>(
            std::move(rows)));
  }
}

void GuiApplication::SyncMainWindow() {
  if (!ui_) {
    return;
  }
  // The fork does not request CrossDesk announcements.
#if _WIN32
  ConfigureWindowsWindowIcons(ui_->main->window().win32_hwnd());
#endif
#if defined(__APPLE__)
  if (ui_->main_native_titlebar_attempts > 0) {
    if (ConfigureMainWindowChrome(ui_->main->window().appkit_view())) {
      ui_->main_native_titlebar_attempts = 0;
    } else {
      --ui_->main_native_titlebar_attempts;
    }
  }
#endif
  if (re_enter_remote_id_) {
    ui_->main->invoke_reset_remote_id();
    re_enter_remote_id_ = false;
  }
  ui_->main->set_local_id(UiText(FormatPeerId(client_id_)));
  ui_->main->set_local_password(password_saved_);
  ui_->main->set_password_visible(show_password_);
  {
    std::lock_guard<std::mutex> lock(password_change_mutex_);
    ui_->main->set_password_change_pending(password_change_pending_);
  }
  const bool signal_online = signal_connected_.load();
  const bool signal_reconnecting = signal_connection_indicator_.Update(signal_online);
  for (const auto& main : {ui_->main}) {
#if defined(__OHOS__)
    // Only the operating system owns this setting. Never bind it to the local
    // saved checkbox or wait for an ArkTS request in this 16 ms GUI tick.
    switch (GetHarmonyAutostartStatus()) {
      case HarmonyAutostartStatus::checking: main->set_autostart_status(ui::AutostartStatus::Checking); break;
      case HarmonyAutostartStatus::enabled: main->set_autostart_status(ui::AutostartStatus::Enabled); break;
      case HarmonyAutostartStatus::disabled: main->set_autostart_status(ui::AutostartStatus::Disabled); break;
      case HarmonyAutostartStatus::unsupported: main->set_autostart_status(ui::AutostartStatus::Unsupported); break;
      case HarmonyAutostartStatus::failed: main->set_autostart_status(ui::AutostartStatus::Failed); break;
    }
#endif
    main->set_signal_connected(signal_online);
    main->set_signal_reconnecting(signal_reconnecting);
    main->set_signal_tls_error(signal_status_ ==
                                    MiniRtcSignalStatus::MiniRtcSignalTlsCertError);
    main->set_update_available(false);
    switch (update_checker_->status()) {
      case UpdateChecker::Status::Idle:
        main->set_update_check_status(ui::UpdateCheckStatus::Idle);
        break;
      case UpdateChecker::Status::Checking:
        main->set_update_check_status(ui::UpdateCheckStatus::Checking);
        break;
      case UpdateChecker::Status::UpToDate:
        main->set_update_check_status(ui::UpdateCheckStatus::UpToDate);
        break;
      case UpdateChecker::Status::Available:
        main->set_update_check_status(ui::UpdateCheckStatus::Available);
        break;
      case UpdateChecker::Status::Failed:
        main->set_update_check_status(ui::UpdateCheckStatus::Failed);
        break;
    }
    main->set_current_version(CROSSDESK_VERSION);
    main->set_latest_version(UiText(latest_version_));
    main->set_release_name(UiText(release_name_));
    main->set_release_date(UiText(release_date_));
    main->set_settings_session_active(HasActiveSession());
  }
  if (show_offline_warning_window_) {
    ui_->main->set_offline_warning(UiText(offline_warning_text_));
    show_offline_warning_window_ = false;
  }

  // Keep this filter separate from DeskHub's current group, keyed by name so
  // adding/removing groups does not silently select a different one by index.
  const auto tr_group = [this](const char* zh) {
    return UiText(localization::Literal(zh, localization_language_index_).c_str());
  };
  std::vector<slint::SharedString> recent_groups{
      tr_group("全部设备"),
      tr_group("未分组")};
  const bool lan_mode = ui_->main->get_lan_mode();
  int recent_group_index = 0;
  if (!lan_mode && ui_->recent_group_filter) {
    if (ui_->recent_group_filter->empty()) recent_group_index = 1;
    else {
      const auto found = std::find(ui_->gallery.groups.begin(),
                                  ui_->gallery.groups.end(), *ui_->recent_group_filter);
      if (found == ui_->gallery.groups.end()) ui_->recent_group_filter.reset();
      else recent_group_index = int(found - ui_->gallery.groups.begin()) + 2;
    }
  }
  ui_->recent_filter_groups = ui_->gallery.groups;
  for (const auto& group : ui_->recent_filter_groups)
    recent_groups.push_back(UiText(group));
  const auto old_recent_groups = ui_->main->get_recent_groups();
  bool recent_groups_changed = !old_recent_groups ||
      old_recent_groups->row_count() != recent_groups.size();
  if (!recent_groups_changed)
    for (size_t i = 0; i < recent_groups.size(); ++i)
      recent_groups_changed |= old_recent_groups->row_data(i) != recent_groups[i];
  if (recent_groups_changed)
    ui_->main->set_recent_groups(
        std::make_shared<slint::VectorModel<slint::SharedString>>(recent_groups));
  ui_->main->set_recent_group_index(recent_group_index);

  // Derive group labels from the shared workspace, including devices with
  // multiple memberships. No separate grouping metadata is stored in history.
  std::unordered_map<std::string, std::string> group_labels;
  for (const auto& member : ui_->gallery.members) {
    if (member.group.empty()) continue;
    auto& label = group_labels[member.id];
    if (!label.empty()) label += " · ";
    label += member.group;
  }
  const auto is_connected = [this](const std::string& id) {
    const auto props = FindRemoteSession(id);
    return props && props->connection_status_ == MiniRtcConnectionStatus::MiniRtcConnectionConnected &&
           !props->closing_;
  };
  const auto preview_size = ui_->recent_preview_resolution.Update(
      gallery::PreviewResolution::Viewport(
          ui_->main->get_recent_preview_width(),
          ui_->main->get_recent_preview_height(),
          ui_->main->window().scale_factor()),
      gallery::PreviewResolutionDebouncer::Clock::now());
  const bool save_previews = config_center_->IsSaveRemotePreviews();
  if (!(preview_size == ui_->recent_preview_size) || !save_previews) {
    ui_->recent_preview_size = preview_size;
    ui_->recent_preview_images.clear();
  }
  std::ostringstream signature_builder;
  signature_builder << save_previews << '\n'
                    << preview_size.width << ':' << preview_size.height << '\n'
                    << lan_mode << '\n'
                    << bool(ui_->recent_group_filter) << '\0'
                    << ui_->recent_group_filter.value_or("") << '\n';
  for (const auto& [key, connection] : recent_connections_) {
    signature_builder << key << '\0' << connection.remote_id << '\0'
                      << connection.lan.address << ':' << connection.lan.port << '\0'
                      << connection.remote_host_name << '\0'
                      << static_cast<int>(connection.platform) << '\0'
                      << settings_.RecentConnectionDisplayName(connection)
                      << '\0'
                      << group_labels[connection.remote_id] << '\0'
                      << ui_->gallery.MatchesGroup(connection.remote_id,
                                                   ui_->recent_group_filter) << '\0'
                      << device_presence_cache_.IsOnline(connection.remote_id)
                      << '\0' << is_connected(connection.remote_id)
                      << '\n';
  }
  const std::string signature = signature_builder.str();
  if (ui_->recent_model_signature == signature) {
    return;
  }
  ui_->recent_model_signature = signature;

  std::vector<ui::RecentConnection> model;
  model.reserve(recent_connections_.size());
  for (const auto& [_, connection] : recent_connections_) {
    if (lan_mode != !connection.lan.device_id.empty()) continue;
    if (!lan_mode &&
        !ui_->gallery.MatchesGroup(connection.remote_id, ui_->recent_group_filter))
      continue;
    // Slint-generated scalar fields have no defaults. With no image,
    // has_thumbnail must remain false so the remote platform is rendered.
    ui::RecentConnection item{};
    item.remote_id = UiText(connection.remote_id);
    item.host_name = UiText(connection.remote_host_name);
    item.group_names = UiText(group_labels[connection.remote_id]);
    item.display_name =
        UiText(settings_.RecentConnectionDisplayName(connection));
    item.lan = !connection.lan.device_id.empty();
    item.endpoint =
        UiText(item.lan ? lan::FormatEndpoint(connection.lan.address,
                                              connection.lan.port)
                        : "");
    item.online =
        !item.lan && device_presence_cache_.IsOnline(connection.remote_id);
    item.connected = is_connected(connection.remote_id);
    item.platform = UiText(HostPlatformName(connection.platform));
    if (save_previews && !connection.image_path.empty()) {
      const auto path = connection.image_path.string();
      auto cached = ui_->recent_preview_images.find(path);
      if (cached == ui_->recent_preview_images.end()) {
        std::vector<unsigned char> rgba;
        int image_width = 0, image_height = 0;
        if (thumbnail_->DecodeImage(connection.image_path, preview_size.width,
                                    preview_size.height, &rgba, &image_width,
                                    &image_height)) {
          slint::SharedPixelBuffer<slint::Rgba8Pixel> pixels(image_width,
                                                           image_height);
          std::memcpy(pixels.begin(), rgba.data(), rgba.size());
          cached = ui_->recent_preview_images.emplace(
              path, slint::Image(std::move(pixels))).first;
        }
      }
      if (cached != ui_->recent_preview_images.end()) {
        item.thumbnail = cached->second;
        item.has_thumbnail = true;
      }
    }
    model.push_back(std::move(item));
  }
  // LoadThumbnail already orders connections by last update time. Keep that
  // order within each presence group while placing online devices first.
  std::stable_partition(
      model.begin(), model.end(),
      [](const ui::RecentConnection& connection) { return connection.online; });
  ui_->recent_model->set_vector(std::move(model));
}

void GuiApplication::SyncConnectionDialog() {
  if (!ui_ || !show_connection_status_window_) {
    if (ui_) {
      ui_->main->set_connection_dialog_open(false);
      ui_->connection_password_initialized = false;
    }
    return;
  }

  auto& dialog = ui_->main;
  auto props = FindRemoteSession(focused_remote_id_);
  if (!props) {
    ui_->main->set_connection_dialog_open(false);
    return;
  }

  if (ui_->connection_dialog_remote_id != props->remote_id_) {
    ui_->connection_password_initialized = false;
  }
  ui_->connection_dialog_remote_id = props->remote_id_;
  const MiniRtcConnectionStatus status = props->connection_status_.load();
  const auto auth = props->connection_auth_.Get();
  if (!props->lan_session_ && auth.incorrect_password && props->remember_password_) {
    MedeskForgetCredential(props->remote_id_);
    props->remember_password_ = false;
    std::memset(props->remote_password_, 0, sizeof(props->remote_password_));
  }
  const bool password_required = auth.password_required ||
      (status == MiniRtcConnectionStatus::MiniRtcConnectionIncorrectPassword && auth.validating);
  const bool pending = !password_required &&
      (status == MiniRtcConnectionStatus::MiniRtcConnectionConnecting || status == MiniRtcConnectionStatus::MiniRtcConnectionGathering);
  std::string text;
  if (password_required) {
    text = auth.validating
               ? localization::validate_password[localization_language_index_]
           : auth.incorrect_password
               ? localization::reinput_password[localization_language_index_]
               : localization::input_password[localization_language_index_];
  } else if (auth.error == MiniRtcJoinFailureKind::Throttled) {
    text = localization::connection_auth_throttled[localization_language_index_];
  } else if (auth.error == MiniRtcJoinFailureKind::Busy) {
    text = localization::connection_service_busy[localization_language_index_];
  } else if (auth.error == MiniRtcJoinFailureKind::NotAuthenticated) {
    text = localization::connection_not_authenticated[localization_language_index_];
  } else {
    text = props->lan_session_ && !props->lan_session_->error.empty()
               ? props->lan_session_->error
               : ConnectionStatusText(status, localization_language_index_);
  }
  if (auth.retry_after > 0) {
    char retry_text[256];
    std::snprintf(retry_text, sizeof(retry_text),
        localization::connection_retry_after[localization_language_index_].c_str(),
        auth.retry_after);
    text += "\n" + std::string(retry_text);
  }

  dialog->set_connection_dialog_open(true);
  dialog->set_connection_status_text(UiText(text));
  dialog->set_connection_pending(pending);
  dialog->set_connection_password_required(password_required);
  dialog->set_connection_validating(auth.validating);
  if (password_required && !auth.validating &&
      !ui_->connection_password_initialized) {
    // Show the password currently in use, including one loaded from the
    // credential store, so a retry never starts from an empty field.
    dialog->set_connection_password(props->remote_password_);
    // Preserve the caller's choice instead of clearing it on every prompt.
    // A rejected saved password is reset to false before this point.
    dialog->set_connection_remember_password(props->remember_password_);
    ui_->connection_password_initialized = true;
  } else if (!password_required) {
    ui_->connection_password_initialized = false;
  }
}

void GuiApplication::SyncPlatformDialogs() {
#if _WIN32 && CROSSDESK_PORTABLE
  CheckPortableWindowsService();
  const PortableServiceInstallState state =
      portable_service_install_state_.load(std::memory_order_acquire);
  if (state == PortableServiceInstallState::succeeded) {
    portable_service_installed_ = true;
  }
  ui_->main->set_portable_service_settings_visible(true);
  ui_->main->set_portable_service_dialog_open(
      show_portable_service_install_window_);
  ui_->main->set_portable_service_suppressed_notice_open(
      show_portable_service_prompt_suppressed_window_);
  ui_->main->set_portable_service_installed(portable_service_installed_);
  ui_->main->set_portable_service_needs_repair(portable_service_needs_repair_);
  ui_->main->set_portable_service_installing(
      state == PortableServiceInstallState::installing);
  ui_->main->set_portable_service_succeeded(
      state == PortableServiceInstallState::succeeded);
  const std::string* status = nullptr;
  if (state == PortableServiceInstallState::installing) {
    status = &(portable_service_needs_repair_
                   ? localization::windows_service_repairing
                   : localization::installing_windows_service)[localization_language_index_];
  } else if (state == PortableServiceInstallState::succeeded) {
    status = &(portable_service_needs_repair_
                   ? localization::windows_service_repair_success
                   : localization::windows_service_install_success)[localization_language_index_];
  } else if (state == PortableServiceInstallState::failed) {
    status = &(portable_service_needs_repair_
                   ? localization::windows_service_repair_failed
                   : localization::windows_service_install_failed)[localization_language_index_];
  }
  ui_->main->set_portable_service_status(status ? UiText(*status)
                                                : slint::SharedString{});
  if (show_portable_service_install_window_) {
    if (!ui_->portable_service_dialog_initialized) {
      ui_->main->set_portable_service_do_not_remind(
          portable_service_do_not_remind_);
      ui_->portable_service_dialog_initialized = true;
    }
  } else {
    ui_->portable_service_dialog_initialized = false;
  }
#else
  ui_->main->set_portable_service_settings_visible(false);
  ui_->main->set_portable_service_dialog_open(false);
  ui_->main->set_portable_service_suppressed_notice_open(false);
#endif
#ifdef __APPLE__
  RefreshMacPermissionStatus(false);
  const bool migration_running = mac_permission_migration_task_.valid();
  const bool permissions_pending = migration_running ||
      mac_permission_migration_failed_ || !mac_screen_recording_permission_granted_ ||
      !mac_accessibility_permission_granted_;
  show_request_permission_window_ = !mac_permission_dialog_dismissed_ &&
      (mac_permission_dialog_requested_ || permissions_pending);
  ui_->main->set_mac_permission_settings_visible(true);
  ui_->main->set_permission_migration_running(migration_running);
  ui_->main->set_permission_migration_failed(mac_permission_migration_failed_);
  ui_->main->set_permission_dialog_open(show_request_permission_window_);
  ui_->main->set_screen_recording_granted(
      mac_screen_recording_permission_granted_);
  ui_->main->set_accessibility_granted(mac_accessibility_permission_granted_);
#else
  ui_->main->set_permission_dialog_open(false);
#endif
}

#if (defined(__linux__) && !defined(__OHOS__)) && !defined(__APPLE__)
void GuiApplication::SyncXWaylandWindowActivation() {
  if (!ui_ || !use_xwayland_gui_) {
    return;
  }

  const auto now = std::chrono::steady_clock::now();
  if (now - ui_->last_x11_activation_poll < 100ms) {
    return;
  }
  ui_->last_x11_activation_poll = now;

  if (!ui_->x11_focus_display) {
    ui_->x11_focus_display = XOpenDisplay(nullptr);
  }
  Display* display = ui_->x11_focus_display;
  const ::Window active_window = X11GetActiveWindow(display);
  if (!active_window) {
    SetStreamKeyboardFocus(false);
    return;
  }

  if (const auto process_id = X11GetWindowProcessId(display, active_window);
      process_id && *process_id != static_cast<unsigned long>(getpid())) {
    ui_->main->set_window_active(false);
    if (ui_->stream) {
      (*ui_->stream)->set_window_active(false);
    }
    SetStreamKeyboardFocus(false);
    return;
  }

  ui_->main->set_window_active(
      X11WindowMatches(display, active_window, ui_->main->window()));
  if (ui_->stream) {
    const bool stream_active =
        X11WindowMatches(display, active_window, (*ui_->stream)->window());
    (*ui_->stream)->set_window_active(stream_active);
    SetStreamKeyboardFocus(stream_active);
  } else {
    SetStreamKeyboardFocus(false);
  }
}
#endif

void GuiApplication::SetStreamKeyboardFocus(bool focused) {
  const bool local_input_active = ui_ && ui_->stream &&
      (*ui_->stream)->get_local_input_active();
  UpdateStreamKeyboardFocus(focused, local_input_active, focus_on_stream_window_,
      [this](bool preserve_local_ui) { ReleaseControl(preserve_local_ui); });
}

void GuiApplication::SyncStreamKeyboardFocus() {
#if defined(__OHOS__)
  if (ui_) {
    ui_->main->set_window_active(IsHarmonyWindowActive(ui_->main->window()));
  }
#endif
  if (!ui_ || !ui_->stream || !(*ui_->stream)->window().is_visible()) {
    SetStreamKeyboardFocus(false);
    return;
  }

#if _WIN32
  const HWND stream_hwnd = (*ui_->stream)->window().win32_hwnd();
  SetStreamKeyboardFocus(stream_hwnd != nullptr &&
                         GetForegroundWindow() == stream_hwnd);
#elif defined(__APPLE__)
  SetStreamKeyboardFocus(IsStreamWindowActive());
#elif defined(__OHOS__)
  const bool active = IsHarmonyWindowActive((*ui_->stream)->window());
  (*ui_->stream)->set_window_active(active);
  SetStreamKeyboardFocus(active);
#endif
}

void GuiApplication::SyncStreamWindow() {
  bool has_sessions = false;
  {
    std::shared_lock lock(remote_sessions_mutex_);
    has_sessions = std::any_of(remote_sessions_.begin(), remote_sessions_.end(),
                               [](const auto& item) {
                                 return item.second && item.second->tab_opened_;
                               });
  }
  if (!has_sessions) need_to_create_stream_window_ = false;
  if (need_to_create_stream_window_ && !ui_->stream) {
    ui_->stream.emplace(ui::StreamWindow::create());
#if defined(__linux__) && !defined(__OHOS__)
    // Set a per-window identity before Slint asynchronously creates the native
    // window. The override survives hide/show and native handle recreation.
    (*ui_->stream)->window().set_xdg_app_id("crossdesk-remote-control");
#endif
    (*ui_->stream)->set_control_hand_cursor_supported(
        SupportsControlHandCursor(ui_->main->window()));
#if (defined(__linux__) && !defined(__OHOS__))
    (*ui_->stream)->set_custom_titlebar(use_xwayland_gui_);
#endif
    RegisterFontAwesome((*ui_->stream)->window());
    ConfigureStreamVideoRenderer();
    // Slint globals belong to a component tree. Force the next localization
    // pass to initialize the newly-created, independent stream window tree.
    ui_->localized_language = -1;
    (*ui_->stream)->set_tabs(ui_->tab_model);
    (*ui_->stream)->set_displays(ui_->display_model);
    (*ui_->stream)->set_remote_resolutions(ui_->resolution_model);
    (*ui_->stream)->set_stats_rows(ui_->stats_model);
    BindStreamCallbacks();
    (*ui_->stream)->window().set_size(slint::LogicalSize({
        kStreamWindowLogicalWidth,
        StreamWindowLogicalHeight((*ui_->stream)->get_custom_titlebar())}));
    // Resolve placement and any display-DPI change while still hidden.
    ui_->stream_initial_position_attempts = 2;
#if defined(__APPLE__)
    ui_->stream_live_resize_configuration_attempts = 30;
#endif
    stream_window_created_ = true;
    stream_window_inited_ = true;
    need_to_create_stream_window_ = false;
  }
  if (!ui_->stream) {
    return;
  }
  // Assign the window's taskbar group before its first show or restoration.
  // Reapply when Slint recreates the HWND; the helper skips configured handles.
#if _WIN32
  ConfigureWindowsStreamTaskbar((*ui_->stream)->window().win32_hwnd());
#endif
  // A wall takeover hides an existing stream window without destroying it.
  // Opening a recent device must also restore that existing window.
  if (need_to_create_stream_window_) {
    if (ui_->stream_initial_position_attempts == 0) {
      (*ui_->stream)->window().set_minimized(false);
      (*ui_->stream)->show();
    }
    need_to_create_stream_window_ = false;
  }
#if _WIN32
  ConfigureWindowsWindowIcons((*ui_->stream)->window().win32_hwnd());
#endif
  (*ui_->stream)->set_window_maximized((*ui_->stream)->window().is_maximized());
#if defined(__APPLE__)
  if (ui_->stream_live_resize_configuration_attempts > 0) {
    if (ConfigureStreamWindowLiveResize(
            (*ui_->stream)->window().appkit_view())) {
      ui_->stream_live_resize_configuration_attempts = 0;
    } else {
      --ui_->stream_live_resize_configuration_attempts;
    }
  }
#endif
  if (ui_->video_presenter && ui_->video_presenter->EnsureAttached()) {
    video_frame_dirty_.store(true, std::memory_order_release);
  }
  if (has_sessions && ui_->stream_initial_position_attempts > 0 &&
      NativeWindowReady((*ui_->stream)->window())) {
    if (PositionWindowAtCenter(
            (*ui_->stream)->window(), ui_->main->window(),
            kStreamWindowLogicalWidth,
            StreamWindowLogicalHeight((*ui_->stream)->get_custom_titlebar()))) {
      --ui_->stream_initial_position_attempts;
    } else {
      ui_->stream_initial_position_attempts = 0;
    }
    if (ui_->stream_initial_position_attempts == 0) (*ui_->stream)->show();
  }
  if (!has_sessions) {
    SetStreamKeyboardFocus(false);
#if defined(__APPLE__)
    void* stream_view = (*ui_->stream)->window().appkit_view();
    SetStreamWindowFullscreen(false);
    UnregisterStreamWindow(stream_view);
#endif
    if (ui_->video_presenter) {
      ui_->video_presenter->Detach();
    }
    (*ui_->stream)->hide();
    ui_->stream.reset();
    stream_window_created_ = false;
    stream_window_inited_ = false;
    ui_->stream_initial_position_attempts = 0;
    ui_->stream_live_resize_configuration_attempts = 0;
    focused_remote_id_.clear();
    controlled_remote_id_.clear();
    ui_->tab_order.clear();
    ui_->tab_ids.clear();
    ui_->tab_model_signature.clear();
    return;
  }

  std::vector<ui::StreamTab> tabs;
  std::unordered_map<std::string, ui::StreamTab> tabs_by_id;
  {
    std::shared_lock lock(remote_sessions_mutex_);
    tabs_by_id.reserve(remote_sessions_.size());
    for (const auto& [id, props] : remote_sessions_) {
      if (!props || !props->tab_opened_) {
        continue;
      }
      ui::StreamTab tab;
      tab.remote_id = UiText(id);
      tab.title = UiText(
          props->remote_host_name_.empty() ? id : props->remote_host_name_);
      tab.connected =
          props->connection_status_.load() == MiniRtcConnectionStatus::MiniRtcConnectionConnected;
      tabs_by_id.emplace(id, std::move(tab));
    }
  }
  std::erase_if(ui_->tab_order, [&tabs_by_id](const std::string& id) {
    return !tabs_by_id.contains(id);
  });
  for (const auto& [id, _] : tabs_by_id) {
    if (std::find(ui_->tab_order.begin(), ui_->tab_order.end(), id) ==
        ui_->tab_order.end()) {
      ui_->tab_order.push_back(id);
    }
  }
  ui_->tab_ids = ui_->tab_order;
  tabs.reserve(ui_->tab_ids.size());
  std::ostringstream tab_signature_builder;
  for (const auto& id : ui_->tab_ids) {
    if (auto found = tabs_by_id.find(id); found != tabs_by_id.end()) {
      tab_signature_builder << id << '\0' << std::string(found->second.title)
                            << '\0' << found->second.connected << '\n';
      tabs.push_back(std::move(found->second));
    }
  }
  const std::string tab_signature = tab_signature_builder.str();
  if (ui_->tab_model_signature != tab_signature) {
    ui_->tab_model_signature = tab_signature;
    ui_->tab_model->set_vector(std::move(tabs));
#if defined(__APPLE__)
    // Adding or removing a tab changes the native video's top inset.
    video_frame_dirty_.store(true, std::memory_order_release);
#endif
  }

  int selected_index = 0;
  if (focused_remote_id_.empty() && !ui_->tab_ids.empty()) {
    focused_remote_id_ = ui_->tab_ids.front();
  }
  for (int i = 0; i < static_cast<int>(ui_->tab_ids.size()); ++i) {
    if (ui_->tab_ids[i] == focused_remote_id_) {
      selected_index = i;
      break;
    }
  }
  (*ui_->stream)->set_selected_tab(selected_index);
  SelectStreamTab(selected_index);

  auto props = SelectedSession();
  if (!props) {
    return;
  }
  const MiniRtcConnectionStatus status = props->connection_status_.load();
  bool remote_update_available = false;
  HostPlatform remote_platform = HostPlatform::Unknown;
  if (status == MiniRtcConnectionStatus::MiniRtcConnectionConnected) {
    std::lock_guard lock(props->remote_version_mutex_);
    remote_platform = props->remote_platform_;
    // Wait for host_info: a version still in transit is not a legacy peer.
    if (props->remote_host_info_received_ && !props->remote_update_dismissed_) {
      remote_update_available = props->remote_app_version_.empty() ||
          (update_checker_->latest() &&
           AvailableAppUpdate(props->remote_app_version_,
                              *update_checker_->latest()).has_value());
    }
  }
  (*ui_->stream)->set_remote_update_visible(remote_update_available);
  (*ui_->stream)->set_secure_attention_supported(remote_platform == HostPlatform::Windows);
  // Report a missing lock-screen service once per run, then stay quiet: the
  // notice cannot be acted on from here and used to cover the video.
  const bool remote_service_missing =
      status == MiniRtcConnectionStatus::MiniRtcConnectionConnected &&
      remote_platform == HostPlatform::Windows &&
      GetRemoteUnlockState(*props) == RemoteUnlockState::service_unavailable;
  if (remote_service_missing) {
    if (!remote_service_notice_shown_) {
      remote_service_notice_shown_ = true;
      (*ui_->stream)->set_service_warning(UiText(
          localization::remote_service_unavailable_message[localization_language_index_]));
    }
  } else {
    (*ui_->stream)->set_service_warning(UiText(std::string{}));
  }
  if (remote_update_available) {
    SetStreamKeyboardFocus(false);
  }
  const bool waiting_for_frame =
      status == MiniRtcConnectionStatus::MiniRtcConnectionConnected &&
      !(*ui_->stream)->get_has_frame();
  // Once the peer is connected, the frame-waiting hint replaces the
  // connection status. Keeping these states mutually exclusive also avoids a
  // transient overlap when both properties are synchronized in one tick.
  (*ui_->stream)
      ->set_status_text(UiText(
          status == MiniRtcConnectionStatus::MiniRtcConnectionConnected
              ? std::string{}
              : ConnectionStatusText(status, localization_language_index_)));
  (*ui_->stream)
      ->set_receiving_text(UiText(
          waiting_for_frame
              ? localization::receiving_screen[localization_language_index_]
              : std::string{}));
  (*ui_->stream)->set_mouse_control_enabled(props->control_mouse_);
  {
    std::lock_guard lock(props->privacy_status_mutex_);
    const auto& status = props->privacy_status_;
    const uint64_t now = SDL_GetTicks();
    const auto controls = GetPrivacyControlState(
        status, props->privacy_status_received_, props->privacy_command_pending_,
        now - props->privacy_status_tick_, now - props->privacy_command_tick_);
    const bool connected =
        props->connection_status_.load() == MiniRtcConnectionStatus::MiniRtcConnectionConnected;
    (*ui_->stream)->set_privacy_unlock_visible(connected && props->privacy_unlock_notice_);
    (*ui_->stream)->set_privacy_can_lock(connected && props->privacy_desktop_available_ &&
        props->privacy_status_received_ && status.supported &&
        now - props->privacy_status_tick_ <= 5000 &&
        (!props->privacy_command_pending_ || now - props->privacy_command_tick_ >= 15000));
    (*ui_->stream)->set_privacy_active(controls.active);
    (*ui_->stream)->set_privacy_off(connected && controls.off);
    (*ui_->stream)->set_privacy_unsupported(controls.unsupported);
    (*ui_->stream)->set_privacy_visible(props->privacy_desktop_available_);
    (*ui_->stream)->set_privacy_can_toggle(
        props->privacy_desktop_available_ && props->control_mouse_ &&
        connected && controls.can_toggle);
    const int language = localization_language_index_;
    std::string text = !connected || !props->privacy_status_received_
        ? localization::privacy_screen[language]
        : controls.unsupported ? localization::privacy_unsupported[language]
        : controls.enabled ? localization::privacy_on[language]
        : controls.off ? localization::privacy_off[language]
        : localization::privacy_screen[language];
    (*ui_->stream)->set_privacy_status_text(UiText(text));
  }
  int remote_cursor_shape =
      static_cast<int>(RemoteCursorShape::default_cursor);
  bool remote_cursor_active = false;
  {
    std::lock_guard lock(props->remote_cursor_state_mutex_);
    remote_cursor_active =
        status == MiniRtcConnectionStatus::MiniRtcConnectionConnected && props->control_mouse_ &&
        props->remote_cursor_state_received_;
    if (remote_cursor_active) {
      remote_cursor_shape = static_cast<int>(
          props->cursor_presentation_.Resolve(SDL_GetTicks(), remote_platform));
    }
  }
  (*ui_->stream)->set_remote_cursor_active(remote_cursor_active);
  (*ui_->stream)->set_remote_cursor_shape(remote_cursor_shape);
  (*ui_->stream)->set_audio_enabled(props->audio_capture_button_pressed_);
  {
    std::lock_guard lock(props->video_settings_mutex_);
    if (props->video_settings_pending_ &&
        SDL_GetTicks() - props->video_settings_request_tick_ > 5000) {
      props->video_settings_pending_ = false;
      props->video_settings_failed_ = true;
      const auto request_id = props->video_settings_.request_id;
      props->video_settings_ = props->applied_video_settings_;
      props->video_settings_.request_id = request_id;
    }
    (*ui_->stream)
        ->set_video_settings_enabled(status == MiniRtcConnectionStatus::MiniRtcConnectionConnected &&
                                     props->video_settings_supported_);
    (*ui_->stream)
        ->set_video_settings_feedback(UiText(
            props->video_settings_failed_ ? localization::video_settings_failed
                                                [localization_language_index_]
            : props->video_settings_pending_
                ? localization::video_settings_pending
                      [localization_language_index_]
                : ""));
    (*ui_->stream)->set_video_quality_index(props->video_settings_.quality);
    (*ui_->stream)
        ->set_frame_rate_index(props->video_settings_.frame_rate == 30 ? 0 : 1);
    (*ui_->stream)
        ->set_adaptation_policy_index(props->video_settings_.preference);
  }
#if defined(__APPLE__)
  fullscreen_button_pressed_ = IsStreamWindowFullscreen();
#else
  fullscreen_button_pressed_ = (*ui_->stream)->window().is_fullscreen();
#endif
  (*ui_->stream)->set_fullscreen_enabled(fullscreen_button_pressed_);
  (*ui_->stream)->set_stats_visible(props->net_traffic_stats_button_pressed_);

  std::vector<slint::SharedString> displays;
  {
    std::lock_guard lock(props->remote_version_mutex_);
    displays.reserve(props->display_info_list_.size());
    for (size_t index = 0; index < props->display_info_list_.size(); ++index) {
      displays.emplace_back(UiText(localization::FormatDisplayLabel(
          index, props->display_info_list_[index].name,
          localization_language_index_)));
    }
    if (props->selected_display_ >= int(displays.size())) props->selected_display_ = 0;
  }
  ui::UpdateModelRows(*ui_->display_model, std::move(displays));
  (*ui_->stream)->set_selected_display(props->selected_display_);
  {
    std::lock_guard lock(props->display_resolution_mutex_);
    auto& state = props->display_resolution_;
    state.Expire(SDL_GetTicks());
    ui_->resolution_choices = {};
    int selected = -1;
    std::vector<slint::SharedString> resolutions;
    for (const auto& display : state.displays) {
      if (display.display_id != props->selected_display_) continue;
      ui_->resolution_choices = display;
      for (const auto& mode : display.modes) {
        if (mode == display.current) selected = int(resolutions.size());
        resolutions.emplace_back(UiText(FormatResolution(mode.width, mode.height)));
      }
      break;
    }
    const bool visible = status == MiniRtcConnectionStatus::MiniRtcConnectionConnected &&
                         !resolutions.empty();
    ui::UpdateModelRows(*ui_->resolution_model, std::move(resolutions));
    (*ui_->stream)->set_remote_resolution_visible(visible);
    (*ui_->stream)->set_remote_resolution_enabled(visible && !state.pending);
    (*ui_->stream)->set_remote_resolution_index(selected);
    (*ui_->stream)->set_remote_resolution_feedback(UiText(
        state.failed ? localization::video_settings_failed[localization_language_index_]
        : state.pending ? localization::video_settings_pending[localization_language_index_] : ""));
  }

  const auto net = props->net_traffic_stats_.Load();
  const auto codecs = props->net_traffic_stats_.LoadVideoCodecs();
  (*ui_->stream)->set_stats_encoder(UiText(
      status == MiniRtcConnectionStatus::MiniRtcConnectionConnected && !codecs.remote_encoder.empty()
          ? codecs.remote_encoder : "—"));
  (*ui_->stream)->set_stats_decoder(UiText(
      status == MiniRtcConnectionStatus::MiniRtcConnectionConnected && !codecs.local_decoder.empty()
          ? codecs.local_decoder : "—"));
  (*ui_->stream)->set_stats_encryption_enabled(
      status == MiniRtcConnectionStatus::MiniRtcConnectionConnected && net.srtp_active);
  std::vector<ui::NetworkStatsRow> stats_rows;
  stats_rows.reserve(4);
  const auto append_stats_row = [&](const std::string& label,
                                    const auto& inbound, const auto& outbound) {
    ui::NetworkStatsRow row;
    row.label = UiText(label);
    row.inbound = UiText(FormatBitrate(inbound.bitrate));
    row.outbound = UiText(FormatBitrate(outbound.bitrate));
    row.loss_rate = UiText(FormatLossRate(inbound.loss_rate));
    stats_rows.push_back(std::move(row));
  };
  append_stats_row(localization::video[localization_language_index_],
                   net.video_inbound_stats, net.video_outbound_stats);
  append_stats_row(localization::audio[localization_language_index_],
                   net.audio_inbound_stats, net.audio_outbound_stats);
  append_stats_row(localization::data[localization_language_index_],
                   net.data_inbound_stats, net.data_outbound_stats);
  append_stats_row(localization::total[localization_language_index_],
                   net.total_inbound_stats, net.total_outbound_stats);
  ui::UpdateModelRows(*ui_->stats_model, std::move(stats_rows));
  (*ui_->stream)
      ->set_stats_resolution(UiText(FormatResolution(props->video_width_,
                                                     props->video_height_)));
  const auto [connection_route, connection_mode] = ConnectionRouteLabels(
      status, static_cast<bool>(props->lan_session_), props->traversal_mode_.load(),
      localization_language_index_);
  (*ui_->stream)->set_stats_connection_route(UiText(connection_route));
  (*ui_->stream)->set_stats_connection_mode(UiText(connection_mode));

  const auto fps_now = std::chrono::steady_clock::now();
  bool refresh_stats = false;
  if (!props->net_traffic_stats_button_pressed_) {
    props->fps_ = 0;
    props->frame_count_ = 0;
    props->last_time_ = {};
  } else if (props->last_time_.time_since_epoch().count() == 0) {
    props->last_time_ = fps_now;
    refresh_stats = true;
  } else {
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             fps_now - props->last_time_)
                             .count();
    if (elapsed >= 1000) {
      props->fps_ = static_cast<int>(props->frame_count_ * 1000 / elapsed);
      props->frame_count_ = 0;
      props->last_time_ = fps_now;
      refresh_stats = true;
    }
  }
  (*ui_->stream)->set_stats_fps(UiText(std::to_string(props->fps_)));
  if (!props->net_traffic_stats_button_pressed_ ||
      status != MiniRtcConnectionStatus::MiniRtcConnectionConnected) {
    props->video_latency_snapshot_.reset();
  } else if (refresh_stats) {
    props->video_latency_snapshot_ = props->video_latency_->Get(fps_now);
  }
  const auto& latency = props->video_latency_snapshot_;
  (*ui_->stream)
      ->set_stats_video_latency(UiText(
          latency ? std::to_string(
                        static_cast<int>(std::lround(latency->average_ms))) +
                        " ms"
                  : "—"));
  const auto display_rtt = props->net_traffic_stats_.SmoothedRttMs(fps_now);
  const bool rtt_available = props->net_traffic_stats_button_pressed_ &&
                            status == MiniRtcConnectionStatus::MiniRtcConnectionConnected &&
                            display_rtt.has_value();
  std::string connection_latency = "—";
  if (rtt_available) {
    connection_latency =
        *display_rtt < 1
            ? "<1 ms"
            : std::to_string(static_cast<int>(std::lround(*display_rtt))) + " ms";
  }
  (*ui_->stream)->set_stats_connection_latency(UiText(connection_latency));
  if (refresh_stats && status == MiniRtcConnectionStatus::MiniRtcConnectionConnected) {
    LOG_DEBUG("Latency stats: remote={} video_ms={} video_samples={} "
              "rtt_raw_ms={} rtt_display_ms={}",
              props->remote_id_, latency ? latency->average_ms : -1,
              latency ? latency->samples : 0, net.rtt_ms,
              display_rtt.value_or(-1));
  }
}

void GuiApplication::SyncStreamVideoFrame() {
  if (!ui_ || !ui_->stream || !ui_->video_presenter) {
    return;
  }
  auto props = SelectedSession();
  if (!props) {
    return;
  }

  SlintVideoPresenter::Frame frame;
  frame.remote_id = props->remote_id_;
  {
    std::lock_guard lock(props->video_frame_mutex_);
    frame.nv12 = props->front_frame_;
    frame.width = props->video_width_;
    frame.height = props->video_height_;
    frame.sequence = props->video_frame_sequence_;
    frame.timing = props->video_frame_timing_;
  }

  const auto result = ui_->video_presenter->Present(frame);
  if (result.width > 0 && result.height > 0) {
    (*ui_->stream)
        ->set_stats_resolution(UiText(FormatResolution(result.width, result.height)));
  }
  if (result.new_frame) {
    ++props->frame_count_;
  }
}

void GuiApplication::ConfigureStreamVideoRenderer() {
  if (!ui_ || !ui_->stream || !ui_->video_presenter) {
    return;
  }

  ui_->video_presenter->PrepareWindow(
      *ui_->stream,
      [this] {
        SlintVideoPresenter::SurfaceState state;
        state.selected_stream = focused_remote_id_;
        state.fullscreen = fullscreen_button_pressed_;
        return state;
      },
      [this] { video_frame_dirty_.store(true, std::memory_order_release); });
}

void GuiApplication::ScheduleNextVideoFrame() {
  if (!ui_) {
    return;
  }

  constexpr auto frame_interval = std::chrono::nanoseconds(1'000'000'000 / 60);
  const auto now = std::chrono::steady_clock::now();
  if (next_video_frame_time_ == std::chrono::steady_clock::time_point{} ||
      now - next_video_frame_time_ > 250ms) {
    next_video_frame_time_ = now;
  }

  if (now >= next_video_frame_time_) {
    const bool frame_dirty =
        video_frame_dirty_.exchange(false, std::memory_order_acq_rel);
    const bool native_render_needed = ui_->stream && ui_->video_presenter &&
                                      ui_->video_presenter->NeedsRedraw();
    if (frame_dirty || native_render_needed) {
      SyncStreamVideoFrame();
    }
    do {
      next_video_frame_time_ += frame_interval;
    } while (next_video_frame_time_ <= now);
  }

  const auto after_render = std::chrono::steady_clock::now();
  const auto remaining = std::max(next_video_frame_time_ - after_render,
                                  std::chrono::steady_clock::duration::zero());
  const auto delay_ns =
      std::chrono::duration_cast<std::chrono::nanoseconds>(remaining).count();
  const auto delay_ms = std::max<int64_t>(1, (delay_ns + 999'999) / 1'000'000);
  ui_->video_timer.start(slint::TimerMode::SingleShot,
                         std::chrono::milliseconds(delay_ms),
                         [this] { ScheduleNextVideoFrame(); });
}

void GuiApplication::SetServerPanelExpanded(bool expanded) {
  if (!ui_->server || !ui_->server_bar) return;
  server_window_collapsed_ = !expanded;
  (*ui_->server_bar)->set_expanded(expanded);
  if (expanded) {
    // SyncServerWindow shows the panel after native creation and placement.
    PositionServerWindows();
  } else {
    (*ui_->server)->set_confirming_disconnect(false);
    (*ui_->server)->hide();
  }
}

void GuiApplication::PositionServerWindows() {
  if (!ui_->server || !ui_->server_bar) return;
  auto& bar = *ui_->server_bar;
  auto& panel = *ui_->server;
  const float scale = std::max(bar->window().scale_factor(), 0.01f);
  SDL_Rect bounds{};
  if (!SDL_GetDisplayUsableBounds(ui_->server_display, &bounds)) {
    ui_->server_display = SDL_GetPrimaryDisplay();
    if (!SDL_GetDisplayUsableBounds(ui_->server_display, &bounds)) return;
  }
  // Cocoa/SDL uses points; Windows and X11 report desktop pixels.
#if defined(__APPLE__)
  const float desktop_scale = 1;
#else
  const float desktop_scale = scale;
#endif
  const server_window_state::Rect screen{
      bounds.x / desktop_scale, bounds.y / desktop_scale,
      bounds.w / desktop_scale, bounds.h / desktop_scale};
  float pointer_x = 0, pointer_y = 0;
  bool pressed = false;
  const bool pointer_valid = CanUseGlobalPointerPosition() &&
      ui_->server_drag.ReadGlobalPointer(&pointer_x, &pointer_y, &pressed);
  if (pointer_valid && ui_->server_drag.active) {
    const float delta = (pointer_y - ui_->server_drag.pointer_start_y) / desktop_scale;
    if (std::abs(delta) >= 4) {
      ui_->server_drag_moved = true;
      bar->set_dragged(true);
    }
    if (ui_->server_drag_moved) {
      const float travel = std::max(1.0f, screen.height - 52.0f);
      ui_->server_anchor = std::clamp(ui_->server_drag_anchor + delta / travel, 0.0f, 1.0f);
    }
    if (!pressed) ui_->server_drag.active = false;
  }
  ui_->server_layout = server_window_state::PlacePanel(
      screen, ui_->server_anchor, bar->get_bar_width(), panel->get_content_height());
  const auto& layout = ui_->server_layout;
  bar->set_opens_above(layout.above);
  const auto apply = [scale](slint::Window& window, const server_window_state::Rect& rect) {
    const auto size = window.size();
    const float own_scale = std::max(window.scale_factor(), 0.01f);
    if (std::abs(size.width / own_scale - rect.width) > 0.5f ||
        std::abs(size.height / own_scale - rect.height) > 0.5f) {
      window.set_size(slint::LogicalSize(slint::Size<float>{rect.width, rect.height}));
    }
    if (!CanUseGlobalPointerPosition()) return;
    const auto position = window.position();
    if (std::abs(position.x / scale - rect.x) <= 0.5f &&
        std::abs(position.y / scale - rect.y) <= 0.5f) return;
#if defined(__APPLE__)
    window.set_position(slint::LogicalPosition(slint::Point<float>{rect.x, rect.y}));
#else
    window.set_position(slint::PhysicalPosition(slint::Point<int32_t>{
        static_cast<int32_t>(std::lround(rect.x * scale)),
        static_cast<int32_t>(std::lround(rect.y * scale))}));
#endif
  };
  apply(bar->window(), layout.bar);
  apply(panel->window(), layout.panel);
  if (pointer_valid) {
    const float x = pointer_x / desktop_scale;
    const float y = pointer_y / desktop_scale;
    if (pressed && !ui_->server_pointer_pressed && !server_window_collapsed_ &&
        !ui_->server_file_dialog_open && !ui_->server_drag.active &&
        !server_window_state::Contains(layout.bar, x, y) &&
        !server_window_state::Contains(layout.panel, x, y)) {
      SetServerPanelExpanded(false);
    }
    ui_->server_pointer_pressed = pressed;
  }
}

void GuiApplication::BindTrustedDeviceCallbacks(bool gallery_window) {
  const auto main = ui_->Window(gallery_window);
#ifdef _WIN32
  main->set_trust_enrollment_available(true);
#endif
  main->on_trust_action([this, main](
      slint::SharedString action, slint::SharedString id, slint::SharedString key) {
    const auto message = [this](const char* text) {
      return UiText(localization::Literal(text, localization_language_index_));
    };
    const auto dual = [&](const char* zh, const char* en) {
      return UiText(localization_language_index_ == 0 || localization_language_index_ == 3
          ? zh : en);
    };
    const auto code_error = [&](const char* zh, const char* en) {
      main->set_trusted_devices_error(dual(zh, en));
    };
    const auto code_notice = [&](const char* zh, const char* en) {
      main->set_trusted_devices_notice(dual(zh, en));
    };
    const bool copying = action == "copy";
    const auto set_error = [&](const char* text) {
      if (copying) main->set_trust_copy_error(message(text));
      else main->set_trusted_devices_error(message(text));
    };
    if (copying || action == "open" || action == "close") {
      main->set_trust_copy_error("");
      main->set_trust_copy_notice("");
    }
    if (!copying) {
      main->set_trusted_devices_error("");
      main->set_trusted_devices_notice("");
    }
    if (action == "open" || action == "close") {
      // One pairing covers remote desktop and keyboard sharing; sharing is
      // dropped below only when the LAN prerequisites are missing, so the
      // dialog no longer asks the user to pick permissions.
      main->set_trust_pairing_input("");
      SyncTrustedDevices();
      return;
    }
    if (!trusted_devices_) {
      set_error("无法读取设备身份或可信列表，请修复后再启用。");
      return;
    }
    if (action == "edit") {
#ifdef _WIN32
      const std::string input(main->get_trust_pairing_input());
      if (auto request = TrustedDevices::ParseEnrollmentRequest(input))
        main->set_trusted_devices_notice(UiText(
            std::string(localization_language_index_ == 0 ? "请核对控制端指纹：" : "Verify controller fingerprint: ") +
            TrustedDevices::Fingerprint(request->device.public_key)));
      else if (auto grant = trusted_devices_->OpenEnrollmentGrant(input))
        main->set_trusted_devices_notice(UiText(
            std::string(localization_language_index_ == 0 ? "请核对被控端 ID 与指纹：" : "Verify host ID and fingerprint: ") +
            grant->host.device_id + " / " + TrustedDevices::Fingerprint(grant->host.public_key)));
#endif
      return;
    }
    try {
      if (copying) {
        const auto text = trusted_devices_->PairingInfo(client_id_, GetHostName());
        if (SDL_SetClipboardText(text.c_str()))
          main->set_trust_copy_notice(message("配对信息已复制。"));
        else set_error("无法访问剪贴板，请重试。");
#ifdef _WIN32
      } else if (action == "enrollment-request") {
        const std::string id = std::strlen(client_id_) == 9 ? client_id_ : "";
        const auto endpoint = PairingEndpoint();
        if (id.empty() && !endpoint) {
          code_error("请先启用内网直连或等 medesk 取得设备 ID。", "Enable LAN connections or wait for a device ID.");
          return;
        }
        const auto request = trusted_devices_->CreateUnifiedRequest(id, GetHostName(), endpoint);
        if (!SDL_SetClipboardText(request.c_str())) {
          code_error("无法写入剪贴板。", "Cannot write to the clipboard.");
          return;
        }
        code_notice("申请码已复制，请在被控电脑上粘贴。", "Request copied. Paste it on the host PC.");
      } else if (action == "enrollment-issue") {
        const auto request_code = std::string(main->get_trust_pairing_input());
        const auto request = TrustedDevices::ParseEnrollmentRequest(request_code);
        // Pairing is a single authorization: a trusted device may use the
        // remote desktop and keyboard sharing. Only the LAN-only capability is
        // dropped, and only when the two computers cannot reach each other.
        bool desktop = true;
        bool share = true;
        if (!request ||
            request->device.public_key == trusted_devices_->PublicKey()) {
          code_error("请粘贴另一台电脑的申请码，并核对指纹。", "Paste the other PC’s request and verify its fingerprint.");
          return;
        }
        const auto endpoint = request->endpoint
            ? PairingEndpoint(request->endpoint.ip) : TrustedDevices::LocalEndpoint{};
        // One pairing grants both capabilities when possible. If keyboard/mouse
        // sharing is unavailable, fall back to remote desktop instead of
        // rejecting the whole pairing; keep the user informed.
        if (share && (!endpoint || endpoint.deskflow_pin.empty() ||
                      request->endpoint.deskflow_pin.empty())) {
          if (desktop) {
            share = false;
            code_notice("键鼠共享需两台都装 Deskflow 且在同一 IPv4 内网；本次仅授权远程桌面。",
                        "Sharing needs Deskflow on both PCs and the same IPv4 LAN; granted remote desktop only.");
          } else {
            code_error("键鼠共享需两台电脑装有 Deskflow 组件并处在同一 IPv4 内网。",
                       "Sharing requires both Deskflow components on the same IPv4 LAN.");
            return;
          }
        }
        // A paired device is trusted for both paths whenever the host has a
        // cloud identity. The grant carries the host password encrypted to
        // that device's key, so later Internet connections need no prompt.
        // Trusted-only mode stays the switch that rejects unknown controllers
        // at connect time; it is no longer a precondition for password-free
        // access by an explicitly approved device.
        const bool cloud = desktop && !config_center_->IsSelfHosted() &&
            signal_connected_ && std::strlen(client_id_) == 9;
        if (desktop && !cloud && !endpoint) {
          code_error("请启用内网直连，或等待信令服务连接后再签发。",
                     "Enable LAN, or wait for the signaling service before issuing.");
          return;
        }

        auto identity = cloud ? settings_.ActiveIdentity() : std::string{};
        struct ClearIdentity {
          std::string& value;
          ~ClearIdentity() { OPENSSL_cleanse(value.data(), value.size()); }
        } clear_identity{identity};
        if (cloud) {
          std::lock_guard lock(password_change_mutex_);
          if (password_change_pending_ || credential_recovery_in_progress_ ||
              identity.size() != 16 || identity[9] != '@' || identity.substr(0, 9) != client_id_) {
            code_error("设备身份尚未就绪，请稍后重试。", "The device identity is not ready; try again shortly.");
            return;
          }
        }
        auto approved = trusted_devices_->Find(request->device.public_key).value_or(request->device);
        if (!trusted_devices_->Contains(approved.public_key)) approved.desktop_in = approved.desktop_out = false;
        // Preserve permissions in the other direction. A changed endpoint needs a fresh approval
        // before it can replace the other direction's pin.
        if ((approved.share_out || approved.lan_desktop_out) && request->endpoint &&
            approved.endpoint != request->endpoint) {
          code_error("对方内网身份有变化。请先移除此记录，再重新配对。",
                     "The peer’s LAN identity changed. Remove its old entry before pairing again.");
          return;
        }
        approved.desktop_in = desktop;
        approved.lan_desktop_in = desktop && bool(endpoint) && bool(request->endpoint);
        approved.share_in = share;
        if (request->endpoint) approved.endpoint = request->endpoint;
        if (approved != trusted_devices_->Find(approved.public_key).value_or(TrustedDevices::Device{}) &&
            !AddTrustedDevice(approved)) {
          code_error("无法保存授权。", "Could not save device authorization.");
          return;
        }
        if (trusted_devices_->Find(approved.public_key) != approved) {
          code_notice("正等待被控服务确认。请保留申请码，稍后再次点签发。",
                      "Waiting for host service confirmation. Keep the request and click issue again shortly.");
          return;
        }
        if (cloud) {
          if (!config_center_->MedeskEnrollmentGuard() &&
              (config_center_->SetMedeskEnrollmentGuard(true) != 0 || !PublishSharedIdentity(true))) {
            code_error("未能保存远控信任策略。", "Could not persist remote desktop policy.");
            return;
          }
          if (managed_host_frontend_ &&
              (!pending_local_config_.is_null() ||
               local_host_status_.values.value("config", std::string{}).find("medesk_enrollment_guard=true") == std::string::npos)) {
            code_notice("被控服务正在保存策略，请稍后再签发。", "Wait for the host service before issuing.");
            return;
          }
        }
        const auto code = trusted_devices_->CreateUnifiedGrant(request_code,
            std::strlen(client_id_) == 9 ? client_id_ : "", GetHostName(),
            cloud ? config_center_->GetDefaultServerHost() : std::string{},
            cloud ? static_cast<unsigned>(config_center_->GetDefaultSignalServerPort()) : 0,
            cloud ? std::string_view(identity).substr(10) : std::string_view{},
            endpoint, desktop, share);
        if (code.empty() || !SDL_SetClipboardText(code.c_str())) {
          code_error("配对码未复制，请重试。", "Could not copy the pairing code.");
          return;
        }
        main->set_trust_pairing_input("");
        code_notice("已复制配对码。请交给刚批准的控制端导入。", "Pairing code copied. Import it on the approved controller.");
#endif
      } else if (action == "import") {
        const auto input = std::string(main->get_trust_pairing_input());
        if (input.empty()) return;
#ifdef _WIN32
        if (auto grant = trusted_devices_->OpenEnrollmentGrant(input)) {
          auto host = grant->host;
          const bool cloud = !grant->password.empty();
          const bool correct_server = !config_center_->IsSelfHosted() &&
              grant->server_host == config_center_->GetDefaultServerHost() &&
              grant->server_port == static_cast<unsigned>(config_center_->GetDefaultSignalServerPort());
          if ((cloud && !correct_server) ||
              host.public_key == trusted_devices_->PublicKey()) {
            code_error("此配对码不属于当前默认服务器，或指向本机。",
                       "This pairing code is for another server, or points at this device.");
            return;
          }
          const auto saved = trusted_devices_->Find(host.public_key);
          if (!grant->unified && saved &&
              (saved->endpoint || !saved->desktop_in || !saved->desktop_out)) {
            code_error("此设备已有统一授权，请用新版配对码。", "Use a unified pairing code for this device.");
            return;
          }
          if (grant->unified && saved) {
            if (saved->share_in && host.endpoint && saved->endpoint != host.endpoint) {
              code_error("此设备另一个方向的指纹不一致，请先移除再配对。",
                         "The peer has a different fingerprint for the other direction. Remove and pair again.");
              return;
            }
            host.desktop_in = saved->desktop_in;
            host.lan_desktop_in = saved->lan_desktop_in;
            host.share_in = saved->share_in;
            if (!host.endpoint && host.share_in) host.endpoint = saved->endpoint;
          }
          const bool exact_host = saved == host;
          for (const auto& known : trusted_devices_->List()) {
            if (!host.device_id.empty() && known.device_id == host.device_id && known.public_key != host.public_key) {
              code_error("该 ID 已有不同的指纹，不能覆盖。", "This ID is pinned to a different fingerprint.");
              return;
            }
          }
          // The grant was explicitly imported on the controller; no host
          // configuration or clipboard ever stores the plaintext password.
          if (!exact_host && !AddTrustedDevice(host)) {
            code_error("无法登记被控设备。", "Could not add the host to trusted devices.");
            return;
          }
          // Pairing only authorizes the device. The connection password stays
          // a user decision: it is asked once and remembered only when
          // "remember password" is selected on that connection.
          if (trusted_devices_->Find(host.public_key) != host) {
            code_notice("设备已登记；若服务正在同步，请稍后再导入配对码。",
                        "If the service is synchronizing, wait and import the pairing code again.");
            return;
          }
          if (grant->unified && host.endpoint && (host.lan_desktop_out || host.share_out)) {
            const Thumbnail::LanTarget target{host.endpoint.ip, host.endpoint.lan_id, host.endpoint.port};
            thumbnail_->SaveToThumbnail(nullptr, 0, 0, Thumbnail::LanRecordId(target.device_id),
                                       host.name, "", HostPlatform::Windows, &target);
            reload_recent_connections_ = true;
          }
          main->set_trust_pairing_input("");
          code_notice("配对完成。内网使用设备卡片；若已授权互联网远控，也可直接输入 ID。",
                      "Paired. Use the LAN card, or enter the ID if Internet desktop was granted.");
          SyncTrustedDevices();
          return;
        }
        const auto request = TrustedDevices::ParseEnrollmentRequest(input);
        if (request && request->unified) {
          code_notice("这是申请码。请勾选权限，再点「授权并签发」。",
                      "This is a request. Select permissions and click Approve and issue.");
          return;
        }
        const auto device = request ? std::optional{request->device} : TrustedDevices::ParsePairingInfo(input);
#else
        const auto device = TrustedDevices::ParsePairingInfo(input);
#endif
        if (!device) {
          set_error("配对信息无效，请从控制端重新复制。");
          return;
        }
        // The Add action approves the current input. Import only updates the
        // list; a live connection must still complete its own authentication.
        const bool existing = trusted_devices_->Contains(device->public_key);
        if (existing ? PublishSharedIdentity() : AddTrustedDevice(*device)) {
          main->set_trusted_devices_notice(message(existing
              ? "已在可信列表中" : "已加入可信设备。"));
          main->set_trust_pairing_input("");
        } else set_error("无法更新可信设备，请检查列表容量和存储权限后重试。");
#ifdef _WIN32
      } else if (action == "receive-share") {
        if (main->get_lan_mode()) {
          main->set_trusted_devices_open(false);
          DeskflowAction("receiver-key", std::string(key));
        } else code_error("请先切换到内网。", "Switch to LAN mode first.");
      } else if (action == "revoke-desktop" || action == "revoke-share") {
        if (auto record = trusted_devices_->Find(std::string(key))) {
          if (action == "revoke-desktop") {
            MedeskForgetCredential(record->device_id);
            record->desktop_in = record->desktop_out = record->lan_desktop_in = record->lan_desktop_out = false;
          } else record->share_in = record->share_out = false;
          if (!AddTrustedDevice(*record)) code_error("无法保存权限。", "Could not update permissions.");
        }
#endif
      } else if (action == "remove") {
        for (const auto& saved : trusted_devices_->List())
          if (saved.public_key == std::string(key)) MedeskForgetCredential(saved.device_id);
        if (!RemoveTrustedDevice(std::string(key))) {
          set_error("无法更新可信设备，请检查列表容量和存储权限后重试。");
        }
      } else if (action == "add" && !TrustController(std::string(id), std::string(key))) {
        set_error("无法更新可信设备，请检查列表容量和存储权限后重试。");
      }
    } catch (const std::exception&) {
      set_error(copying ? "无法复制配对信息，请重试。"
                        : "无法更新可信设备，请检查列表容量和存储权限后重试。");
    }
    SyncTrustedDevices();
  });
}

void GuiApplication::SyncTrustedDevices() {
  if (!ui_->main->get_trusted_devices_open()) return;
  std::vector<ui::TrustedDeviceEntry> saved, candidates;
  if (trusted_devices_) {
    for (const auto& device : trusted_devices_->List()) saved.push_back(TrustRow(device));
    for (const auto& id : ConnectedControllers())
      if (const auto device = VerifiedController(id);
          device && !trusted_devices_->Contains(device->public_key))
        candidates.push_back(TrustRow(*device, id));
  }
  std::sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) {
    return std::string(a.remote_id) < std::string(b.remote_id);
  });
  std::string signature = trusted_devices_ ? "ready" : "unavailable";
  for (const auto* rows : {&saved, &candidates}) {
    signature += "|";
    for (const auto& device : *rows)
      signature += std::string(device.remote_id) + '\0' + std::string(device.public_key) + '\0' +
          std::string(device.display_name) + '\0' + std::string(device.device_id) + '\0' +
          (device.desktop ? "D" : "-") + (device.share ? "S" : "-") + (device.receive_share ? "R" : "-");
  }
  if (signature != ui_->trusted_device_signature) {
    // Tick runs frequently. Hash keys and update Slint only when the rows change.
    for (auto* rows : {&saved, &candidates})
      for (auto& device : *rows)
        device.fingerprint = TrustFingerprint(TrustedDevices::Fingerprint(std::string(device.public_key)));
    ui_->trusted_device_model->set_vector(std::move(saved));
    ui_->trust_candidate_model->set_vector(std::move(candidates));
    ui_->trusted_device_signature = std::move(signature);
    const auto fingerprint = TrustFingerprint(trusted_devices_ ? trusted_devices_->Fingerprint() : "");
    for (auto& window : {ui_->main}) {
      window->set_trusted_devices(ui_->trusted_device_model);
      window->set_trust_candidates(ui_->trust_candidate_model);
      window->set_device_fingerprint(fingerprint);
    }
  }
  if (!trusted_devices_) {
    for (auto& window : {ui_->main})
      window->set_trusted_devices_error(UiText(localization::Literal(
          "无法读取设备身份或可信列表，请修复后再启用。", localization_language_index_)));
  }
}

void GuiApplication::SyncServerWindow() {
  // The connection map is authoritative. Lifecycle flags record callback
  // intent, but callbacks for different controllers can cross each other, so
  // the final decision must reflect the current connected-controller set.
  need_to_create_server_window_.exchange(false, std::memory_order_acq_rel);
  need_to_destroy_server_window_.exchange(false, std::memory_order_acq_rel);
  bool has_connected_controller = false;
  {
    std::shared_lock lock(connection_status_mutex_);
    has_connected_controller =
        std::any_of(connection_status_.begin(), connection_status_.end(),
                    [](const auto& entry) {
                      return entry.second == MiniRtcConnectionStatus::MiniRtcConnectionConnected;
                    });
  }

  // Privacy protects local display output while preserving capture.
  // Keep the panel alive throughout privacy transitions so remote
  // controllers can still see and operate it without resetting its UI state.
  bool show_controller_window = has_connected_controller;
#if !defined(_WIN32) && !defined(__APPLE__) && !(defined(__linux__) && !defined(__OHOS__))
  // Preserve the existing panel behavior on other platforms.
  const auto privacy_status = privacy_.Snapshot();
  const bool privacy_covering = privacy_status.overlay_active ||
      privacy_status.state == PrivacyState::starting ||
      privacy_status.state == PrivacyState::stopping;
  show_controller_window = show_controller_window && !privacy_covering;
#endif
  if (show_controller_window && !ui_->server) {
    ui_->server.emplace(ui::ServerWindow::create());
    ui_->server_bar.emplace(ui::ServerStatusBar::create());
    RegisterFontAwesome((*ui_->server)->window());
    RegisterFontAwesome((*ui_->server_bar)->window());
    (*ui_->server)->set_controllers(ui_->controller_model);
    server_window_collapsed_ = true;
    ui_->server_display = DisplayForSlintWindow(ui_->main->window());
    ui_->server_anchor = 0.3f;
    ui_->server_drag.active = false;
    ui_->server_drag_moved = false;
    ui_->server_pointer_pressed = false;
    ui_->server_suspended_for_dialog = false;
    BindServerCallbacks();
    ui_localization::ApplyServerStrings(*ui_->server, localization_language_index_);
    ui_localization::ApplyServerStrings(*ui_->server_bar, localization_language_index_);
    server_window_created_ = true;
    server_window_inited_ = true;
  }
  if (!show_controller_window && ui_->server) {
    (*ui_->server)->hide();
    (*ui_->server_bar)->hide();
    // Keep handles alive until the pending native file dialog completes.
    if (ui_->server_file_dialog_open) {
      server_window_collapsed_ = true;
      (*ui_->server_bar)->set_expanded(false);
      (*ui_->server)->set_confirming_disconnect(false);
      ui_->server_suspended_for_dialog = true;
      return;
    }
    ui_->server.reset();
    ui_->server_bar.reset();
    ui_->server_drag.active = false;
    server_window_created_ = false;
    server_window_inited_ = false;
  }
  if (!ui_->server) return;
  if (ui_->server_suspended_for_dialog) {
    ui_->server_suspended_for_dialog = false;
  }

  std::vector<ui::ControllerEntry> controllers;
  {
    std::shared_lock lock(connection_status_mutex_);
    controllers.reserve(connection_status_.size());
    for (const auto& [id, status] : connection_status_) {
      if (status != MiniRtcConnectionStatus::MiniRtcConnectionConnected) continue;
      const auto host = connection_host_names_.find(id);
      const std::string name =
          host != connection_host_names_.end() && !host->second.empty()
              ? host->second : id;
      controllers.push_back({UiText(id), UiText(name)});
    }
  }
  // Stable ordering and model identity preserve radio selection, hover and
  // scrolling while the 16 ms UI timer reconciles asynchronous peer events.
  std::sort(controllers.begin(), controllers.end(), [](const auto& a, const auto& b) {
    return std::string(a.remote_id) < std::string(b.remote_id);
  });
  std::vector<std::string> ids;
  std::string signature;
  for (const auto& controller : controllers) {
    ids.emplace_back(controller.remote_id);
    signature += std::string(controller.remote_id) + '\0' +
                 std::string(controller.display_name) + '\0';
  }
  if (ids != ui_->controller_ids) (*ui_->server)->set_confirming_disconnect(false);
  ui_->controller_ids = std::move(ids);
  if (signature != ui_->controller_model_signature) {
    ui_->controller_model->set_vector(std::move(controllers));
    ui_->controller_model_signature = std::move(signature);
  }
  const int selected = server_window_state::ReconcileSelectedController(
      ui_->controller_ids, &selected_server_remote_id_);
  (*ui_->server)->set_selected_controller(selected);
  (*ui_->server_bar)->set_controller_count(static_cast<int>(ui_->controller_ids.size()));
  ui_localization::ApplyServerStrings(*ui_->server, localization_language_index_);
  ui_localization::ApplyServerStrings(*ui_->server_bar, localization_language_index_);
  (*ui_->server)->set_sending_file(transfers_.global_state().file_sending_.load());
  PositionServerWindows();
  const auto show_prepared = [](slint::Window& window) {
    if (window.is_visible() || !NativeWindowReady(window)) return;
#if _WIN32
    if (!ConfigureWindowsServerWindow(window)) return;
#endif
    window.show();
  };
  show_prepared((*ui_->server_bar)->window());
  if (!server_window_collapsed_) show_prepared((*ui_->server)->window());
}

void GuiApplication::CancelFileTransfer(uint32_t file_id) {
  using Status = RemoteSession::FileTransferStatus;
  const auto found = ui_->transfer_notifications.find(file_id);
  if (found == ui_->transfer_notifications.end()) return;
  auto& info = found->second.info;
  if (info.receiving || (info.status != Status::Queued && info.status != Status::Sending))
    return;
  if (transfers_.CancelSend(file_id)) {
    info.status = Status::Cancelling;
    info.rate_bps = 0;
  }
}

std::string GuiApplication::FileManagerPeerName(const std::string& remote) {
  Thumbnail::RecentConnection device{};
  device.remote_id = remote;
  if (const auto props = FindRemoteSession(remote)) {
    if (const auto direct = props->lan_session_) {
      device.remote_id = Thumbnail::LanRecordId(direct->target.device_id);
    }
    std::lock_guard lock(props->remote_version_mutex_);
    device.remote_host_name = props->remote_host_name_;
  } else {
    std::shared_lock lock(connection_status_mutex_);
    if (const auto host = connection_host_names_.find(remote);
        host != connection_host_names_.end())
      device.remote_host_name = host->second;
  }
  if (device.remote_host_name.empty() || device.remote_host_name == "unknown") {
    for (const auto& [_, recent] : recent_connections_) {
      if (recent.remote_id == device.remote_id) {
        device.remote_host_name = recent.remote_host_name;
        break;
      }
    }
  }
  const auto name = settings_.RecentConnectionDisplayName(device);
  // Keep transport IDs out of the header while peer information is arriving.
  return name == device.remote_id ? std::string{} : name;
}

void GuiApplication::OpenFileManager(const std::string& remote) {
  if (!transfers_.OpenBrowser(remote)) return;
  if (!transfers_.BrowserSupported(remote)) {
    // Host information from older clients omits the capability. Use their
    // existing file protocol and picker directly, without a directory RPC.
    const auto generation = transfers_.browser().Generation(remote);
    OpenFileDialog(std::string(localization::select_file[localization_language_index_]),
        [this, remote, generation](std::string path) {
          if (path.empty() || !transfers_.BrowserConnected(remote) ||
              transfers_.browser().Generation(remote) != generation) return;
          const auto props = FindRemoteSession(remote);
          transfers_.ProcessSelectedFile(path, props,
              props ? props->file_label_ : file_label_, remote);
        });
    return;
  }
  auto& browser = ui_->file_browsers[remote];
  if (browser && !browser->Tick()) browser.reset();
  if (!browser) {
    const bool controller = static_cast<bool>(FindRemoteSession(remote));
    browser = std::make_unique<FileBrowserWindow>(transfers_, remote, controller,
        localization_language_index_);
  }
  browser->SetPeerName(FileManagerPeerName(remote));
  browser->Show();
  SyncFileTransferNotifications();
}

void GuiApplication::SyncFileTransferNotifications() {
  using Status = RemoteSession::FileTransferStatus;
  using namespace transfer_notification;
  std::map<uint32_t, RemoteSession::FileTransferInfo> files;
  const auto collect = [&](FileTransferState& state) {
    std::lock_guard lock(state.file_transfer_list_mutex_);
    for (const auto& info : state.file_transfer_list_)
      if (!info.receiving) files.emplace(info.file_id, info);
  };
  collect(transfers_.global_state());
  {
    std::shared_lock lock(remote_sessions_mutex_);
    for (const auto& [_, props] : remote_sessions_) {
      if (props) collect(props->file_transfer_);
    }
  }
  // Retain the last progress independently of session lifetime. Results stay
  // visible until dismissed or presented in the browser, even after disconnect.
  for (const auto& [id, info] : files)
    ui_->transfer_notifications[id].info = info;
  std::erase_if(ui_->transfer_notifications, [&](auto& item) {
    // Progress belongs to the sender. Remove any cached receive popup as well,
    // regardless of window visibility, peer version or final transfer status.
    if (item.second.info.receiving) {
      if (item.second.window) (*item.second.window)->hide();
      return true;
    }
    if ((!item.second.presentation.dismissed && !item.second.presentation.result_seen) ||
        files.count(item.first)) return false;
    if (item.second.window) (*item.second.window)->hide();
    return true;
  });
  if (ui_->transfer_notifications.empty()) {
    ui_->transfer_display = 0;
    return;
  }
  if (!ui_->transfer_display) {
    const auto& anchor = ui_->stream && (*ui_->stream)->window().is_visible()
        ? (*ui_->stream)->window()
        : ui_->main->window();
    ui_->transfer_display = DisplayForSlintWindow(anchor);
  }
  SDL_Rect bounds{};
  if (!SDL_GetDisplayUsableBounds(ui_->transfer_display, &bounds)) {
    ui_->transfer_display = SDL_GetPrimaryDisplay();
    if (!SDL_GetDisplayUsableBounds(ui_->transfer_display, &bounds)) return;
  }
#if defined(__APPLE__)
  const float desktop_scale = 1;
#else
  const float desktop_scale = std::max(0.01f, SDL_GetDisplayContentScale(ui_->transfer_display));
#endif
  const float screen_x = bounds.x / desktop_scale;
  const float screen_y = bounds.y / desktop_scale;
  const float screen_width = bounds.w / desktop_scale;
  const float screen_height = bounds.h / desktop_scale;
  const auto layout = Fit(screen_width, screen_height);
  size_t slot = 0;
  for (auto& [id, notification] : ui_->transfer_notifications) {
    auto& info = notification.info;
    if (!files.count(id) && info.status != Status::Completed &&
        info.status != Status::Failed && info.status != Status::Cancelled) {
      info.status = Status::Failed;
      info.rate_bps = 0;
    }
    const bool completed = info.status == Status::Completed;
    const bool failed = info.status == Status::Failed;
    const auto browser = ui_->file_browsers.find(info.remote_id);
    const bool in_browser = browser != ui_->file_browsers.end() && browser->second->PresentsTransfers();
    const bool result_presented = in_browser && browser->second->PresentsResult(id, info.status);
    if (!notification.presentation.ShowNotification(in_browser, result_presented) ||
        slot >= layout.capacity()) {
      if (notification.window) {
        (*notification.window)->hide();
        notification.window.reset();
      }
      continue;
    }
    const bool created = !notification.window;
    if (created) {
      notification.window.emplace(ui::FileTransferNotification::create());
      RegisterFontAwesome((*notification.window)->window());
      const auto dismiss = [this, id] {
        const auto found = ui_->transfer_notifications.find(id);
        if (found == ui_->transfer_notifications.end()) return;
        found->second.presentation.dismissed = true;
        if (found->second.window) (*found->second.window)->hide();
      };
      (*notification.window)->on_dismissed(dismiss);
      (*notification.window)->on_cancel_requested([this, id] { CancelFileTransfer(id); });
      (*notification.window)->window().on_close_requested([dismiss] {
        dismiss();
        return slint::CloseRequestResponse::KeepWindowShown;
      });
    }
    auto& component = *notification.window;
    ui::FileTransferEntry entry;
    entry.name = UiText(info.file_name);
    switch (info.status) {
      case Status::Queued: entry.status = UiText(localization::queued[localization_language_index_]); break;
      case Status::Sending: entry.status = UiText(localization::sending[localization_language_index_]); break;
      case Status::Receiving: entry.status = UiText(localization::receiving[localization_language_index_]); break;
      case Status::Completed: entry.status = UiText(localization::completed[localization_language_index_]); break;
      case Status::Failed: entry.status = UiText(localization::failed[localization_language_index_]); break;
      case Status::Cancelling: entry.status = UiText(localization::cancelling[localization_language_index_]); break;
      case Status::Cancelled: entry.status = UiText(localization::cancelled[localization_language_index_]); break;
    }
    entry.progress = completed ? 1.0f : info.file_size == 0 ? 0.0f
        : std::clamp(static_cast<float>(info.sent_bytes) / info.file_size, 0.0f, 1.0f);
    entry.speed = UiText(FormatTransferRate(info.rate_bps));
    entry.size = UiText(FormatFileSize(info.sent_bytes) + " / " + FormatFileSize(info.file_size));
    component->set_entry(entry);
    auto display_id = info.remote_id;
    std::erase_if(display_id, [](unsigned char c) { return c < '0' || c > '9'; });
    component->set_remote_id(UiText(display_id));
    component->set_heading(UiText(localization::file_sending_progress[localization_language_index_]));
    component->set_transferring(info.status == Status::Sending);
    component->set_completed(completed);
    component->set_failed(failed);
    component->set_cancelled(info.status == Status::Cancelled || info.status == Status::Cancelling);
    component->set_can_cancel(info.status == Status::Queued || info.status == Status::Sending);
    component->set_cancel_text(UiText(localization::cancel[localization_language_index_]));
    auto& window = component->window();
    const auto size = window.size();
    const float scale = std::max(window.scale_factor(), 0.01f);
    if (created || std::abs(size.width / scale - layout.width) > 0.5f ||
        std::abs(size.height / scale - layout.height) > 0.5f) {
      window.set_size(slint::LogicalSize({layout.width, layout.height}));
    }
    const auto position = Place(layout, screen_x, screen_y, screen_width, screen_height, slot++);
    if (CanUseGlobalPointerPosition()) {
      const auto current = window.position();
#if defined(__APPLE__)
      if (created || std::abs(current.x / scale - position.x) > 0.5f ||
          std::abs(current.y / scale - position.y) > 0.5f)
        window.set_position(slint::LogicalPosition({position.x, position.y}));
#else
      const auto x = static_cast<int32_t>(std::lround(position.x * desktop_scale));
      const auto y = static_cast<int32_t>(std::lround(position.y * desktop_scale));
      if (created || current.x != x || current.y != y)
        window.set_position(slint::PhysicalPosition({x, y}));
#endif
    }
    if (!window.is_visible()) {
      // Wait until native placement and focus restoration can be synchronous.
      if (!NativeWindowReady(window)) continue;
#if _WIN32
      // Tool windows stay out of Alt-Tab and must not interrupt remote input.
      const auto configure = [&] {
        const HWND hwnd = window.win32_hwnd();
        if (!hwnd) return;
        SetWindowLongPtr(hwnd, GWL_EXSTYLE,
            (GetWindowLongPtr(hwnd, GWL_EXSTYLE) | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE) & ~WS_EX_APPWINDOW);
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED | SWP_NOACTIVATE);
      };
      configure();
#endif
#if defined(__APPLE__)
      ShowFileTransferNotification(window.appkit_view(), [&window] { window.show(); });
#else
      component->show();
#endif
#if _WIN32
      configure();
#endif
    }
  }
  if (slot == 0) ui_->transfer_display = 0;
}

bool GuiApplication::ValidateSelfHostedSettingsFromUi(bool gallery_window) {
  auto& main = ui_->Window(gallery_window);
  const auto input = std::string(main->get_server_host());
  MiniRtcSignalServerAddress address{};
  if (MiniRtcParseSignalServerAddress(input.data(), input.size(), &address) != 0) {
    main->set_self_host_settings_error(UiText(
        localization::self_hosted_address_invalid[localization_language_index_]));
    return false;
  }
  const auto port = address.port ? std::optional<int>(address.port) : ParsePort(main->get_server_port());
  if (!port) {
    main->set_self_host_settings_error(UiText(
        localization::self_hosted_port_invalid[localization_language_index_]));
    return false;
  }
  main->set_server_host(UiText(std::string(address.host) + address.target));
  main->set_server_port(UiText(std::to_string(*port)));
  main->set_self_host_settings_error("");
  return true;
}

bool GuiApplication::SaveSettingsFromUi(bool gallery_window) {
#ifdef _WIN32
  // A later setter can fail after earlier values were persisted. Reconcile
  // with the host on the next status even when no config request was sent.
  if (managed_host_frontend_)
    local_host_status_.config_dirty = local_host_status_.identity_dirty = true;
#endif
  const auto previous_server = GetSignalServerSettings(*config_center_);
  const bool previous_ip_enabled = config_center_->IsIpDirectEnabled();
  const auto previous_connection_mode = config_center_->GetConnectionMode();
  auto& main = ui_->Window(gallery_window);
  main->set_settings_save_error("");
  if ((!main->get_trusted_devices_only() ||
       (main->get_medesk_confirm_each_time() && !config_center_->MedeskConfirmEachTime())) &&
      config_center_->MedeskEnrollmentGuard()) {
    main->set_settings_save_error(UiText(localization_language_index_ == 0
        ? "已签发免输密码配对码。先在本机更换远控密码，再修改此安全设置。"
        : "Change this PC's remote access password before changing this security setting."));
    return false;
  }
  if (main->get_trusted_devices_only() && !trusted_devices_) {
    main->set_settings_save_error(UiText(localization::Literal(
        "无法读取设备身份或可信列表，请修复后再启用。", localization_language_index_)));
    return false;
  }
  const bool has_endpoint = main->get_self_hosted_enabled() ||
      !std::string(main->get_server_host()).empty() ||
      !std::string(main->get_server_port()).empty();
  if (has_endpoint && !ValidateSelfHostedSettingsFromUi(gallery_window)) {
    main->set_settings_tab(0);
    main->set_self_host_settings_open(true);
    return false;
  }
  if ((has_endpoint && config_center_->SetServerEndpoint(
          std::string(main->get_server_host()), *ParsePort(main->get_server_port())) != 0) ||
      config_center_->SetSelfHosted(main->get_self_hosted_enabled()) != 0) {

    main->set_self_host_settings_error(UiText(
        localization::self_hosted_save_failed[localization_language_index_]));
    main->set_settings_tab(0);
    main->set_self_host_settings_open(true);
    return false;
  }
  if (config_center_->SetIpDirectEnabled(main->get_ip_direct_enabled_draft()) != 0) {

    main->set_settings_save_error(UiText(
        localization::Literal("无法保存 IP 连接设置，请重试。", localization_language_index_)));
    return false;
  }
#if defined(_WIN32) || defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
  if (config_center_->SetLockOnDisconnect(main->get_lock_on_disconnect_enabled()) != 0) {

    main->set_settings_save_error(UiText(
        localization::Literal("无法保存断开后锁屏设置，请重试。", localization_language_index_)));
    return false;
  }
#endif
  if (config_center_->SetPrivacyLocalUnlock(main->get_privacy_local_unlock_allowed()) != 0) {

    main->set_settings_save_error(UiText(
        localization::Literal("无法保存隐私屏解锁设置，请重试。", localization_language_index_)));
    return false;
  }
  const int medesk_resolution = main->get_vdd_resolution_available()
      ? main->get_vdd_resolution() : main->get_medesk_resolution();
  if (config_center_->SetMedeskConnectionPreferences(medesk_resolution,
                                                       main->get_medesk_confirm_each_time()) != 0) {

    main->set_settings_save_error(UiText(
        localization::Literal("保存失败，请重试", localization_language_index_)));
    return false;
  }
  const int vdd_resolution = main->get_vdd_resolution();
  if (config_center_->SetVddResolution(vdd_resolution) != 0) {
    main->set_settings_save_error(UiText(
        localization::Literal("保存失败，请重试", localization_language_index_)));
    return false;
  }
#ifdef _WIN32
  {
    // Persist the explicit virtual display mode so the VDD is provisioned in
    // this mode before any remote session starts (no in-session mode switch).
    const auto desired = MedeskDisplayPreference(vdd_resolution, {});
    crossdesk::SavePreferredVirtualDisplayMode(
        ValidDisplayResolution(desired) ? crossdesk::VirtualDisplayMode{desired.width, desired.height}
                                        : crossdesk::VirtualDisplayMode{});
  }
#endif
  try {
    const bool listen_all = main->get_lan_listen_all_draft();
    if (LanAvailable() && main->get_ip_direct_enabled_draft()) {
      lan_->SetListenAll(listen_all);
    } else if (lan_) {
      // Persist the preference without rebinding a disabled/stopping listener.
      if (listen_all != lan_->identity().listen_all())
        lan_->identity().SaveListenerMode(listen_all, {});
    } else if (listen_all != main->get_lan_listen_all()) {
      // Do not open/create an inactive identity when this preference is unchanged.
      lan::Identity identity(path_manager_->GetConfigPath() / "lan");
      identity.Load();
      if (listen_all != identity.listen_all())
        identity.SaveListenerMode(listen_all, {});
    }
  } catch (const std::exception& error) {
    if (config_center_->SetIpDirectEnabled(previous_ip_enabled) != 0 ||
        config_center_->SetConnectionMode(previous_connection_mode) != 0)
      LOG_ERROR("Failed to restore IP availability after listener settings failure");

    main->set_settings_tab(0);
    main->set_settings_save_error(
        main->global<ui::LanStrings>().invoke_error_message(UiText(error.what())));
    return false;
  }
  language_button_value_ =
      std::clamp(main->get_language_index(), 0, localization::kSystemLanguage);
  video_encode_format_button_value_ = std::clamp(main->get_codec_index(), 0, 1);
  enable_self_hosted_ = main->get_self_hosted_enabled();
#if !defined(__OHOS__)
  enable_autostart_ = main->get_autostart_enabled();
#endif
  enable_daemon_ = main->get_daemon_enabled();

  localization_language_ =
      static_cast<ConfigCenter::LANGUAGE>(language_button_value_);
  localization_language_index_ = localization::detail::ClampLanguageIndex(language_button_value_);
  config_center_->SetLanguage(localization_language_);
  privacy_.SetText(
      {localization::privacy_screen_unlock_hint[localization_language_index_],
       localization::privacy_screen_locked_hint[localization_language_index_],
       config_center_->IsPrivacyLocalUnlockAllowed()});
  config_center_->SetVideoEncodeFormat(
      static_cast<ConfigCenter::VIDEO_ENCODE_FORMAT>(
          video_encode_format_button_value_));
  config_center_->SetForceRelay(main->get_force_relay_enabled());
  main->set_force_relay_enabled(config_center_->IsForceRelay());
#if !defined(__OHOS__)
  bool identity_ready = true;
#ifdef _WIN32
  identity_ready = !enable_autostart_ || PrepareSharedGuiIdentity(false);
#endif
  if (!identity_ready || config_center_->SetAutostart(enable_autostart_) != 0) {
    enable_autostart_ = config_center_->IsEnableAutostart();
    main->set_autostart_enabled(enable_autostart_);
    main->set_settings_save_error(UiText(
#ifdef _WIN32
        localization::Literal("无法配置无人值守服务，请检查管理员权限和安装文件。", localization_language_index_)));
#else
        localization::Literal("保存失败，请重试", localization_language_index_)));
#endif
    return false;
  }
#endif
  if (config_center_->SetDaemon(enable_daemon_) != 0) {
    enable_daemon_ = config_center_->IsEnableDaemon();
    main->set_daemon_enabled(enable_daemon_);
    main->set_settings_save_error(UiText(
        localization::Literal("保存失败，请重试", localization_language_index_)));
    return false;
  }
  if (config_center_->SetSaveRemotePreviews(main->get_save_remote_previews()) != 0) {
    LOG_ERROR("Failed to save remote preview preference");
  }
  if (thumbnail_->SetSavePreviews(config_center_->IsSaveRemotePreviews()) != 0) {
    LOG_ERROR("Failed to clear saved remote previews");
  }
  reload_recent_connections_ = true;
#if defined(_WIN32) || defined(__APPLE__) || (defined(__linux__) && !defined(__OHOS__))
  if (config_center_->SetPrivacyScreen(main->get_privacy_on_connect_enabled()) !=
      0) {
    main->set_privacy_on_connect_enabled(
        config_center_->IsEnablePrivacyScreen());
  }
#endif

  const std::string path(main->get_file_save_path());
  std::memset(file_transfer_save_path_buf_, 0,
              sizeof(file_transfer_save_path_buf_));
  std::strncpy(file_transfer_save_path_buf_, path.c_str(),
               sizeof(file_transfer_save_path_buf_) - 1);
  config_center_->SetFileTransferSavePath(path);

  if (config_center_->SetTrustedDevicesOnly(main->get_trusted_devices_only()) != 0) {
    main->set_settings_save_error(UiText(localization::Literal(
        "无法保存可信设备设置，请重试。", localization_language_index_)));
    return false;
  }
  TickControllerTrust();
  if (!PublishSharedIdentity(true)) {
    main->set_settings_save_error(UiText(localization::Literal(
        "保存失败，请重试", localization_language_index_)));
    return false;
  }
  ApplySettingsFromConfig(previous_server !=
                          GetSignalServerSettings(*config_center_));
  ResetSettingsUi(gallery_window);
  return true;
}

void GuiApplication::ApplySettingsFromConfig(bool reconnect) {
  language_button_value_ = static_cast<int>(config_center_->GetLanguage());
  localization_language_index_ = localization::detail::ClampLanguageIndex(language_button_value_);
  localization_language_ = config_center_->GetLanguage();
  video_encode_format_button_value_ = static_cast<int>(config_center_->GetVideoEncodeFormat());
  enable_self_hosted_ = config_center_->IsSelfHosted();
  enable_autostart_ = config_center_->IsEnableAutostart();
  enable_daemon_ = config_center_->IsEnableDaemon();
  privacy_.SetText({localization::privacy_screen_unlock_hint[localization_language_index_],
       localization::privacy_screen_locked_hint[localization_language_index_],
       config_center_->IsPrivacyLocalUnlockAllowed()});
  const auto path = config_center_->GetFileTransferSavePath();
  std::snprintf(file_transfer_save_path_buf_, sizeof(file_transfer_save_path_buf_), "%s", path.c_str());
  const auto host = config_center_->GetSignalServerHost();
  std::snprintf(signal_server_ip_self_, sizeof(signal_server_ip_self_), "%s", host.c_str());
  const int port = config_center_->GetSignalServerPort();
  const auto port_text = port > 0 ? std::to_string(port) : std::string{};
  std::snprintf(signal_server_port_self_, sizeof(signal_server_port_self_), "%s", port_text.c_str());
  language_button_value_last_ = language_button_value_;
  video_encode_format_button_value_last_ = video_encode_format_button_value_;
  enable_self_hosted_last_ = enable_self_hosted_;
  enable_autostart_last_ = enable_autostart_;
  enable_daemon_last_ = enable_daemon_;
  file_transfer_save_path_last_ = path;
#if defined(__linux__) && !defined(__OHOS__)
  HeadlessConsole::Instance().SetLanguage(localization_language_index_);
#endif
  if (ui_) {
    ui_->localized_language = -1;
    for (const auto& window : {ui_->main})
      window->set_ip_direct_enabled(config_center_->IsIpDirectEnabled());
    if (!ui_->main->get_settings_open()) ResetSettingsUi();
  }
  ApplyLanSettings();
  if (reconnect && !HasActiveSession()) {
    // Tick recreates the peer after asynchronous cleanup, using the committed
    // configuration. Keep the application and its console running throughout.
    CloseAllRemoteSessions();
  } else {
    const bool av1 = config_center_->GetVideoEncodeFormat() ==
                     ConfigCenter::VIDEO_ENCODE_FORMAT::AV1;
    const auto turn = static_cast<MiniRtcTurnMode>(config_center_->GetTurnMode());
    if (av1 != params_.av1_encoding || turn != params_.turn_mode) {
      // Update the listening peer for incoming connections and the template
      // copied by ConnectTo for outgoing connections. Existing sessions retain
      // the codec/ICE snapshot with which they negotiated.
      if (!peer_ || PeerUpdateConnectionSettings(peer_, true, av1, turn) == 0) {
        params_.av1_encoding = av1;
        params_.turn_mode = turn;
      } else {
        LOG_ERROR("Failed to apply connection settings without reconnecting");
      }
    }
  }
}

#ifdef _WIN32
TrustedDevices::LocalEndpoint GuiApplication::PairingEndpoint(const std::string& peer) {
  if (!LanAvailable() || !lan_->listening()) return {};
  std::string ip = peer.empty() ? std::string(ui_->main->get_lan_listener_ip())
                                : DeskflowRuntime::LocalAddress(peer);
  const auto addresses = lan::LocalIpInterfaces(true);
  const auto allowed = [](const auto& a) { return deskflow_share::PrivateV4(a.address).has_value(); };
  if (std::none_of(addresses.begin(), addresses.end(), [&](const auto& entry) {
        return allowed(entry) && entry.address == ip;
      })) {
    if (!peer.empty()) return {};
    const auto first = std::find_if(addresses.begin(), addresses.end(), allowed);
    if (first == addresses.end()) return {};
    ip = first->address;
  }
  const auto pin = deskflow_ && deskflow_->available() ? deskflow_->fingerprint() : std::string{};
  return {ip, lan_->identity().id(), lan_->identity().CertificateFingerprint(),
          pin, lan_->PortFor(ip)};
}

bool GuiApplication::RemoteDesktopBusy() {
  {
    std::shared_lock lock(remote_sessions_mutex_);
    for (const auto& [_, session] : remote_sessions_) {
      if (!session || session->closing_) continue;
      using enum MiniRtcConnectionStatus;
      const auto status = session->connection_status_.load();
      if (status == MiniRtcConnectionConnected || status == MiniRtcConnectionConnecting ||
          status == MiniRtcConnectionGathering || status == MiniRtcConnectionIncorrectPassword)
        return true;
    }
  }
  return !ConnectedControllers().empty();
}

void GuiApplication::TickDeskflowPairing() {
  // The identity is generated locally, so sharing endpoints are exchanged even
  // when this build has no sharing engine: the peer then learns why, instead
  // of waiting for a pairing that would never arrive.
  if (!deskflow_ || !lan_ || !trusted_devices_)
    return;
  std::string pin;
  try {
    pin = deskflow_->fingerprint();
  } catch (const std::exception& error) {
    LOG_WARN("Cannot read the keyboard sharing identity: {}", error.what());
    return;
  }
  // A LAN-only installation never logs into the signal server, so it has no
  // 9-digit cloud ID. Sharing must not depend on a cloud login: such a device
  // simply announces itself without an ID, and peers match it by its signed
  // LAN identity instead.
  const std::string device_id =
      std::strlen(client_id_) == 9 ? std::string(client_id_) : std::string{};

  const auto build = [&](const std::string& peer_address) {
    std::string address = peer_address;
    if (address.rfind("::ffff:", 0) == 0) address.erase(0, 7);
    const auto local_ip = DeskflowRuntime::SharingAddress(address);
    if (local_ip.empty()) return std::string{};
    const TrustedDevices::LocalEndpoint endpoint{
        local_ip, lan_->identity().id(), lan_->identity().CertificateFingerprint(),
        pin, lan_->PortFor(local_ip)};
    if (!endpoint) return std::string{};
    const nlohmann::json message{
        {"type", "deskflow_pair"},
        {"version", 1},
        {"device", {{"public_key", trusted_devices_->PublicKey()},
                    {"device_id", device_id},
                    {"name", GetHostName()}}},
        {"endpoint", endpoint.ToJson()}};
    return message.dump();
  };

  std::vector<std::shared_ptr<RemoteSession>> viewers;
  std::vector<std::pair<std::string, std::shared_ptr<lan::Session>>> controllers;
  {
    std::shared_lock lock(remote_sessions_mutex_);
    for (const auto& [_, props] : remote_sessions_) {
      if (!props || props->closing_ || !props->lan_session_ ||
          !props->connection_established_ || props->deskflow_pair_sent_ ||
          !props->peer_)
        continue;
      viewers.push_back(props);
    }
    for (const auto& [_, entry] : lan_controllers_) {
      if (!entry.session || entry.session->phase != lan::Session::Connected ||
          !entry.session->peer || entry.session->session_id.empty())
        continue;
      if (deskflow_paired_sessions_.count(entry.session->session_id)) continue;
      controllers.emplace_back(entry.session->session_id, entry.session);
    }
  }

  for (const auto& props : viewers) {
    const auto& session = props->lan_session_;
    const auto address = session->incoming
        ? (session->channel ? session->channel->remote_address : std::string{})
        : session->target.address;
    const auto text = build(address);
    if (text.empty()) continue;
    if (MiniRtcSendReliableDataFrame(props->peer_, text.data(), text.size(),
                                     props->control_data_label_.c_str()) == 0)
      props->deskflow_pair_sent_ = true;
  }
  for (const auto& [id, session] : controllers) {
    const auto address =
        session->channel ? session->channel->remote_address : std::string{};
    const auto text = build(address);
    if (text.empty()) continue;
    if (MiniRtcSendReliableDataFrame(session->peer, text.data(), text.size(),
                                     control_data_label_.c_str()) == 0)
      deskflow_paired_sessions_.insert(id);
  }
}

void GuiApplication::TickDeskflow() {
  if (!ui_ || !deskflow_) return;
  auto& main = ui_->main;
  if (!main->get_deskflow_running()) return;
  const auto peer = trusted_devices_ ? trusted_devices_->Find(deskflow_active_key_) : std::nullopt;
  const auto now = std::chrono::steady_clock::now();
  bool stop = !peer || !peer->endpoint ||
      peer->endpoint != deskflow_active_endpoint_ || !main->get_lan_mode() ||
      !deskflow_->running() || RemoteDesktopBusy();
  if (!stop && now >= deskflow_route_check_) {
    deskflow_route_check_ = now + 1s;
    stop = !deskflow_->route_valid();
  }
  if (stop) DeskflowAction("stop", "");
}

void GuiApplication::DeskflowAction(const std::string& action, const std::string& device) {
  if (!ui_ || !deskflow_ || !deskflow_->available() || !trusted_devices_) return;
  auto& main = ui_->main;
  const bool cn = localization_language_index_ == 0 || localization_language_index_ == 3;
  const auto t = [cn](const char* zh, const char* en) { return cn ? zh : en; };
  if (action == "stop" || (action == "toggle" && deskflow_->running() &&
                            device == deskflow_active_device_)) {
    deskflow_->stop();
    deskflow_active_device_.clear();
    deskflow_active_key_.clear();
    deskflow_active_endpoint_ = {};
    main->set_deskflow_running(false);
    main->set_deskflow_active_device("");
    main->set_deskflow_status(UiText(t("键鼠共享已停止", "Keyboard sharing stopped")));
    return;
  }
  main->set_deskflow_error("");
  try {
    if (!main->get_lan_mode())
      throw std::runtime_error(t("请先切换到内网；键鼠共享需要两台电脑在同一内网。",
                                 "Switch to LAN mode first; sharing needs both computers on the same LAN."));
    const bool receive = action == "receiver" || action == "receiver-key";
    std::optional<TrustedDevices::Device> trusted;
    for (const auto& peer : trusted_devices_->List()) {
      if (!peer.endpoint || peer.endpoint.deskflow_pin.empty()) continue;
      // Cards identify a peer by its signed LAN record; older callers still
      // pass the public key. Either one resolves to the same endpoint, and no
      // per-device permission is consulted: sharing is an explicit action.
      const bool match =
          peer.public_key == device ||
          Thumbnail::LanRecordId(peer.endpoint.lan_id) == device;
      if (!match) continue;
      if (trusted) { trusted.reset(); break; }
      trusted = peer;
    }
    if (!trusted) {
      // The record id is derived from the peer's signed LAN identity. Cards
      // written by an older build, or before the identity arrived, carry a
      // different hash, so fall back to the endpoint they were saved with.
      std::string address;
      for (const auto& [_, recent] : recent_connections_) {
        if (recent.remote_id != device) continue;
        address = recent.lan.address;
        break;
      }
      if (!address.empty()) {
        for (const auto& peer : trusted_devices_->List()) {
          if (!peer.endpoint || peer.endpoint.deskflow_pin.empty() ||
              peer.endpoint.ip != address)
            continue;
          if (trusted) { trusted.reset(); break; }
          trusted = peer;
        }
      }
    }
    if (!trusted) {
      main->set_offline_warning(UiText(t(
          "请先用远程桌面连接这台设备一次，之后即可键鼠共享。",
          "Connect to this computer once with remote desktop, then share input.")));
      return;
    }
    const auto directory = path_manager_->GetLogPath().parent_path() / "deskflow";
    std::filesystem::create_directories(directory);
    const auto file = directory / "layout.json";
    nlohmann::json layouts = nlohmann::json::object();
    if (!receive && std::filesystem::exists(file)) {
      if (std::filesystem::file_size(file) > 128 * 1024)
        throw std::runtime_error("Deskflow layout file is too large");
      std::ifstream input(file, std::ios::binary);
      input >> layouts;
      if (!layouts.is_object()) throw std::runtime_error("Invalid Deskflow layout");
    }
    const bool from_dialog = action == "start" || action == "save";
    const auto direction = deskflow_share::Direction(from_dialog ? main->get_deskflow_direction()
                                        : layouts.value(trusted->public_key, 1));
    if (action == "settings") {
      main->set_deskflow_open(true);
      main->set_deskflow_device(UiText(device));
      main->set_deskflow_receive(false);
      main->set_deskflow_direction(direction);
      return;
    }
    if (from_dialog) {
      layouts[trusted->public_key] = direction;
      auto tmp = file;
      tmp += L".tmp";
      std::ofstream output(tmp, std::ios::binary | std::ios::trunc);
      output << layouts.dump(2);
      output.close();
      if (!output || !MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        throw std::runtime_error(t("无法保存设置。", "Cannot save sharing settings."));
    }
    if (action == "save") {
      main->set_deskflow_open(false);
      return;
    }
    if (deskflow_->running() || RemoteDesktopBusy())
      throw std::runtime_error(t("请先关闭远程桌面或停止当前键鼠共享。", "Stop remote desktop or the current share first."));
    deskflow_->start(receive, trusted->endpoint.ip, trusted->endpoint.deskflow_pin, direction);
    deskflow_active_device_ = receive ? "" : device;
    deskflow_active_key_ = trusted->public_key;
    deskflow_active_endpoint_ = trusted->endpoint;
    deskflow_receiving_ = receive;
    main->set_deskflow_running(true);
    main->set_deskflow_active_device(UiText(deskflow_active_device_));
    main->set_deskflow_status(UiText(t("键鼠共享已启动", "Keyboard sharing started")));
    main->set_deskflow_open(false);
  } catch (const std::exception& error) {
    if (!main->get_deskflow_open()) main->set_offline_warning(UiText(error.what()));
    else main->set_deskflow_error(UiText(error.what()));
  }
}

#endif

void GuiApplication::ConnectFromUi(const std::string& input) {
#ifdef _WIN32
  if (deskflow_ && deskflow_->running()) DeskflowAction("stop", "");
#endif
  if (input.rfind("lan-", 0) == 0) {
    if (!LanAvailable()) return;
    if (auto existing = FindRemoteSession(input);
        existing && existing->connection_established_) {
      existing->tab_opened_ = true;
      focused_remote_id_ = existing->remote_id_;
      need_to_create_stream_window_ = true;
      return;
    }
#ifdef _WIN32
    if (trusted_devices_) {
      std::optional<TrustedDevices::Device> selected;
      for (const auto& peer : trusted_devices_->List()) {
        if (!peer.endpoint || Thumbnail::LanRecordId(peer.endpoint.lan_id) != input) continue;
        if (selected) return;  // Ambiguous signed LAN identity.
        selected = peer;
      }
      if (selected) {
        if (!selected->lan_desktop_out) {
          ui_->main->set_offline_warning(UiText(localization_language_index_ == 0 || localization_language_index_ == 3
                  ? "这台设备没有授权内网远程桌面。" : "This device did not grant LAN remote desktop."));
          return;
        }
        if (DeskflowRuntime::LocalAddress(selected->endpoint.ip).empty()) {
          // The peer moved off this LAN. Prefer the cloud path it was granted
          // instead of making the user switch modes manually.
          if (selected->desktop_out) {
            const auto saved = MedeskReadCredential(selected->device_id);
            if (!saved.empty()) {
              ConnectTo(selected->device_id, saved.c_str(), true);
              return;
            }
          }
          ui_->main->set_offline_warning(UiText(localization_language_index_ == 0 || localization_language_index_ == 3
                  ? "设备不在当前内网，请检查网络。" : "This device is not on the current LAN."));
          return;
        }
        // The signed LAN endpoint is the real local path; it is preferred over
        // the cloud ID path even when both are available.
        ConnectLan(selected->endpoint.ip, selected->endpoint.port, {}, false, &*selected);
        return;
      }
    }
#endif
    for (const auto& [_, recent] : recent_connections_)
      if (recent.remote_id == input && !recent.lan.device_id.empty()) {
        ui_->main->invoke_request_lan_connection(
            UiText(lan::FormatEndpoint(recent.lan.address, recent.lan.port)));
        return;
      }
    return;
  }
  const std::string remote_id = CompactPeerId(input);
  if (!gallery::Workspace::ValidId(remote_id)) {
    ui_->main->set_connection_input_error(
        UiText(localization::Literal("请输入有效的 9 位设备 ID", localization_language_index_)));
    return;
  }
  ui_->main->set_connection_input_error("");
  if (auto existing = FindRemoteSession(remote_id);
      existing && !existing->closing_ && existing->connection_established_) {
    ReleaseControl();
    existing->tab_opened_ = true;
    focused_remote_id_ = remote_id;
    need_to_create_stream_window_ = true;
    return;
  }

#ifdef _WIN32
  if (trusted_devices_) {
    // A paired device is one authorization for desktop and keyboard sharing.
    // Its real network path decides the transport: use the signed LAN endpoint
    // when the peer is actually local, otherwise fall back to the cloud ID.
    std::optional<TrustedDevices::Device> trusted;
    for (const auto& peer : trusted_devices_->List()) {
      if (peer.device_id.empty() || peer.device_id != remote_id) continue;
      if (trusted) { trusted.reset(); break; }  // Ambiguous device ID.
      trusted = peer;
    }
    if (trusted) {
      const bool lan_granted = trusted->lan_desktop_out && trusted->endpoint;
      const bool cloud_granted = trusted->desktop_out;
      if (!lan_granted && !cloud_granted) {
        ui_->main->set_offline_warning(UiText(localization_language_index_ == 0 || localization_language_index_ == 3
                ? "这台设备没有授权远程桌面。" : "This device did not grant remote desktop."));
        return;
      }
      if (lan_granted && LanAvailable() &&
          !DeskflowRuntime::LocalAddress(trusted->endpoint.ip).empty()) {
        ConnectLan(trusted->endpoint.ip, trusted->endpoint.port, {}, false, &*trusted);
        return;
      }
      if (!cloud_granted) {
        ui_->main->set_offline_warning(UiText(localization_language_index_ == 0 || localization_language_index_ == 3
                ? "设备不在当前内网，请检查网络。" : "This device is not on the current LAN."));
        return;
      }
      // Trusted devices normally use the credential delivered with the
      // unified pairing grant. An older grant may predate it: ask once, then
      // keep the accepted password so later connections stay password-free.
      const auto saved = MedeskReadCredential(remote_id);
      if (!saved.empty()) {
        ConnectTo(remote_id, saved.c_str(), true);
        return;
      }
      ConnectTo(remote_id, "", true);
      return;
    }
  }
#endif

  // A saved credential connects directly; otherwise the prompt defaults to
  // "remember password" so the password is typed once per device.
  const auto saved = MedeskReadCredential(remote_id);
  ConnectTo(remote_id, saved.c_str(), true);
}

void GuiApplication::SelectStreamTab(int index) {
  if (!ui_ || index < 0 || index >= static_cast<int>(ui_->tab_ids.size())) {
    return;
  }
  const std::string selected_remote_id = ui_->tab_ids[index];
  const bool selection_changed = focused_remote_id_ != selected_remote_id;
  bool renderer_selection_changed = false;
  if (!controlled_remote_id_.empty() &&
      controlled_remote_id_ != selected_remote_id)
    ReleaseControl();
  focused_remote_id_ = selected_remote_id;
  controlled_remote_id_ = selected_remote_id;
  if (ui_->video_presenter) {
    renderer_selection_changed =
        ui_->video_presenter->SelectStream(selected_remote_id);
  }
  if (renderer_selection_changed) {
    video_frame_dirty_.store(true, std::memory_order_release);
  }
  if (selection_changed && ui_->stream) {
    (*ui_->stream)->set_has_frame(false);
  }
  std::shared_ptr<RemoteSession> selected_session;
  bool clipboard_resumed = false;
  {
    std::lock_guard delivery_lock(audio_delivery_mutex_);
    std::shared_lock lock(remote_sessions_mutex_);
    for (auto& [id, props] : remote_sessions_) {
      if (props) {
        props->tab_selected_ = id == focused_remote_id_;
        const bool clipboard_allowed = props->tab_selected_ &&
                                       props->control_mouse_ &&
                                       focus_on_stream_window_;
        if (!props->clipboard_allowed_.exchange(clipboard_allowed) &&
            clipboard_allowed) {
          clipboard_resumed = true;
        }
      }
    }
    const auto selected = remote_sessions_.find(selected_remote_id);
    if (selected != remote_sessions_.end()) {
      selected_session = selected->second;
    }
    start_keyboard_capturer_ = selected_session &&
                               selected_session->control_mouse_ &&
                               selected_session->connection_status_.load() ==
                                   MiniRtcConnectionStatus::MiniRtcConnectionConnected;
  }
  if (clipboard_resumed) {
    // Flush a copy made in another local app before the next paste shortcut,
    // instead of waiting for the periodic clipboard poll.
    clipboard_.HandleLocalUpdate();
  }
  SyncAudioPlayback();
}

void GuiApplication::ReorderStreamTab(int from, float drop_x, float tab_width) {
  if (!ui_ || from < 0 || from >= static_cast<int>(ui_->tab_order.size()) ||
      tab_width <= 0.0f) {
    return;
  }
  const float slot_width = tab_width + 1.0f;
  const int target =
      std::clamp(static_cast<int>(std::floor(drop_x / slot_width)), 0,
                 static_cast<int>(ui_->tab_order.size()) - 1);
  if (target == from) {
    return;
  }
  std::string moved = std::move(ui_->tab_order[from]);
  ui_->tab_order.erase(ui_->tab_order.begin() + from);
  ui_->tab_order.insert(ui_->tab_order.begin() + target, std::move(moved));
  ui_->tab_ids = ui_->tab_order;
  SelectStreamTab(target);
}

void GuiApplication::CloseRemoteClosedTabs() {
  std::vector<std::string> closed;
  {
    std::shared_lock lock(remote_sessions_mutex_);
    for (const auto& [id, props] : remote_sessions_) {
      if (props && props->remote_close_pending_.exchange(false)) {
        closed.push_back(id);
      }
    }
  }
  // CloseRemoteSession drains transport callbacks and takes the session map
  // lock. Do this on the UI thread, outside both the callback and map lock.
  for (const auto& id : closed) CloseStreamTab(id);
}

void GuiApplication::CloseStreamTab(const std::string& remote_id) {
  CancelPendingConnection(remote_id);
  std::shared_ptr<RemoteSession> props;
  {
    std::shared_lock lock(remote_sessions_mutex_);
    if (const auto found = remote_sessions_.find(remote_id);
        found != remote_sessions_.end()) {
      props = found->second;
    }
  }
  if (!props) {
    return;
  }
  if (controlled_remote_id_ == remote_id)
    ReleaseControl();
  keyboard_.ReleaseRemotePressedKeys(remote_id, "stream_tab_closed");
  CloseRemoteSession(props);
  ResetRemoteSessionResources(props);
  {
    std::unique_lock lock(remote_sessions_mutex_);
    remote_sessions_.erase(remote_id);
  }
  if (ui_->video_presenter) {
    ui_->video_presenter->ForgetStream(remote_id);
  }
  if (focused_remote_id_ == remote_id) {
    focused_remote_id_.clear();
    if (controlled_remote_id_ == remote_id) controlled_remote_id_.clear();
    if (ui_->video_presenter && ui_->video_presenter->SelectStream({})) {
      video_frame_dirty_.store(true, std::memory_order_release);
    }
  }
}

std::shared_ptr<GuiApplication::RemoteSession>
GuiApplication::SelectedSession() {
  std::shared_lock lock(remote_sessions_mutex_);
  auto found = remote_sessions_.find(focused_remote_id_);
  if (found != remote_sessions_.end()) {
    return found->second;
  }
  for (const auto& [_, props] : remote_sessions_) {
    if (props && props->tab_selected_) {
      return props;
    }
  }
  return nullptr;
}

void GuiApplication::SendPointerInput(int button, int kind, float x, float y) {
  auto props = SelectedSession();
  if (!props || !props->peer_ || !props->control_mouse_ ||
      !ui_->stream) {
    return;
  }

  std::optional<VideoPoint> point;
  {
    std::lock_guard lock(props->video_frame_mutex_);
    point = MapVideoPoint(x, y,
                          (*ui_->stream)->get_video_area_width(),
                          (*ui_->stream)->get_video_area_height(),
                          props->video_width_, props->video_height_);
  }
  if (kind == 0) {
    ReleaseControl();
    return;
  }
  if (kind == 2 && !ui_->pressed_mouse_buttons.count(button)) return;
  if (!point) {
    if (kind != 2) return;
    point = VideoPoint{ui_->pointer_x, ui_->pointer_y};
  }

  RemoteAction action{};
  action.type = ControlType::mouse;
  action.m.x = point->x;
  action.m.y = point->y;
  // Slint enum order: Cancel=0, Down=1, Up=2, Move=3 and
  // Other=0, Left=1, Right=2, Middle=3.
  if (kind == 3) {
    action.m.flag = MouseFlag::move;
  } else if (kind == 1) {
    if (button == 1)
      action.m.flag = MouseFlag::left_down;
    else if (button == 2)
      action.m.flag = MouseFlag::right_down;
    else if (button == 3)
      action.m.flag = MouseFlag::middle_down;
    else
      return;
  } else if (kind == 2) {
    if (button == 1)
      action.m.flag = MouseFlag::left_up;
    else if (button == 2)
      action.m.flag = MouseFlag::right_up;
    else if (button == 3)
      action.m.flag = MouseFlag::middle_up;
    else
      return;
  } else {
    return;
  }

  if (kind == 1) ui_->pressed_mouse_buttons.insert(button);
  if (kind == 2) ui_->pressed_mouse_buttons.erase(button);
  ui_->pointer_x = point->x;
  ui_->pointer_y = point->y;
  controlled_remote_id_ = props->remote_id_;
  SendRemoteInput(action);
}

void GuiApplication::SendScrollInput(float delta_x, float delta_y, float x,
                                     float y) {
  auto props = SelectedSession();
  if (!props || !props->peer_ || !props->control_mouse_ ||
      !ui_->stream) {
    return;
  }
  std::optional<VideoPoint> point;
  {
    std::lock_guard lock(props->video_frame_mutex_);
    point = MapVideoPoint(x, y,
                          (*ui_->stream)->get_video_area_width(),
                          (*ui_->stream)->get_video_area_height(),
                          props->video_width_, props->video_height_);
  }
  if (!point) {
    return;
  }
  RemoteAction action{};
  action.type = ControlType::mouse;
  action.m.x = point->x;
  action.m.y = point->y;
  if (std::abs(delta_y) >= std::abs(delta_x)) {
    action.m.flag = MouseFlag::wheel_vertical;
    action.m.s = delta_y > 0 ? 1 : delta_y < 0 ? -1 : 0;
  } else {
    action.m.flag = MouseFlag::wheel_horizontal;
    action.m.s = delta_x > 0 ? 1 : delta_x < 0 ? -1 : 0;
  }
  if (action.m.s == 0) {
    return;
  }
  controlled_remote_id_ = props->remote_id_;
  SendRemoteInput(action);
}

void GuiApplication::SendKeyInput(const std::string& text, bool pressed,
                                  bool control, bool alt, bool shift,
                                  bool meta) {
  (void)control;
  (void)alt;
  (void)shift;
  (void)meta;
  auto props = SelectedSession();
  if (!props || !props->peer_ || !props->control_mouse_ ||
      props->connection_status_.load() != MiniRtcConnectionStatus::MiniRtcConnectionConnected) {
    return;
  }

  controlled_remote_id_ = props->remote_id_;
  focused_remote_id_ = props->remote_id_;

  // Native capture forwards the event independently. Slint keyboard events
  // are used only by platforms whose native capture backend is unavailable.
  if (keyboard_capturer_is_started_ && !keyboard_capturer_uses_window_events_) {
    return;
  }

  const int virtual_key = SlintKeyToWindowsVk(text);
  if (virtual_key >= 0) {
    keyboard_.SendKeyCommand(virtual_key, pressed);
  }
}

void GuiApplication::OpenFileDialog(const std::string& title,
                                   std::function<void(std::string)> completion) {
  if (!ui_ || exit_) return;
  if (ui_->file_dialog_open) {
    completion({});
    return;
  }
  ui_->file_dialog_open = true;
  std::weak_ptr<void> lifetime = ui_->file_dialog_lifetime;
  auto finished = [this, lifetime, completion = std::move(completion)](std::string path) {
    // Native callbacks can arrive after cancellation during application exit.
    if (lifetime.expired()) return;
    ui_->file_dialog_open = false;
    if (!exit_) completion(std::move(path));
  };
#if defined(__APPLE__)
  OpenNativeFileDialog(title, std::move(finished));
#else
  const char* path =
      tinyfd_openFileDialog(title.c_str(), "", 0, nullptr, nullptr, 0);
  finished(path ? path : "");
#endif
}

void GuiApplication::ExportDiagnosticLogs() {
  if (!ui_ || exit_ || ui_->file_dialog_open || ui_->diagnostic_export.valid()) return;
  ui_->file_dialog_open = true;
  for (const auto& window : {ui_->main}) {
    window->set_feedback_exporting(true);
    window->set_feedback_status("");
    window->set_feedback_saved_path("");
    window->set_feedback_succeeded(false);
  }
  const auto filename = feedback::DiagnosticFileName();
  const auto title = localization::Literal("导出诊断日志", localization_language_index_);
  std::weak_ptr<void> lifetime = ui_->file_dialog_lifetime;
  auto finished = [this, lifetime](std::string path) {
    if (lifetime.expired()) return;
    ui_->file_dialog_open = false;
    if (exit_) return;
    if (path.empty()) {
      for (const auto& window : {ui_->main}) window->set_feedback_exporting(false);
      return;
    }
    try {
      auto destination = PathFromUtf8(path);
      auto extension = destination.extension().string();
      std::transform(extension.begin(), extension.end(), extension.begin(),
                     [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      if (extension != ".zip") {
        destination += ".zip";
        path += ".zip";
        // The save dialog only confirms replacement of the original path.
        if (std::filesystem::exists(destination)) throw std::runtime_error("Destination exists");
      }
#ifdef __OHOS__
      // The folder picker cannot confirm replacement of an existing archive.
      if (std::filesystem::exists(destination)) throw std::runtime_error("Destination exists");
#endif
      ui_->diagnostic_saved_path = path;
      get_logger()->flush();
      ui_->diagnostic_export = std::async(std::launch::async,
          [logs = path_manager_->GetLogPath(), destination] {
            return feedback::ExportDiagnostics(logs, logs, destination, CROSSDESK_VERSION);
          });
    } catch (...) {
      for (const auto& window : {ui_->main}) {
        window->set_feedback_exporting(false);
        window->set_feedback_status(UiText(localization::Literal(
            "无法保存诊断包，请选择其他位置重试。", localization_language_index_)));
      }
    }
  };
#if defined(__APPLE__)
  SaveNativeFileDialog(title, filename, std::move(finished));
#elif defined(__OHOS__)
  const char* folder = tinyfd_selectFolderDialog(title.c_str(), "");
  finished(folder ? std::string(folder) + "/" + filename : "");
#else
  const char* filters[] = {"*.zip"};
  const char* path = tinyfd_saveFileDialog(title.c_str(), filename.c_str(), 1,
                                         filters, "ZIP archive");
  finished(path ? path : "");
#endif
}

void GuiApplication::PollDiagnosticExport() {
  if (!ui_->diagnostic_export.valid() ||
      ui_->diagnostic_export.wait_for(0ms) != std::future_status::ready) return;
  feedback::ExportResult result{feedback::ExportError::write_failed};
  try { result = ui_->diagnostic_export.get(); } catch (...) {}
  const char* message = "无法保存诊断包，请选择其他位置重试。";
  switch (result.error) {
    case feedback::ExportError::none:
      message = "诊断日志已导出，请将 ZIP 附到 GitHub Issue。"; break;
    case feedback::ExportError::no_logs:
      message = "没有找到可导出的日志。"; break;
    case feedback::ExportError::read_failed:
      message = "无法读取日志，请稍后重试。"; break;
    case feedback::ExportError::too_large:
      message = "日志文件过大，无法导出。"; break;
    case feedback::ExportError::write_failed: break;
  }
  const bool succeeded = result.error == feedback::ExportError::none;
  for (const auto& window : {ui_->main}) {
    window->set_feedback_exporting(false);
    window->set_feedback_succeeded(succeeded);
    window->set_feedback_status(UiText(localization::Literal(message, localization_language_index_)));
    window->set_feedback_saved_path(UiText(succeeded ? ui_->diagnostic_saved_path : ""));
  }
}

bool GuiApplication::OpenUrl(const std::string& url) {
  return SDL_OpenURL(url.c_str());
}

void GuiApplication::SyncAudioPlayback() {
  const bool stream_active = ui_ && ui_->stream && focus_on_stream_window_ &&
      (*ui_->stream)->window().is_visible() &&
      !(*ui_->stream)->window().is_minimized();
  std::lock_guard delivery_lock(audio_delivery_mutex_);
  std::shared_lock lock(remote_sessions_mutex_);
  for (const auto& [id, props] : remote_sessions_) {
    const bool allowed = !props->closing_ &&
        props->connection_status_ == MiniRtcConnectionStatus::MiniRtcConnectionConnected &&
        props->audio_capture_button_pressed_ &&
        (stream_active && props->tab_opened_ && props->tab_selected_);
    props->audio_allowed_.store(allowed);
    if (!allowed) devices_.ClearAudio(id);
  }
}

void GuiApplication::ReleasePressedInput(bool preserve_local_ui) {
  keyboard_.ForceReleasePressedKeys();
  for (int button : ui_->pressed_mouse_buttons) {
    RemoteAction action{};
    action.type = ControlType::mouse;
    action.m.x = ui_->pointer_x;
    action.m.y = ui_->pointer_y;
    action.m.flag = button == 1   ? MouseFlag::left_up
                    : button == 2 ? MouseFlag::right_up
                                  : MouseFlag::middle_up;
    SendRemoteInput(action);
  }
  ui_->pressed_mouse_buttons.clear();
  if (ui_->stream) {
    if (preserve_local_ui) (*ui_->stream)->invoke_reset_pressed_input();
    else (*ui_->stream)->invoke_reset_input_state();
  }
}

void GuiApplication::ReleaseControl(bool preserve_local_ui) {
  devices_.StopKeyboardCapturer();
  ReleasePressedInput(preserve_local_ui);
  SyncAudioPlayback();
  std::shared_lock lock(remote_sessions_mutex_);
  for (const auto& [id, props] : remote_sessions_) {
    ++props->input_generation_;
    props->clipboard_allowed_ = false;
  }
  controlled_remote_id_.clear();
  start_keyboard_capturer_ = false;
}

void GuiApplication::DeviceGroupAction(const std::string& action,
                                      const std::string& value,
                                      bool gallery_window) {
  auto& editor = ui_->group_editors[gallery_window];
  auto& main = ui_->Window(gallery_window);
  main->set_device_group_error("");
  if (action == "close") {
    editor.id.clear();
    editor.options->set_vector({});
  } else if (action == "open") {
    editor.id = value;
    std::vector<ui::DeviceGroupOption> options;
    options.push_back({"", true});
    for (const auto& name : ui_->gallery.groups) {
      const bool selected = std::any_of(
          ui_->gallery.members.begin(), ui_->gallery.members.end(),
          [&](const auto& m) { return m.id == value && m.group == name; });
      options.push_back({UiText(name), selected});
      if (selected) options.front().selected = false;
    }
    editor.options->set_vector(options);
    main->set_device_group_options(editor.options);
  } else if (action == "toggle" && !editor.id.empty()) {
    bool grouped = false;
    for (size_t i = 1; i < editor.options->row_count(); ++i) {
      auto option = *editor.options->row_data(i);
      if (value.empty()) option.selected = false;
      else if (std::string(option.name) == value) option.selected = !option.selected;
      grouped |= option.selected;
      editor.options->set_row_data(i, option);
    }
    editor.options->set_row_data(0, {"", !grouped});
    if (value.empty()) main->set_device_group_new_name("");
  }
}

bool GuiApplication::SaveDeviceGroups(const std::string& new_group,
                                      bool gallery_window) {
  auto& editor = ui_->group_editors[gallery_window];
  auto& main = ui_->Window(gallery_window);
  const auto& id = editor.id;
  if (!gallery::Workspace::ValidId(id)) return false;
  std::vector<std::string> names;
  for (size_t i = 0; i < editor.options->row_count(); ++i) {
    const auto option = *editor.options->row_data(i);
    if (option.selected && !option.name.empty()) names.emplace_back(option.name);
  }
  if (const auto name = Trim(new_group); !name.empty()) names.push_back(name);

  auto updated = ui_->gallery;
  if (!updated.SetGroups(id, names) || !updated.Save(ui_->gallery_path)) {
    main->set_device_group_error(UiText(
        localization::Literal("保存失败，请重试", localization_language_index_)));
    return false;
  }
  ui_->gallery = std::move(updated);
  main->set_device_group_error("");
  return true;
}

void GuiApplication::RestoreWindowGeometry(bool before_show,
                                           bool gallery_window) {
  if (!ui_) return;
  auto& placement = ui_->connection_window;
  if (!placement.RestoringNormal()) return;
  auto& component = ui_->Window(gallery_window);
  auto& window = component->window();
  const auto current_size = window.size();
  const bool wall_mode = gallery_window;
  const float compact_width = component->get_minimum_window_width();
  const float compact_height = component->get_minimum_window_height();
  if (!before_show && ui_->loaded_window_scale[gallery_window] > 0) {
    const float ratio = window.scale_factor() / ui_->loaded_window_scale[gallery_window];
    if (placement.wall_position) {
      placement.wall_position->x *= ratio;
      placement.wall_position->y *= ratio;
    }
    if (placement.connection_position) {
      placement.connection_position->x *= ratio;
      placement.connection_position->y *= ratio;
    }
    ui_->loaded_window_scale[gallery_window] = 0;
  }
  auto target_size = placement.RestoreSize(wall_mode, window.scale_factor(),
                                         compact_height, compact_width);
  const auto& position = gallery_window
                             ? placement.wall_position
                             : placement.connection_position;
  auto restore_position = position;
  if (position) {
    auto safe_position = *position;
    // Clamp the requested geometry, never a stale size read immediately
    // after set_size while the compositor is still applying constraints.
    auto safe_size = target_size;
    SDL_Rect available{};
    int display_count = 0;
    SDL_DisplayID* displays = SDL_GetDisplays(&display_count);
    bool found = false;
    for (int i = 0; displays && i < display_count; ++i) {
      SDL_Rect bounds{};
      if (!SDL_GetDisplayUsableBounds(displays[i], &bounds)) continue;
#if defined(__APPLE__)
      const float scale = window.scale_factor();
      bounds.x *= scale;
      bounds.y *= scale;
      bounds.w *= scale;
      bounds.h *= scale;
#endif
      if (i == 0) available = bounds;
      if (position->x < bounds.x + bounds.w - 60 &&
          position->x + int(safe_size.width) > bounds.x + 60 &&
          position->y >= bounds.y && position->y < bounds.y + bounds.h - 60) {
        available = bounds;
        found = true;
        break;
      }
    }
    SDL_free(displays);
    // Preserve a reachable window's anchor, including intentional edge
    // placement. Only recover coordinates when its display is unavailable.
    if (!found && available.w > 0 && available.h > 0) {
      const auto margin = uint32_t(32 * window.scale_factor());
      const auto minimum = placement.RestoreSize(false, window.scale_factor(),
                                               compact_height, compact_width);
      safe_size.width = std::max(minimum.width,
          std::min(safe_size.width, uint32_t(available.w)));
      safe_size.height = std::max(minimum.height, std::min(
          safe_size.height, uint32_t(std::max(1, available.h - int(margin)))));
      safe_position.x = std::clamp(
          safe_position.x, available.x,
          available.x + std::max(0, available.w - int(safe_size.width)));
      safe_position.y = std::clamp(
          safe_position.y, available.y,
          available.y +
              std::max(0, available.h - int(safe_size.height) - int(margin)));
      if (wall_mode) target_size = safe_size;
    }
    restore_position = safe_position;
  }
  if (before_show) {
    float initial_y_offset = 0;
#if defined(__APPLE__)
    initial_y_offset = MainWindowInitialPositionYOffset();
#endif
    placement.PrepareForShow(window, wall_mode, target_size, restore_position,
                            initial_y_offset);
    return;
  }
  const bool normal_restored = placement.NormalSizeRestored(current_size, target_size);
  if (!normal_restored) window.set_size(target_size);
  if (restore_position) window.set_position(*restore_position);
  if (normal_restored && wall_mode) {
    if (placement.wall_maximized &&
        !placement.wall_fullscreen) {
#if defined(__APPLE__)
      MaximizeGalleryWindowWithoutAnimation();
#else
      window.set_maximized(true);
#endif
    }
    if (placement.wall_fullscreen) {
#if defined(__APPLE__)
      ConfigureMainWindowChrome(window.appkit_view(), true);
      SetGalleryWindowFullscreen(true);
#else
      window.set_fullscreen(true);
#endif
    }
  }
}

void GuiApplication::SyncWindowGeometry(bool gallery_window) {
  auto& component = ui_->Window(gallery_window);
  auto& window = component->window();
  if (!window.is_visible() || window.is_minimized()) return;
  const auto current_size = window.size();
  auto& placement = ui_->connection_window;
  const bool wall_mode = gallery_window;
  const bool transitioning = false;
  const float compact_width = component->get_minimum_window_width();
  const float compact_height = component->get_minimum_window_height();
#if defined(__APPLE__)
  const bool fullscreen = gallery_window && IsGalleryWindowFullscreen();
  const bool maximized = gallery_window && IsGalleryWindowMaximized();
#else
  const bool fullscreen = window.is_fullscreen();
  const bool maximized = window.is_maximized();
#endif
  if (!transitioning && placement.RecoverSizeMismatch(wall_mode, window.position(), current_size,
                                 window.scale_factor(), window.is_visible(),
                                 window.is_minimized(), fullscreen, maximized,
                                 compact_height, compact_width)) {
    ui_->restore_ticks[gallery_window] = 0;
    const auto target = placement.RestoreSize(wall_mode, window.scale_factor(),
                                               compact_height, compact_width);
    LOG_WARN("DeskHub window size mismatch: wall={} client={}x{} scale={}; restoring={}x{}",
             wall_mode, current_size.width, current_size.height,
             window.scale_factor(), target.width, target.height);
  }
  if (placement.Restoring() && ++ui_->restore_ticks[gallery_window] == 120) {
    const auto target = placement.RestoreSize(wall_mode, window.scale_factor(),
                                            compact_height, compact_width);
    LOG_WARN("DeskHub window restore delayed: wall={} client={}x{} target={}x{} scale={} fullscreen={} maximized={}",
             wall_mode, current_size.width, current_size.height, target.width,
             target.height, window.scale_factor(), fullscreen, maximized);
  }
  if (placement.RestoringNormal()) {
    RestoreWindowGeometry(false, gallery_window);
  } else if (placement.Restoring()) {
    if (placement.FinishRestore(wall_mode, current_size, fullscreen, maximized))
      LOG_INFO("DeskHub window restored: {}; client={}x{} scale={} fullscreen={} maximized={}",
               wall_mode ? "wall" : "connection", current_size.width,
               current_size.height, window.scale_factor(), fullscreen, maximized);
  } else if (window.is_visible() && !window.is_minimized() && !transitioning) {
    placement.Observe(wall_mode, window.position(), current_size, window.scale_factor(),
                      fullscreen, maximized, compact_height, compact_width);
  }
}

void GuiApplication::Cleanup() {
#ifdef _WIN32
  if (deskflow_) deskflow_->stop();
#endif
  BeginShutdown();
  while (!ShutdownDrained())
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  remote_input_.Stop();
#if _WIN32
  windows_rdp_handoff_allowed_->store(false, std::memory_order_relaxed);
  windows_rdp_handoff_connected_->store(false, std::memory_order_relaxed);
  if (windows_service_worker_) windows_service_worker_->Reset();
#endif
#if defined(__linux__) && !defined(__OHOS__)
  HeadlessConsole::Instance().BindSettings(nullptr, {}, {});
#endif
  if (!ui_) {
    SDL_Quit();
    return;
  }
  // Save only the regular window, leaving the old workspace intact for rollback.
  if (!ui_->connection_window.Restoring() && ui_->connection_window.connection_position) {
    const auto position = *ui_->connection_window.connection_position;
    const float scale = std::max(ui_->main->window().scale_factor(), 1.0f);
    const nlohmann::json state{{"connection_x", position.x / scale},
                               {"connection_y", position.y / scale}};
    gallery::WriteAtomically(std::filesystem::path(cache_path_) / "main-window.json",
                             state.dump());
  }
  ui_->file_dialog_lifetime.reset();
#if defined(__APPLE__)
  CancelNativeFileDialog();
#endif

  for (auto& [_, notification] : ui_->transfer_notifications)
    if (notification.window) (*notification.window)->hide();
  ui_->transfer_notifications.clear();
  ui_->timer.stop();
  ui_->server_file_dialog_timer.stop();
  ui_->video_timer.stop();
#if _WIN32 && CROSSDESK_PORTABLE
  JoinPortableWindowsServiceInstallThread();
#endif
  privacy_.Disable();
  clipboard_.Shutdown();
  ReleaseControl();
  keyboard_.ReleaseAllRemotePressedKeys("application_exit");
  devices_.DestroyDevices();
  privacy_.Shutdown();
  HandleScreenLock();
  devices_.DestroyFactories();
  CloseAllRemoteSessions();
  WaitForSessionCleanup();
  devices_.DestroyAudioOutput();
  if (ui_->stream) {
#if defined(__APPLE__)
    void* stream_view = (*ui_->stream)->window().appkit_view();
    SetStreamWindowFullscreen(false);
    UnregisterStreamWindow(stream_view);
#endif
    if (ui_->video_presenter) {
      ui_->video_presenter->Detach();
    }
    (*ui_->stream)->hide();
    ui_->stream.reset();
  }
  if (ui_->server) {
    (*ui_->server)->hide();
    (*ui_->server_bar)->hide();
  }
#if defined(_WIN32) || defined(__APPLE__) || defined(__linux__)
  if (ui_->tray) {
    ui_->tray->RemoveTrayIcon();
    ui_->tray.reset();
  }
#endif
  ui_.reset();
  if (update_checker_) {
    update_checker_->Stop();
  }
#if CROSSDESK_HAS_UPDATER
  updater_.reset();
#endif
  SDL_Quit();
}

}  // namespace crossdesk
