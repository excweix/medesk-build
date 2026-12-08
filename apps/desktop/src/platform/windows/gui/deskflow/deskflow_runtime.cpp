#include "platform/windows/gui/deskflow/deskflow_runtime.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <ipifcons.h>

#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <cstdio>
#include <fstream>
#include <iterator>
#include <memory>
#include <utility>
#include <stdexcept>

#include "features/input/deskflow_profile.h"

namespace crossdesk {
namespace {

void Require(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

std::filesystem::path BundleDirectory() {
  std::wstring path(32768, L'\0');
  const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
  Require(length && length < path.size(), "Cannot locate installed medesk");
  path.resize(length);
  return std::filesystem::path(path).parent_path() / "Deskflow";
}

std::string OnLinkAddress(const std::string& peer) {
  const auto ip = deskflow_share::PrivateV4(peer);
  if (!ip) return {};
  SOCKADDR_INET destination{}, source{};
  destination.Ipv4.sin_family = AF_INET;
  destination.Ipv4.sin_addr.S_un.S_addr = htonl(*ip);
  DWORD index = 0;
  if (GetBestInterface(destination.Ipv4.sin_addr.S_un.S_addr, &index) != NO_ERROR || !index)
    return {};
  MIB_IPFORWARD_ROW2 route{};
  if (GetBestRoute2(nullptr, index, nullptr, &destination, 0, &route, &source) != NO_ERROR ||
      source.si_family != AF_INET ||
      (route.NextHop.si_family != AF_INET && route.NextHop.si_family != AF_UNSPEC) ||
      route.NextHop.Ipv4.sin_addr.S_un.S_addr != 0 ||
      route.DestinationPrefix.PrefixLength == 0 || route.DestinationPrefix.PrefixLength >= 32)
    return {};
  MIB_IF_ROW2 iface{};
  iface.InterfaceLuid = route.InterfaceLuid;
  if (GetIfEntry2(&iface) != NO_ERROR || iface.OperStatus != IfOperStatusUp ||
      !iface.InterfaceAndOperStatusFlags.HardwareInterface ||
      (iface.Type != IF_TYPE_ETHERNET_CSMACD && iface.Type != IF_TYPE_IEEE80211))
    return {};
  const uint32_t host = ntohl(source.Ipv4.sin_addr.S_un.S_addr);
  char buffer[16]{};
  std::snprintf(buffer, sizeof(buffer), "%u.%u.%u.%u", host >> 24,
                (host >> 16) & 255, (host >> 8) & 255, host & 255);
  const auto local = deskflow_share::PrivateV4(buffer);
  if (!local || *local == *ip) return {};
  const uint32_t hostmask = 0xffffffffu >> route.DestinationPrefix.PrefixLength;
  if ((*ip & ~hostmask) != (*local & ~hostmask) ||
      (*ip & hostmask) == hostmask || (*ip & hostmask) == 0) return {};
  return buffer;
}

std::string RoutedAddress(const std::string& peer) {
  // The office network can span several subnets, so the peer may be reached
  // through a router. It is still a private address behind a physical link,
  // and Deskflow pins the peer's TLS identity, so sharing stays authenticated.
  const auto ip = deskflow_share::PrivateV4(peer);
  if (!ip) return {};
  SOCKADDR_INET destination{}, source{};
  destination.Ipv4.sin_family = AF_INET;
  destination.Ipv4.sin_addr.S_un.S_addr = htonl(*ip);
  DWORD index = 0;
  if (GetBestInterface(destination.Ipv4.sin_addr.S_un.S_addr, &index) != NO_ERROR || !index)
    return {};
  MIB_IPFORWARD_ROW2 route{};
  if (GetBestRoute2(nullptr, index, nullptr, &destination, 0, &route, &source) != NO_ERROR ||
      source.si_family != AF_INET)
    return {};
  MIB_IF_ROW2 iface{};
  iface.InterfaceLuid = route.InterfaceLuid;
  if (GetIfEntry2(&iface) != NO_ERROR || iface.OperStatus != IfOperStatusUp ||
      !iface.InterfaceAndOperStatusFlags.HardwareInterface ||
      (iface.Type != IF_TYPE_ETHERNET_CSMACD && iface.Type != IF_TYPE_IEEE80211))
    return {};
  const uint32_t host = ntohl(source.Ipv4.sin_addr.S_un.S_addr);
  char buffer[16]{};
  std::snprintf(buffer, sizeof(buffer), "%u.%u.%u.%u", host >> 24,
                (host >> 16) & 255, (host >> 8) & 255, host & 255);
  const auto local = deskflow_share::PrivateV4(buffer);
  if (!local || *local == *ip) return {};
  return buffer;
}

void Write(const std::filesystem::path& path, const std::string& text) {
  auto tmp = path;
  tmp += L".tmp";
  {
    std::ofstream stream(tmp, std::ios::binary | std::ios::trunc);
    stream << text;
    stream.close();
    Require(stream.good(), "Cannot write the Deskflow profile");
  }
  if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    DeleteFileW(tmp.c_str());
    throw std::runtime_error("Cannot save the Deskflow profile");
  }
}

void CreateIdentity(const std::filesystem::path& path) {
  std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(
      EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "prime256v1"), EVP_PKEY_free);
  std::unique_ptr<X509, decltype(&X509_free)> cert(X509_new(), X509_free);
  std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new(BIO_s_mem()), BIO_free);
  Require(key && cert && bio, "Cannot generate Deskflow TLS identity");
  auto* name = X509_get_subject_name(cert.get());
  unsigned char serial[16]{};
  Require(RAND_bytes(serial, sizeof(serial)) == 1, "Cannot generate TLS serial");
  serial[0] &= 0x7f; serial[15] |= 1;
  std::unique_ptr<BIGNUM, decltype(&BN_free)> number(BN_bin2bn(serial, sizeof(serial), nullptr), BN_free);
  Require(number && BN_to_ASN1_INTEGER(number.get(), X509_get_serialNumber(cert.get())) &&
      X509_set_version(cert.get(), 2) == 1 &&
      X509_gmtime_adj(X509_getm_notBefore(cert.get()), -300) &&
      X509_gmtime_adj(X509_getm_notAfter(cert.get()), 5L * 365 * 86400) &&
      X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
          reinterpret_cast<const unsigned char*>("medesk-deskflow"), -1, -1, 0) == 1 &&
      X509_set_issuer_name(cert.get(), name) == 1 &&
      X509_set_pubkey(cert.get(), key.get()) == 1 &&
      X509_sign(cert.get(), key.get(), EVP_sha256()) > 0 &&
      PEM_write_bio_X509(bio.get(), cert.get()) == 1 &&
      PEM_write_bio_PrivateKey(bio.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr) == 1,
      "Cannot encode Deskflow TLS identity");
  char* bytes = nullptr;
  const long length = BIO_get_mem_data(bio.get(), &bytes);
  Require(length > 0 && bytes, "Cannot serialize Deskflow TLS identity");
  Write(path, std::string(bytes, static_cast<size_t>(length)));
}

}  // namespace

DeskflowRuntime::DeskflowRuntime(std::filesystem::path directory)
    : directory_(std::move(directory)), bundle_(BundleDirectory()) {}

DeskflowRuntime::~DeskflowRuntime() { stop(); }

bool DeskflowRuntime::available() const {
  std::error_code ec;
  return std::filesystem::is_regular_file(bundle_ / "deskflow-core.exe", ec) &&
      std::filesystem::is_regular_file(bundle_ / "settings" / "Deskflow.conf", ec);
}

std::string DeskflowRuntime::fingerprint() {
  // Cached: callers poll this every UI tick, and the identity cannot change
  // while the process runs.
  if (!fingerprint_.empty()) return fingerprint_;
  const auto path = directory_ / "tls" / "deskflow.pem";
  std::filesystem::create_directories(path.parent_path());
  if (!std::filesystem::exists(path)) CreateIdentity(path);
  Require(std::filesystem::file_size(path) <= 65536, "Invalid Deskflow TLS identity");
  std::ifstream file(path, std::ios::binary);
  const std::string data{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
  std::unique_ptr<BIO, decltype(&BIO_free)> bio(
      BIO_new_mem_buf(data.data(), static_cast<int>(data.size())), BIO_free);
  Require(bio != nullptr, "Cannot read Deskflow TLS identity");
  std::unique_ptr<X509, decltype(&X509_free)> cert(
      PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr), X509_free);
  std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(
      PEM_read_bio_PrivateKey(bio.get(), nullptr, nullptr, nullptr), EVP_PKEY_free);
  unsigned char bytes[EVP_MAX_MD_SIZE]{};
  unsigned size = 0;
  Require(cert && key && X509_check_private_key(cert.get(), key.get()) == 1 &&
          X509_cmp_current_time(X509_get0_notBefore(cert.get())) < 0 &&
          X509_cmp_current_time(X509_get0_notAfter(cert.get())) > 0 &&
          X509_digest(cert.get(), EVP_sha256(), bytes, &size) == 1 && size == 32,
          "Invalid or expired Deskflow TLS identity");
  std::string hex;
  for (unsigned i = 0; i < size; ++i) {
    hex.push_back("0123456789abcdef"[bytes[i] >> 4]);
    hex.push_back("0123456789abcdef"[bytes[i] & 15]);
  }
  fingerprint_ = hex;
  return hex;
}

bool DeskflowRuntime::running() const {
  return process_ && WaitForSingleObject(process_, 0) == WAIT_TIMEOUT;
}

std::string DeskflowRuntime::LocalAddress(const std::string& peer) { return OnLinkAddress(peer); }

std::string DeskflowRuntime::SharingAddress(const std::string& peer) {
  const auto on_link = OnLinkAddress(peer);
  return on_link.empty() ? RoutedAddress(peer) : on_link;
}

bool DeskflowRuntime::route_valid() const {
  return !peer_ip_.empty() && SharingAddress(peer_ip_) == local_ip_;
}

void DeskflowRuntime::start(bool receive, const std::string& peer_ip,
                            const std::string& peer_pin, int direction) {
  Require(!running(), "Stop the current keyboard sharing session first");
  stop();
  Require(available(), "Deskflow was not installed with medesk");
  const auto local_ip = SharingAddress(peer_ip);
  Require(!local_ip.empty(), "Peer must be on the same private network");
  const auto pin = deskflow_share::Pin(peer_pin);
  Require(!pin.empty(), "Enter the other computer's SHA-256 fingerprint");
  Require(pin != fingerprint(), "Use the other computer's fingerprint, not this computer's");
  const auto tls = directory_ / "tls";
  Write(tls / "trusted-clients", receive ? "" : "v2:sha256:" + pin + "\n");
  Write(tls / "trusted-servers", receive ? "v2:sha256:" + pin + "\n" : "");
  Write(directory_ / "deskflow-server.conf", deskflow_share::Layout(direction));
  auto settings = directory_ / "Deskflow.conf";
  Write(settings, deskflow_share::Settings(receive, local_ip, peer_ip));
  const auto exe = bundle_ / "deskflow-core.exe";
  auto command = L"\"" + exe.wstring() + L"\" " + (receive ? L"client" : L"server") +
      L" --new-instance --settings \"" + settings.wstring() + L"\"";
  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  Require(job != nullptr, "Cannot manage the Deskflow process");
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION pi{};
  if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) ||
      !CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE,
                      CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, bundle_.c_str(), &startup, &pi)) {
    CloseHandle(job);
    throw std::runtime_error("Cannot start Deskflow");
  }
  if (!AssignProcessToJobObject(job, pi.hProcess) || ResumeThread(pi.hThread) == DWORD(-1)) {
    TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(job);
    throw std::runtime_error("Cannot supervise Deskflow");
  }
  CloseHandle(pi.hThread);
  process_ = pi.hProcess;
  job_ = job;
  local_ip_ = local_ip;
  peer_ip_ = peer_ip;
}

void DeskflowRuntime::stop() {
  if (job_) { CloseHandle(job_); job_ = nullptr; }
  if (process_) {
    WaitForSingleObject(process_, 250);
    CloseHandle(process_);
    process_ = nullptr;
  }
  local_ip_.clear();
  peer_ip_.clear();
}

}  // namespace crossdesk
