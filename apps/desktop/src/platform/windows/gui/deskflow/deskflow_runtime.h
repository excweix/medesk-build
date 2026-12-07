#pragma once

#include <filesystem>
#include <string>

namespace crossdesk {

class DeskflowRuntime {
 public:
  explicit DeskflowRuntime(std::filesystem::path directory);
  ~DeskflowRuntime();

  DeskflowRuntime(const DeskflowRuntime&) = delete;
  DeskflowRuntime& operator=(const DeskflowRuntime&) = delete;

  bool available() const;
  std::string fingerprint();
  bool running() const;
  bool route_valid() const;
  static std::string LocalAddress(const std::string& peer);
  void start(bool receive, const std::string& peer_ip,
             const std::string& peer_pin, int direction);
  void stop();

 private:
  std::filesystem::path directory_;
  std::filesystem::path bundle_;
  void* process_ = nullptr;
  void* job_ = nullptr;
  std::string local_ip_, peer_ip_;
};

}  // namespace crossdesk
