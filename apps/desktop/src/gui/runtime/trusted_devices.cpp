#include "runtime/trusted_devices.h"

#include <openssl/crypto.h>
#include <openssl/kdf.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <stdexcept>

#include "private_file.h"
#include "features/input/deskflow_profile.h"
#include "runtime/device_identity_store.h"

namespace crossdesk {
namespace {
constexpr size_t kMaxTrustedDevices = 128;
void Require(bool ok) {
  if (!ok) throw std::runtime_error("Invalid or unavailable trusted device identity");
}
std::string Hex(const uint8_t* data, size_t size) {
  constexpr char digits[] = "0123456789abcdef";
  std::string result;
  result.reserve(size * 2);
  for (size_t i = 0; i < size; ++i) {
    result += digits[data[i] >> 4]; result += digits[data[i] & 15];
  }
  return result;
}
bool IsHex(const std::string& value, size_t bytes) {
  return value.size() == bytes * 2 && std::all_of(value.begin(), value.end(),
      [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}
std::vector<uint8_t> Unhex(const std::string& text, size_t bytes) {
  Require(IsHex(text, bytes));
  auto digit = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
  std::vector<uint8_t> result(bytes);
  for (size_t i = 0; i < bytes; ++i)
    result[i] = (digit(text[2 * i]) << 4) | digit(text[2 * i + 1]);
  return result;
}
bool Label(const std::string& value) {
  return value.size() <= 128 && std::none_of(value.begin(), value.end(),
      [](unsigned char c) { return c < 32 || c == 127; });
}
std::string Transcript(const std::string& nonce, const TrustedDevices::Device& device, bool lan) {
  // Canonical encoding and a domain tag prevent ambiguous or cross-protocol use.
  return nlohmann::json::array({lan ? "medesk.lan.device-trust.v1" : "crossdesk.device-trust.v1", nonce, device.public_key,
      device.device_id, device.name}).dump();
}
using Context = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
struct PrivateText {
  std::string value;
  ~PrivateText() { OPENSSL_cleanse(value.data(), value.size()); }
};
template <size_t Size>
struct PrivateBytes {
  std::array<uint8_t, Size> data{};
  ~PrivateBytes() { OPENSSL_cleanse(data.data(), data.size()); }
};
using EnrollmentKeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using KeyContext = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
using CipherContext = std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)>;
using Json = nlohmann::json;
constexpr char kEnrollmentRequest[] = "medesk.enrollment.request.v1";
constexpr char kEnrollmentGrant[] = "medesk.enrollment.grant.v1";
constexpr char kUnifiedRequest[] = "medesk.enrollment.request.v2";
constexpr char kUnifiedGrant[] = "medesk.enrollment.grant.v2";
constexpr char kEnrollmentKdf[] = "medesk/enrollment/x25519-hkdf-sha256/aes256gcm/v1";
constexpr int64_t kEnrollmentLifetime = 15 * 60;

std::string PublicKeyHex(EVP_PKEY* key) {
  std::array<uint8_t, 32> bytes{};
  size_t size = bytes.size();
  Require(key && EVP_PKEY_get_raw_public_key(key, bytes.data(), &size) == 1 &&
          size == bytes.size());
  return Hex(bytes.data(), bytes.size());
}

bool VerifySignature(const std::string& public_key, const std::string& signature,
                     std::string_view text) {
  const auto pk = Unhex(public_key, 32);
  const auto sig = Unhex(signature, 64);
  EnrollmentKeyPtr key(EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr,
      pk.data(), pk.size()), EVP_PKEY_free);
  Context context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
  return key && context &&
      EVP_DigestVerifyInit(context.get(), nullptr, nullptr, nullptr, key.get()) == 1 &&
      EVP_DigestVerify(context.get(), sig.data(), sig.size(),
          reinterpret_cast<const uint8_t*>(text.data()), text.size()) == 1;
}

bool EnrollmentId(std::string_view id) {
  return id.size() == 9 && id.find_first_not_of("0123456789") == id.npos;
}
bool EnrollmentPassword(std::string_view password) {
  return password.size() == 6 && password.find_first_not_of(
      "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") == password.npos;
}
bool EnrollmentServer(const std::string& server_host, unsigned server_port) {
  return !server_host.empty() && server_host.size() <= 253 &&
         server_port > 0 && server_port <= 65535 &&
         std::all_of(server_host.begin(), server_host.end(),
             [](unsigned char c) { return c >= 33 && c <= 126; });
}
int64_t UnixTime(std::chrono::system_clock::time_point now =
                 std::chrono::system_clock::now()) {
  return std::chrono::duration_cast<std::chrono::seconds>(
      now.time_since_epoch()).count();
}
TrustedDevices::Device EnrollmentDevice(const Json& data, bool unified = false) {
  TrustedDevices::Device device{data.at("public_key").get<std::string>(),
      data.at("name").get<std::string>(), data.at("device_id").get<std::string>()};
  Require(IsHex(device.public_key, 32) && Label(device.name) &&
          (EnrollmentId(device.device_id) || (unified && device.device_id.empty())));
  return device;
}

void DeriveEncryptionKey(EVP_PKEY* local, const std::string& peer_key,
                         const std::vector<uint8_t>& nonce,
                         PrivateBytes<32>& output) {
  const auto raw = Unhex(peer_key, 32);
  EnrollmentKeyPtr peer(EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, nullptr,
      raw.data(), raw.size()), EVP_PKEY_free);
  KeyContext exchange(EVP_PKEY_CTX_new(local, nullptr), EVP_PKEY_CTX_free);
  PrivateBytes<32> shared;
  size_t size = shared.data.size();
  Require(peer && exchange && EVP_PKEY_derive_init(exchange.get()) == 1 &&
      EVP_PKEY_derive_set_peer(exchange.get(), peer.get()) == 1 &&
      EVP_PKEY_derive(exchange.get(), shared.data.data(), &size) == 1 &&
      size == shared.data.size() &&
      std::any_of(shared.data.begin(), shared.data.end(), [](uint8_t b) { return b != 0; }));
  KeyContext kdf(EVP_PKEY_CTX_new_id(EVP_PKEY_HKDF, nullptr), EVP_PKEY_CTX_free);
  size = output.data.size();
  Require(kdf && EVP_PKEY_derive_init(kdf.get()) == 1 &&
      EVP_PKEY_CTX_set_hkdf_md(kdf.get(), EVP_sha256()) == 1 &&
      EVP_PKEY_CTX_set1_hkdf_salt(kdf.get(), nonce.data(), static_cast<int>(nonce.size())) == 1 &&
      EVP_PKEY_CTX_set1_hkdf_key(kdf.get(), shared.data.data(), static_cast<int>(shared.data.size())) == 1 &&
      EVP_PKEY_CTX_add1_hkdf_info(kdf.get(),
          reinterpret_cast<const uint8_t*>(kEnrollmentKdf), sizeof(kEnrollmentKdf) - 1) == 1 &&
      EVP_PKEY_derive(kdf.get(), output.data.data(), &size) == 1 &&
      size == output.data.size());
}
}

nlohmann::json TrustedDevices::LocalEndpoint::ToJson() const {
  if (!*this) return nullptr;
  return {{"ip", ip}, {"lan_id", lan_id}, {"lan_certificate", lan_certificate},
          {"deskflow_pin", deskflow_pin}, {"port", port}};
}
TrustedDevices::LocalEndpoint TrustedDevices::LocalEndpoint::FromJson(const nlohmann::json& json) {
  if (json.is_null()) return {};
  LocalEndpoint endpoint{json.at("ip"), json.at("lan_id"), json.at("lan_certificate"),
                         json.at("deskflow_pin"), json.at("port")};
  Require(deskflow_share::PrivateV4(endpoint.ip).has_value() && IsHex(endpoint.lan_id, 16) &&
      IsHex(endpoint.lan_certificate, 32) && endpoint.port > 0 && endpoint.port <= 65535 &&
      (endpoint.deskflow_pin.empty() || IsHex(endpoint.deskflow_pin, 32)));
  return endpoint;
}
nlohmann::json TrustedDevices::Device::ToJson() const {
  return {{"public_key", public_key}, {"name", name}, {"device_id", device_id},
          {"desktop_in", desktop_in}, {"desktop_out", desktop_out},
          {"endpoint", endpoint.ToJson()}, {"share_in", share_in}, {"share_out", share_out},
          {"lan_desktop_in", lan_desktop_in}, {"lan_desktop_out", lan_desktop_out}};
}
TrustedDevices::Device TrustedDevices::Device::FromJson(const nlohmann::json& json) {
  Device result{json.at("public_key"), json.at("name"), json.at("device_id")};
  result.desktop_in = json.value("desktop_in", true);
  result.desktop_out = json.value("desktop_out", true);
  result.endpoint = LocalEndpoint::FromJson(json.value("endpoint", nlohmann::json{}));
  result.share_in = json.value("share_in", false);
  result.share_out = json.value("share_out", false);
  result.lan_desktop_in = json.value("lan_desktop_in", false);
  result.lan_desktop_out = json.value("lan_desktop_out", false);
  Require((!result.lan_desktop_in || (result.desktop_in && result.endpoint)) &&
      (!result.lan_desktop_out || (result.desktop_out && result.endpoint)) &&
      ((!result.share_in && !result.share_out) || !result.endpoint.deskflow_pin.empty()));
  return result;
}

TrustedDevices::TrustedDevices(const std::filesystem::path& directory,
                               const std::filesystem::path& cache)
    : path_(directory / "devices.json"), cache_(cache) {
  private_file::EnsureDirectory(directory);
  const bool exists = std::filesystem::symlink_status(path_).type() !=
                      std::filesystem::file_type::not_found;
  PrivateText legacy_key;
  if (exists) {
    PrivateText text{private_file::Read(path_)};
    auto saved = nlohmann::json::parse(text.value, nullptr, false);
    Require(!saved.is_discarded());
    const bool legacy = saved.at("version") == 1;
    Require((legacy || saved.at("version") == 2 || saved.at("version") == 3) && saved.at("devices").is_array() &&
            saved.at("devices").size() <= kMaxTrustedDevices);
    if (legacy) {
      legacy_key.value = saved.at("private_key").get<std::string>();
      auto& encoded = saved["private_key"].get_ref<std::string&>();
      OPENSSL_cleanse(encoded.data(), encoded.size());
      Require(IsHex(legacy_key.value, 32));
    } else Require(!saved.contains("private_key"));
    for (const auto& row : saved.at("devices")) {
      Device device = Device::FromJson(row);
      Require(IsHex(device.public_key, 32) && Label(device.name) && Label(device.device_id));
      Require(devices_.emplace(device.public_key, device).second);
    }
  }

  device_identity_store::Update(cache, [&](nlohmann::json& identity) {
    if (!identity.contains("trust_private_key") && !legacy_key.value.empty())
      identity["trust_private_key"] = legacy_key.value;
    if (identity.contains("trust_private_key")) {
      const auto& encoded = identity.at("trust_private_key").get_ref<const std::string&>();
      // Interrupted migration may leave both copies. Never replace either key
      // on a mismatch: that would silently invalidate existing pairings.
      Require(legacy_key.value.empty() || encoded == legacy_key.value);
      auto secret = Unhex(encoded, 32);
      key_.reset(EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr,
                                             secret.data(), secret.size()));
      OPENSSL_cleanse(secret.data(), secret.size());
    } else {
      key_.reset(EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519"));
      Require(bool(key_));
      std::array<uint8_t, 32> secret{};
      size_t size = secret.size();
      Require(EVP_PKEY_get_raw_private_key(key_.get(), secret.data(), &size) == 1 && size == 32);
      identity["trust_private_key"] = Hex(secret.data(), secret.size());
      OPENSSL_cleanse(secret.data(), secret.size());
    }
    Require(bool(key_));
  });

  std::array<uint8_t, 32> public_key{};
  size_t size = public_key.size();
  Require(EVP_PKEY_get_raw_public_key(key_.get(), public_key.data(), &size) == 1 && size == 32);
  public_key_ = Hex(public_key.data(), public_key.size());
  // The identity update is durable before removing the legacy secret. If this
  // write fails, reopening can safely retry with the same key and device list.
  if (!exists || !legacy_key.value.empty()) Save(devices_);
}

std::string TrustedDevices::Fingerprint(const std::string& public_key) {
  const auto bytes = Unhex(public_key, 32);
  std::array<uint8_t, SHA256_DIGEST_LENGTH> hash{};
  SHA256(bytes.data(), bytes.size(), hash.data());
  return Hex(hash.data(), hash.size());
}
std::string TrustedDevices::Fingerprint() const { return Fingerprint(public_key_); }

std::string TrustedDevices::PairingInfo(const std::string& device_id,
                                       const std::string& name) const {
  Require(Label(device_id) && Label(name));
  // Export public information only. Connection admission still requires a fresh
  // proof of private-key possession; importing this document grants no bypass.
  return nlohmann::json{{"type", "crossdesk-pairing"}, {"version", 1},
      {"public_key", public_key_}, {"device_id", device_id}, {"name", name}}.dump();
}

std::optional<TrustedDevices::Device> TrustedDevices::ParsePairingInfo(std::string_view text) {
  if (text.empty() || text.size() > kMaxPairingInfoSize) return std::nullopt;
  try {
    const auto info = nlohmann::json::parse(text.begin(), text.end(), nullptr, false);
    if (!info.is_object() || info.size() != 5 || info.at("type") != "crossdesk-pairing" ||
        !info.at("version").is_number_integer() || info.at("version") != 1)
      return std::nullopt;
    Device device{info.at("public_key"), info.at("name"), info.at("device_id")};
    if (IsHex(device.public_key, 32) && Label(device.name) && Label(device.device_id))
      return device;
  } catch (const std::exception&) {}
  return std::nullopt;
}

TrustedDevices::Key TrustedDevices::EnrollmentKey(bool create) const {
  Key result(nullptr, EVP_PKEY_free);
  // Don't create a key during general startup or when parsing someone
  // else's grant. The key is local to this installation and never exported.
  device_identity_store::Update(cache_, [&](Json& identity) {
    constexpr char field[] = "medesk_enrollment_private_key";
    const auto existing = identity.find(field);
    if (existing != identity.end()) {
      auto secret = Unhex(existing->get_ref<const std::string&>(), 32);
      result.reset(EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, nullptr,
          secret.data(), secret.size()));
      OPENSSL_cleanse(secret.data(), secret.size());
      Require(bool(result));
    } else if (create) {
      result.reset(EVP_PKEY_Q_keygen(nullptr, nullptr, "X25519"));
      PrivateBytes<32> secret;
      size_t length = secret.data.size();
      Require(result && EVP_PKEY_get_raw_private_key(result.get(),
          secret.data.data(), &length) == 1 && length == secret.data.size());
      identity[field] = Hex(secret.data.data(), length);
    }
  });
  return result;
}

std::string TrustedDevices::CreateEnrollmentRequest(const std::string& device_id,
                                                    const std::string& name) const {
  Require(EnrollmentId(device_id) && Label(name));
  const auto key = EnrollmentKey(true);
  const Json body{{"kind", kEnrollmentRequest}, {"device_id", device_id},
      {"name", name}, {"public_key", public_key_},
      {"encryption_key", PublicKeyHex(key.get())}};
  return Json{{"body", body}, {"signature", Sign(body.dump())}}.dump();
}

std::string TrustedDevices::CreateUnifiedRequest(const std::string& device_id,
    const std::string& name, const LocalEndpoint& endpoint) const {
  Require((device_id.empty() || EnrollmentId(device_id)) && Label(name));
  (void)LocalEndpoint::FromJson(endpoint.ToJson());
  const auto key = EnrollmentKey(true);
  const Json body{{"kind", kUnifiedRequest}, {"device_id", device_id},
      {"name", name}, {"public_key", public_key_},
      {"encryption_key", PublicKeyHex(key.get())}, {"endpoint", endpoint.ToJson()}};
  return Json{{"body", body}, {"signature", Sign(body.dump())}}.dump();
}

std::optional<TrustedDevices::EnrollmentRequest> TrustedDevices::ParseEnrollmentRequest(
    std::string_view code) {
  if (code.empty() || code.size() > kMaxEnrollmentCodeSize) return std::nullopt;
  try {
    const auto packet = Json::parse(code.begin(), code.end(), nullptr, false);
    const auto& body = packet.at("body");
    const bool unified = body.at("kind") == kUnifiedRequest;
    if (!unified && body.at("kind") != kEnrollmentRequest) return std::nullopt;
    auto device = EnrollmentDevice(body, unified);
    auto encryption_key = body.at("encryption_key").get<std::string>();
    if (!IsHex(encryption_key, 32) || !VerifySignature(device.public_key,
        packet.at("signature").get<std::string>(), body.dump())) return std::nullopt;
    return EnrollmentRequest{std::move(device), std::move(encryption_key),
        unified ? LocalEndpoint::FromJson(body.at("endpoint")) : LocalEndpoint{}, unified};
  } catch (const std::exception&) {}
  return std::nullopt;
}

std::string TrustedDevices::CreateEnrollmentGrant(std::string_view request_code,
    const std::string& host_id, const std::string& host_name,
    const std::string& server_host, unsigned server_port,
    std::string_view password) const {
  Require(ParseEnrollmentRequest(request_code).has_value());
  return BuildGrant(request_code, host_id, host_name, server_host, server_port,
                    password, {}, false, true, false);
}
std::string TrustedDevices::CreateUnifiedGrant(std::string_view request_code,
    const std::string& host_id, const std::string& host_name,
    const std::string& server_host, unsigned server_port,
    std::string_view password, const LocalEndpoint& endpoint, bool desktop, bool share) const {
  return BuildGrant(request_code, host_id, host_name, server_host, server_port,
                    password, endpoint, true, desktop, share);
}
std::string TrustedDevices::BuildGrant(std::string_view request_code,
    const std::string& host_id, const std::string& host_name,
    const std::string& server_host, unsigned server_port,
    std::string_view password, const LocalEndpoint& endpoint,
    bool unified, bool desktop, bool share) const {
  const auto request = ParseEnrollmentRequest(request_code);
  Require(request && (EnrollmentId(host_id) || (unified && host_id.empty())) && Label(host_name) && (desktop || share) &&
          request->device.public_key != public_key_);
  const auto approved = Find(request->device.public_key);
  Require(approved && (!desktop || approved->desktop_in) &&
          (!share || (approved->share_in && !endpoint.deskflow_pin.empty() &&
             approved->endpoint == request->endpoint)));
  (void)LocalEndpoint::FromJson(endpoint.ToJson());
  if (desktop && !password.empty()) Require(EnrollmentId(host_id) && EnrollmentServer(server_host, server_port) && EnrollmentPassword(password));
  else Require(unified && (!desktop || endpoint) && password.empty() && server_host.empty() && server_port == 0);
  const bool cloud = !password.empty();
  if (!cloud) password = "000000"; // Encrypted protocol padding, never a credential.

  const EnrollmentKeyPtr ephemeral(EVP_PKEY_Q_keygen(nullptr, nullptr, "X25519"),
      EVP_PKEY_free);
  std::vector<uint8_t> nonce(12);
  Require(ephemeral && RAND_bytes(nonce.data(), static_cast<int>(nonce.size())) == 1);
  const auto issued = UnixTime();
  Json body{{"kind", unified ? kUnifiedGrant : kEnrollmentGrant}, {"device_id", host_id},
      {"name", host_name}, {"public_key", public_key_},
      {"recipient_public_key", request->device.public_key},
      {"recipient_encryption_key", request->encryption_key},
      {"recipient_device_id", request->device.device_id},
      {"server_host", server_host}, {"server_port", server_port},
      {"ephemeral_key", PublicKeyHex(ephemeral.get())},
      {"nonce", Hex(nonce.data(), nonce.size())}, {"issued", issued}};
  if (unified) {
    body["desktop"] = desktop;
    body["share"] = share;
    body["cloud"] = cloud;
    body["endpoint"] = endpoint.ToJson();
  }
  const auto aad = body.dump();
  PrivateBytes<32> aes_key;
  DeriveEncryptionKey(ephemeral.get(), request->encryption_key, nonce, aes_key);
  CipherContext cipher(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
  std::array<uint8_t, 32> encrypted{};
  std::array<uint8_t, 16> tag{};
  int ignored = 0, length = 0, tail = 0;
  Require(cipher &&
      EVP_EncryptInit_ex(cipher.get(), EVP_aes_256_gcm(), nullptr,
          aes_key.data.data(), nonce.data()) == 1 &&
      EVP_EncryptUpdate(cipher.get(), nullptr, &ignored,
          reinterpret_cast<const uint8_t*>(aad.data()), static_cast<int>(aad.size())) == 1 &&
      EVP_EncryptUpdate(cipher.get(), encrypted.data(), &length,
          reinterpret_cast<const uint8_t*>(password.data()), static_cast<int>(password.size())) == 1 &&
      EVP_EncryptFinal_ex(cipher.get(), encrypted.data() + length, &tail) == 1 &&
      length + tail == static_cast<int>(password.size()) &&
      EVP_CIPHER_CTX_ctrl(cipher.get(), EVP_CTRL_GCM_GET_TAG,
          static_cast<int>(tag.size()), tag.data()) == 1);
  const Json envelope{{"body", body}, {"ciphertext", Hex(encrypted.data(), length + tail)},
      {"tag", Hex(tag.data(), tag.size())}};
  const auto result = Json{{"envelope", envelope}, {"signature", Sign(envelope.dump())}}.dump();
  Require(result.size() <= kMaxEnrollmentCodeSize);
  return result;
}

std::optional<TrustedDevices::EnrollmentGrant> TrustedDevices::OpenEnrollmentGrant(
    std::string_view code, std::chrono::system_clock::time_point current_time) const {
  if (code.empty() || code.size() > kMaxEnrollmentCodeSize) return std::nullopt;
  try {
    const auto packet = Json::parse(code.begin(), code.end(), nullptr, false);
    const auto& envelope = packet.at("envelope");
    const auto& body = envelope.at("body");
    const bool unified = body.at("kind") == kUnifiedGrant;
    if ((!unified && body.at("kind") != kEnrollmentGrant) ||
        body.at("recipient_public_key") != public_key_) return std::nullopt;
    auto host = EnrollmentDevice(body, unified);
    const bool desktop = !unified || body.at("desktop").get<bool>();
    const bool share = unified && body.at("share").get<bool>();
    const bool cloud = !unified || body.at("cloud").get<bool>();
    if (unified) host.endpoint = LocalEndpoint::FromJson(body.at("endpoint"));
    Require((desktop || share) && (!cloud || desktop) &&
            (!share || !host.endpoint.deskflow_pin.empty()) &&
            (!desktop || cloud || host.endpoint));
    if (unified) {
      host.desktop_in = false;
      host.desktop_out = desktop;
      host.share_out = share;
      host.lan_desktop_out = desktop && bool(host.endpoint);
    }
    const auto server_host = body.at("server_host").get<std::string>();
    const auto port_value = body.at("server_port").get<int64_t>();
    const auto issued = body.at("issued").get<int64_t>();
    const auto now = UnixTime(current_time);
    if (!body.at("server_port").is_number_integer() ||
        !body.at("issued").is_number_integer() ||
        (cloud ? (port_value < 1 || port_value > 65535 ||
            !EnrollmentServer(server_host, static_cast<unsigned>(port_value)))
               : (port_value != 0 || !server_host.empty())) || issued > now + 60 ||
        issued < now - kEnrollmentLifetime ||
        (!EnrollmentId(body.at("recipient_device_id").get<std::string>()) &&
         !(unified && body.at("recipient_device_id") == "")) ||
        !VerifySignature(host.public_key, packet.at("signature").get<std::string>(),
            envelope.dump())) return std::nullopt;

    const auto recipient = EnrollmentKey(false);
    if (!recipient || body.at("recipient_encryption_key") != PublicKeyHex(recipient.get()))
      return std::nullopt;
    const auto ciphertext = Unhex(envelope.at("ciphertext"), 6);
    auto tag = Unhex(envelope.at("tag"), 16);
    const auto nonce = Unhex(body.at("nonce"), 12);
    const auto aad = body.dump();
    PrivateBytes<32> aes_key, plain;
    DeriveEncryptionKey(recipient.get(), body.at("ephemeral_key"), nonce, aes_key);
    CipherContext cipher(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    int ignored = 0, length = 0, tail = 0;
    Require(cipher &&
        EVP_DecryptInit_ex(cipher.get(), EVP_aes_256_gcm(), nullptr,
            aes_key.data.data(), nonce.data()) == 1 &&
        EVP_DecryptUpdate(cipher.get(), nullptr, &ignored,
            reinterpret_cast<const uint8_t*>(aad.data()), static_cast<int>(aad.size())) == 1 &&
        EVP_DecryptUpdate(cipher.get(), plain.data.data(), &length,
            ciphertext.data(), static_cast<int>(ciphertext.size())) == 1 &&
        EVP_CIPHER_CTX_ctrl(cipher.get(), EVP_CTRL_GCM_SET_TAG,
            static_cast<int>(tag.size()), tag.data()) == 1 &&
        EVP_DecryptFinal_ex(cipher.get(), plain.data.data() + length, &tail) == 1 &&
        length + tail == 6);
    const std::string_view password(reinterpret_cast<const char*>(plain.data.data()), 6);
    Require(EnrollmentPassword(password));
    std::optional<EnrollmentGrant> result(std::in_place);
    result->host = host;
    result->server_host = server_host;
    result->server_port = static_cast<unsigned>(port_value);
    if (cloud) result->password.assign(password);
    else Require(password == "000000");
    result->unified = unified;
    result->desktop = desktop;
    result->share = share;
    return result;
  } catch (const std::exception&) {}
  return std::nullopt;
}

std::string TrustedDevices::LanProofNonce(std::string_view nonce, std::string_view lan_id) {
  Require(IsHex(std::string(nonce), 32) && IsHex(std::string(lan_id), 16));
  const auto payload = Json::array({"medesk.lan.proof.v1", nonce, lan_id}).dump();
  std::array<unsigned char, 32> digest{};
  SHA256(reinterpret_cast<const unsigned char*>(payload.data()), payload.size(), digest.data());
  return Hex(digest.data(), digest.size());
}
std::string TrustedDevices::Nonce() {
  std::array<uint8_t, 32> bytes{};
  Require(RAND_bytes(bytes.data(), bytes.size()) == 1);
  return Hex(bytes.data(), bytes.size());
}

nlohmann::json TrustedDevices::Prove(const std::string& nonce,
    const std::string& device_id, const std::string& name, bool lan) const {
  Require(IsHex(nonce, 32) && Label(device_id) && Label(name));
  const Device device{public_key_, name, device_id};
  const auto text = Transcript(nonce, device, lan);
  return {{"type", "device_trust_proof"}, {"version", 1}, {"nonce", nonce},
          {"public_key", public_key_}, {"device_id", device_id}, {"name", name},
          {"signature", Sign(text)}};
}

std::string TrustedDevices::Sign(std::string_view text) const {
  Context context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
  std::array<uint8_t, 64> signature{};
  size_t size = signature.size();
  Require(context && EVP_DigestSignInit(context.get(), nullptr, nullptr, nullptr, key_.get()) == 1 &&
          EVP_DigestSign(context.get(), signature.data(), &size,
                         reinterpret_cast<const uint8_t*>(text.data()), text.size()) == 1 && size == 64);
  return Hex(signature.data(), signature.size());
}

std::optional<TrustedDevices::Device> TrustedDevices::Verify(
    const nlohmann::json& proof, const std::string& nonce, bool lan) {
  try {
    if (proof.at("version") != 1 || proof.at("nonce") != nonce || !IsHex(nonce, 32))
      return std::nullopt;
    Device device{proof.at("public_key"), proof.at("name"), proof.at("device_id")};
    if (!Label(device.name) || !Label(device.device_id)) return std::nullopt;
    const auto public_key = Unhex(device.public_key, 32);
    const auto signature = Unhex(proof.at("signature"), 64);
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(
        EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, public_key.data(), public_key.size()),
        EVP_PKEY_free);
    Context context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    const auto text = Transcript(nonce, device, lan);
    if (key && context && EVP_DigestVerifyInit(context.get(), nullptr, nullptr, nullptr, key.get()) == 1 &&
        EVP_DigestVerify(context.get(), signature.data(), signature.size(),
                         reinterpret_cast<const uint8_t*>(text.data()), text.size()) == 1)
      return device;
  } catch (const std::exception&) {}
  return std::nullopt;
}

bool TrustedDevices::Contains(const std::string& public_key) const {
  std::lock_guard lock(mutex_);
  return devices_.count(public_key) != 0;
}
std::optional<TrustedDevices::Device> TrustedDevices::Find(const std::string& public_key) const {
  std::lock_guard lock(mutex_);
  const auto it = devices_.find(public_key);
  return it == devices_.end() ? std::nullopt : std::optional(it->second);
}
void TrustedDevices::TouchEndpoint(const std::string& public_key,
                                   const std::string& ip, unsigned port) {
  std::lock_guard lock(mutex_);
  const auto it = devices_.find(public_key);
  // An unknown key or an unchanged address must not rewrite the store.
  if (it == devices_.end() || it->second.endpoint.ip == ip) return;
  auto next = devices_;
  next[public_key].endpoint.ip = ip;
  // The port is only trustworthy when we dialled the peer ourselves; an
  // incoming TCP peer port is ephemeral and must not overwrite the pinned one.
  if (port) next[public_key].endpoint.port = port;
  Save(next);
  devices_.swap(next);
}
bool TrustedDevices::AllowsDesktop(const std::string& public_key) const {
  const auto device = Find(public_key);
  return device && device->desktop_in;
}
std::vector<TrustedDevices::Device> TrustedDevices::List() const {
  std::lock_guard lock(mutex_);
  std::vector<Device> result;
  for (const auto& [key, device] : devices_) result.push_back(device);
  return result;
}
void TrustedDevices::Save(const std::map<std::string, Device>& devices) const {
  nlohmann::json saved{{"version", 3}, {"devices", nlohmann::json::array()}};
  for (const auto& [_, device] : devices)
    saved["devices"].push_back(device.ToJson());
  const auto text = saved.dump(2);
  Require(text.size() <= 64 * 1024);
  private_file::Write(path_, text);
}
void TrustedDevices::Add(const Device& device) {
  Require(IsHex(device.public_key, 32) && Label(device.name) && Label(device.device_id));
  std::lock_guard lock(mutex_);
  const auto existing = devices_.find(device.public_key);
  if (existing != devices_.end() && existing->second == device) return;
  (void)Device::FromJson(device.ToJson());
  Require(existing != devices_.end() || devices_.size() < kMaxTrustedDevices);
  auto next = devices_;
  next[device.public_key] = device;
  Save(next);
  devices_.swap(next);
}
void TrustedDevices::Remove(const std::string& public_key) {
  std::lock_guard lock(mutex_);
  if (!devices_.contains(public_key)) return;
  auto next = devices_;
  next.erase(public_key);
  Save(next);
  devices_.swap(next);
}
void TrustedDevices::Replace(const std::vector<Device>& devices) {
  Require(devices.size() <= kMaxTrustedDevices);
  std::map<std::string, Device> next;
  for (const auto& device : devices) {
    Require(IsHex(device.public_key, 32) && Label(device.name) && Label(device.device_id));
    (void)Device::FromJson(device.ToJson());
    Require(next.emplace(device.public_key, device).second);
  }
  std::lock_guard lock(mutex_);
  if (next == devices_) return;
  Save(next);
  devices_.swap(next);
}
}  // namespace crossdesk
