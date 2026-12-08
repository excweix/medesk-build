/*
 * @Author: DI JUNKUN
 * @Date: 2026-11-01
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _TRUSTED_DEVICES_H_
#define _TRUSTED_DEVICES_H_

#include <openssl/evp.h>
#include <openssl/crypto.h>

#include <chrono>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace crossdesk {

class TrustedDevices {
 public:
  struct LocalEndpoint {
    std::string ip, lan_id, lan_certificate, deskflow_pin;
    unsigned port = 0;
    nlohmann::json ToJson() const;
    static LocalEndpoint FromJson(const nlohmann::json& json);
    explicit operator bool() const { return !ip.empty(); }
    bool operator==(const LocalEndpoint&) const = default;
  };
  struct Device {
    std::string public_key, name, device_id;
    bool desktop_in = true, desktop_out = true;
    LocalEndpoint endpoint{};
    bool share_in = false, share_out = false;
    bool lan_desktop_in = false, lan_desktop_out = false;
    nlohmann::json ToJson() const;
    static Device FromJson(const nlohmann::json& json);
    bool operator==(const Device&) const = default;
  };

  TrustedDevices(const std::filesystem::path& directory,
                 const std::filesystem::path& cache);
  std::string Fingerprint() const;
  const std::string& PublicKey() const { return public_key_; }
  // Callers supply a canonical, purpose-specific transcript.
  std::string Sign(std::string_view transcript) const;
  static std::string Fingerprint(const std::string& public_key);
  static std::string Nonce();
  static std::string LanProofNonce(std::string_view nonce, std::string_view lan_id);
  nlohmann::json Prove(const std::string& nonce,
                       const std::string& device_id, const std::string& name,
                       bool lan = false) const;
  static std::optional<Device> Verify(const nlohmann::json& proof,
      const std::string& nonce, bool lan = false);
  static constexpr size_t kMaxPairingInfoSize = 2048;
  std::string PairingInfo(const std::string& device_id, const std::string& name) const;
  static std::optional<Device> ParsePairingInfo(std::string_view text);
  // Out-of-band Windows ID enrollment. The request is public; only the
  // approved requesting installation can decrypt a grant. Neither document
  // substitutes for the host's live controller-key authorization.
  struct EnrollmentRequest {
    Device device;
    std::string encryption_key;
    LocalEndpoint endpoint{};
    bool unified = false;
  };
  struct EnrollmentGrant {
    Device host;
    std::string server_host;
    unsigned server_port = 0;
    std::string password;
    bool unified = false;
    bool desktop = true, share = false;
    ~EnrollmentGrant() { OPENSSL_cleanse(password.data(), password.size()); }
  };
  static constexpr size_t kMaxEnrollmentCodeSize = 8192;
  std::string CreateEnrollmentRequest(const std::string& device_id,
                                      const std::string& name) const;
  std::string CreateUnifiedRequest(const std::string& device_id,
                                  const std::string& name, const LocalEndpoint& endpoint) const;
  std::string CreateUnifiedGrant(std::string_view request_code,
      const std::string& host_id, const std::string& host_name,
      const std::string& server_host, unsigned server_port,
      std::string_view password, const LocalEndpoint& endpoint,
      bool desktop, bool share) const;
  static std::optional<EnrollmentRequest> ParseEnrollmentRequest(std::string_view code);
  std::string CreateEnrollmentGrant(std::string_view request_code,
      const std::string& host_id, const std::string& host_name,
      const std::string& server_host, unsigned server_port,
      std::string_view password) const;
  std::optional<EnrollmentGrant> OpenEnrollmentGrant(std::string_view code,
      std::chrono::system_clock::time_point now = std::chrono::system_clock::now()) const;
  bool Contains(const std::string& public_key) const;
  bool AllowsDesktop(const std::string& public_key) const;
  std::optional<Device> Find(const std::string& public_key) const;
  // Remember the address a signed handshake was last seen at. The public-key
  // proof authenticates the peer, so a DHCP or multi-NIC address change must
  // refresh the record instead of silently breaking an existing pairing.
  void TouchEndpoint(const std::string& public_key, const std::string& ip,
                     unsigned port = 0);
  std::vector<Device> List() const;
  // Call only after a local add action for a verified peer or valid pairing info.
  void Add(const Device& device);
  void Remove(const std::string& public_key);
  // Replace a complete snapshot from the authenticated machine host.
  // Validation and persistence finish before the in-memory list changes.
  void Replace(const std::vector<Device>& devices);

 private:
  std::string BuildGrant(std::string_view request_code, const std::string& host_id,
      const std::string& host_name, const std::string& server_host, unsigned server_port,
      std::string_view password, const LocalEndpoint& endpoint,
      bool unified, bool desktop, bool share) const;
  void Save(const std::map<std::string, Device>& devices) const;
  using Key = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
  Key EnrollmentKey(bool create) const;
  std::filesystem::path path_;
  std::filesystem::path cache_;
  std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key_{nullptr, EVP_PKEY_free};
  std::string public_key_;
  mutable std::mutex mutex_;
  std::map<std::string, Device> devices_;
};

}  // namespace crossdesk

#endif
