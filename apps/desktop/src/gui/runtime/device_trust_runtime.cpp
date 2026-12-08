#include "runtime/gui_runtime.h"

#include "features/input/deskflow_profile.h"
#include "platform.h"
#include "rd_log.h"
#ifdef _WIN32
#include <Windows.h>
#include <wincred.h>
#endif

namespace crossdesk {

std::string GuiRuntime::MedeskCredentialTarget(const std::string& device_id) const {
  if (!trusted_devices_ || !config_center_ || device_id.empty()) return {};
  std::string key;
  for (const auto& entry : trusted_devices_->List()) {
    if (entry.device_id != device_id || !entry.desktop_out) continue;
    if (!key.empty()) return {};  // Ambiguous ID: fail closed.
    key = entry.public_key;
  }
  const bool self_hosted = config_center_->IsSelfHosted();
  const std::string host = self_hosted ? config_center_->GetSignalServerHost()
                                       : config_center_->GetDefaultServerHost();
  const unsigned port = self_hosted
                            ? static_cast<unsigned>(config_center_->GetSignalServerPort())
                            : static_cast<unsigned>(config_center_->GetDefaultSignalServerPort());
  if (key.empty()) {
    // Unpaired manual connections still honour "remember password". The entry
    // stays scoped to this Windows user and this signal server, and is keyed by
    // device ID only, so it never unlocks a different peer.
    return "medesk:manual-v1/" +
           nlohmann::json::array({host, port, device_id}).dump(-1, ' ', true);
  }
  return "medesk:enrolled-v2/" +
         nlohmann::json::array({host, port, device_id, key}).dump(-1, ' ', true);
}

std::string GuiRuntime::MedeskLanCredentialTarget(const std::string& identity) const {
  if (!config_center_ || identity.empty()) return {};
  const bool self_hosted = config_center_->IsSelfHosted();
  const std::string host = self_hosted ? config_center_->GetSignalServerHost()
                                       : config_center_->GetDefaultServerHost();
  const unsigned port = self_hosted
                            ? static_cast<unsigned>(config_center_->GetSignalServerPort())
                            : static_cast<unsigned>(config_center_->GetDefaultSignalServerPort());
  // Scoped to the Windows user, this signal server and the peer's LAN identity,
  // so a renamed machine or a reused address cannot inherit a password.
  return "medesk:lan-v1/" +
         nlohmann::json::array({host, port, identity}).dump(-1, ' ', true);
}

std::string GuiRuntime::MedeskReadCredentialAt(const std::string& target) const {
#ifdef _WIN32
  if (target.empty()) return {};
  const std::wstring wide(target.begin(), target.end());
  PCREDENTIALW credential = nullptr;
  if (!CredReadW(wide.c_str(), CRED_TYPE_GENERIC, 0, &credential)) return {};
  std::string password;
  if (credential->CredentialBlob && credential->CredentialBlobSize > 0 &&
      credential->CredentialBlobSize <= 6) {
    const auto* bytes = reinterpret_cast<const char*>(credential->CredentialBlob);
    password.assign(bytes, credential->CredentialBlobSize);
    SecureZeroMemory(credential->CredentialBlob, credential->CredentialBlobSize);
    if (password.find('\0') != std::string::npos) password.clear();
  }
  CredFree(credential);
  return password;
#else
  (void)target;
  return {};
#endif
}

bool GuiRuntime::MedeskSaveCredentialAt(const std::string& target,
                                        const std::string& password) const {
#ifdef _WIN32
  if (target.empty() || password.empty() || password.size() > 6 ||
      password.find('\0') != std::string::npos) return false;
  std::wstring wide(target.begin(), target.end());
  CREDENTIALW credential{};
  credential.Type = CRED_TYPE_GENERIC;
  credential.TargetName = wide.data();
  credential.CredentialBlobSize = static_cast<DWORD>(password.size());
  credential.CredentialBlob = reinterpret_cast<LPBYTE>(const_cast<char*>(password.data()));
  credential.Persist = CRED_PERSIST_LOCAL_MACHINE;  // Per Windows user; not roaming.
  if (CredWriteW(&credential, 0)) return true;
  LOG_WARN("medesk could not save the device credential");
  return false;
#else
  (void)target;
  (void)password;
  return false;
#endif
}

void GuiRuntime::MedeskForgetCredentialAt(const std::string& target) const {
#ifdef _WIN32
  if (target.empty()) return;
  const std::wstring wide(target.begin(), target.end());
  CredDeleteW(wide.c_str(), CRED_TYPE_GENERIC, 0);
#else
  (void)target;
#endif
}

std::string GuiRuntime::MedeskReadCredential(const std::string& device_id) const {
  const auto target = MedeskCredentialTarget(device_id);
  if (target.empty()) return {};
  // "Remember password" is an explicit per-device choice. The ask-every-time
  // policy must not silently empty a credential the user asked us to keep.
  return MedeskReadCredentialAt(target);
}

bool GuiRuntime::MedeskSaveCredential(const std::string& device_id,
                                     const std::string& password) const {
  const auto target = MedeskCredentialTarget(device_id);
  if (target.empty()) return false;
  return MedeskSaveCredentialAt(target, password);
}

void GuiRuntime::MedeskForgetCredential(const std::string& device_id) const {
  const auto target = MedeskCredentialTarget(device_id);
  if (target.empty()) return;
  MedeskForgetCredentialAt(target);
}

void GuiRuntime::InitializeTrustedDevices(const std::filesystem::path& directory) {
  try {
    trusted_devices_ = std::make_unique<TrustedDevices>(directory, cache_path_);
  } catch (const std::exception& error) {
    LOG_ERROR("Cannot load trusted devices: {}", error.what());
    // The independent persisted switch stays enabled on identity/store failure.
  }
}

bool GuiRuntime::TrustedControllerAllowed(const std::string& id) {
#ifdef _WIN32
  if (managed_host_frontend_ && id.rfind("lan/", 0) != 0) {
    std::lock_guard lock(local_host_state_mutex_);
    return mirrored_controllers_.contains(id);
  }
#endif
  // The master admission switch wins over every other policy: when the user
  // turned "allow being controlled" off, no incoming controller is admitted.
  if (!config_center_ || !config_center_->IsAllowBeingControlled()) return false;
  if (!config_center_->IsTrustedDevicesOnly()) return true;
  std::lock_guard lock(controller_trust_mutex_);
  const auto it = controller_trust_.find(id);
  return it != controller_trust_.end() && it->second.IsTrusted(trusted_devices_.get());
}

bool GuiRuntime::BeginControllerTrust(const std::string& id, PeerEventHandler* events) {
  // The master admission switch rejects the controller before any trust work.
  if (!config_center_ || !config_center_->IsAllowBeingControlled()) return false;
  if (managed_host_frontend_ && !events->IsDirect()) return TrustedControllerAllowed(id);
  const bool required = config_center_->IsTrustedDevicesOnly();
  std::lock_guard lock(controller_trust_mutex_);
  const auto previous = controller_trust_.find(id);
  // Non-connected statuses clear this state. Duplicate Connected notifications
  // in the same application session must not restart the challenge or timeout.
  if (previous != controller_trust_.end() && previous->second.events == events) {
    auto& state = previous->second;
    const bool allowed = !required || state.IsTrusted(trusted_devices_.get());
    state.pending = !allowed;
    return allowed;
  }
  ControllerTrust state;
  state.events = events;
  state.pending = required;
  state.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  try {
    if (!trusted_devices_) state.invalid = true;
    else state.nonce = TrustedDevices::Nonce();
  } catch (...) { state.invalid = true; }
  controller_trust_[id] = std::move(state);
  return !required;
}

void GuiRuntime::ForgetControllerTrust(const std::string& id, PeerEventHandler* events) {
  std::lock_guard lock(controller_trust_mutex_);
  const auto it = controller_trust_.find(id);
  if (it != controller_trust_.end() && it->second.events == events)
    controller_trust_.erase(it);
}

int GuiRuntime::SendTrustMessage(const std::string& id, const nlohmann::json& message) {
  const auto text = message.dump();
  return WithController(id, [&](MiniRtcPeerPtr* peer, const std::string& wire) {
    return PeerSendReliableDataFrameToPeer(peer, text.data(), text.size(),
        control_data_label_.c_str(), wire.data(), wire.size());
  }, false);
}

bool GuiRuntime::HandleDeviceTrustMessage(const std::string& id, PeerEventHandler* events,
                                         const char* data, size_t size) {
  if (!data || size > 4096) return false;
  const auto message = nlohmann::json::parse(data, data + size, nullptr, false);
  if (!message.is_object()) return false;
  const auto type_it = message.find("type");
  if (type_it == message.end()) return false;
  if (*type_it == static_cast<int>(ControlType::host_infomation)) {
    // Advertise through an existing message so disabled restrictions send no
    // unfamiliar protocol messages to legacy clients. Retain only bounded,
    // inert metadata until the connection's proof has been accepted.
    std::lock_guard lock(controller_trust_mutex_);
    const auto it = controller_trust_.find(id);
    if (it != controller_trust_.end() && it->second.events == events) {
      const auto capability = message.find("device_trust_version");
      if (capability != message.end() && *capability == 1) it->second.capable = true;
      if (it->second.pending) {
        it->second.early_host_info.assign(data, size);
        return true;
      }
    }
    return false;
  }
  if (!type_it->is_string()) return false;
  const auto type = type_it->get<std::string>();
  if (type.rfind("device_trust_", 0) != 0) return false;
  if (!trusted_devices_) return true;
  try {
    if (type == "device_trust_challenge") {
      const auto props = FindRemoteSession(id);
      if (!props || props->closing_ || props->peer_events_.get() != events ||
          message.at("version") != 1) return true;
      const auto wire = events->WireId(id);
      const auto proof = trusted_devices_->Prove(message.at("nonce"),
          props->local_id_, GetHostName()).dump();
      PeerSendReliableDataFrameToPeer(props->peer_, proof.data(), proof.size(),
          control_data_label_.c_str(), wire.data(), wire.size());
    } else if (type == "device_trust_proof") {
      std::lock_guard lock(controller_trust_mutex_);
      const auto it = controller_trust_.find(id);
      if (it == controller_trust_.end() || it->second.events != events) return true;
      auto& state = it->second;
      if (state.invalid || state.verified || std::chrono::steady_clock::now() >= state.deadline)
        return true;
      // Accept once per fresh challenge; malformed/replayed proofs grant nothing.
      state.verified = TrustedDevices::Verify(message, state.nonce);
      if (!state.verified) state.invalid = true;
    }
  } catch (const std::exception&) {
    // Untrusted protocol input never escapes the transport callback.
  }
  return true;
}

void GuiRuntime::TickControllerTrust() {
  struct Action {
    std::string id;
    PeerEventHandler* events;
    std::string nonce;
    int kind;
    std::string host_info;
  };
  std::vector<Action> actions;
  const auto now = std::chrono::steady_clock::now();
  const bool required = config_center_->IsTrustedDevicesOnly();
  // The admission switch closes existing controller sessions immediately:
  // disabling "allow being controlled" must not wait for a timeout.
  const bool rejected = !config_center_ || !config_center_->IsAllowBeingControlled();
  {
    std::lock_guard lock(controller_trust_mutex_);
    for (auto& [id, state] : controller_trust_) {
      if (managed_host_frontend_ && state.events == peer_events_.get()) continue;
      if (state.closing) continue;
      if (rejected) {
        state.invalid = true;
        state.closing = true;
        actions.push_back({id, state.events, {}, -1});
        continue;
      }
      const bool trusted = state.IsTrusted(trusted_devices_.get());
      if (required && (state.invalid || (state.verified && !trusted) ||
                       (!state.verified && now >= state.deadline))) {
        state.invalid = true;
        state.closing = true;
        actions.push_back({id, state.events, {}, -1});
      } else if (state.pending && (!required || trusted)) {
        state.pending = false;
        actions.push_back({id, state.events, {}, 1, std::exchange(state.early_host_info, {})});
      }
      if ((required || state.capable) && !state.invalid && !state.verified &&
          now < state.deadline && now >= state.next_challenge) {
        state.next_challenge = now + std::chrono::seconds(1);
        actions.push_back({id, state.events, state.nonce, 0});
      }
    }
  }
  for (const auto& action : actions) {
    const auto events = ControllerEvents(action.id);
    if (!events || events.get() != action.events) continue;
    auto callback = events->EnterCallback();
    if (!callback) continue;
    if (action.kind < 0) {
      LOG_WARN("Reject controller: trusted device verification required");
      transfers_.Cancel(events.get(), action.id);
      remote_input_.Disconnect(action.id);
      CloseServerController(action.id);
    } else if (action.kind > 0) {
      events->ApplyConnectionStatus(MiniRtcConnectionStatus::MiniRtcConnectionConnected, action.id);
      if (!action.host_info.empty()) {
        const auto wire = events->WireId(action.id);
        PeerEventHandler::OnReceiveDataBuffer(action.host_info.data(), action.host_info.size(),
            wire.data(), wire.size(), control_data_label_.data(), control_data_label_.size(), events.get());
      }
    } else {
      SendTrustMessage(action.id, {{"type", "device_trust_challenge"},
          {"version", 1}, {"nonce", action.nonce}});
    }
  }
}

std::optional<TrustedDevices::Device> GuiRuntime::VerifiedController(const std::string& id) {
  std::lock_guard lock(controller_trust_mutex_);
  const auto it = controller_trust_.find(id);
  return it == controller_trust_.end() || it->second.invalid
      ? std::nullopt : it->second.verified;
}
bool GuiRuntime::TrustController(const std::string& id, const std::string& expected_key) {
  if (!trusted_devices_ || !IsAuthorizedController(id)) return false;
  const auto device = VerifiedController(id);
  if (!device || device->public_key != expected_key) return false;
  return AddTrustedDevice(*device);
}
bool GuiRuntime::AddTrustedDevice(const TrustedDevices::Device& device) {
#ifdef _WIN32
  if (managed_host_frontend_) return SendLocalHostCommand({{"op", "trust_add"},
      {"device_record", device.ToJson()}});
#endif
  if (!trusted_devices_) return false;
  try { trusted_devices_->Add(device); }
  catch (const std::exception& error) { LOG_ERROR("Cannot trust device: {}", error.what()); return false; }
  // Local persistence completes before publishing. A shared-store failure
  // must not leave the in-memory trust list behind its own on-disk state.
  return PublishSharedIdentity();
}
bool GuiRuntime::HandleDeskflowPairMessage(const std::string& remote_id,
                                           const char* data, size_t size) {
  if (!data || size < 2 || size > 8192) return false;
  auto message = nlohmann::json::parse(data, data + size, nullptr, false);
  if (!message.is_object() ||
      message.value("type", nlohmann::json{}) != "deskflow_pair")
    return false;
#ifdef _WIN32
  try {
    if (message.value("version", 0) != 1) return true;
    // A viewer session lives in remote_sessions_; the computer being controlled
    // keeps its controller in lan_controllers_. Both sides must learn the
    // endpoint, otherwise only the machine that dialed out could share.
    std::shared_ptr<lan::Session> session;
    if (const auto props = FindRemoteSession(remote_id)) {
      if (props->closing_ || !props->lan_session_) return true;
      session = props->lan_session_;
    } else {
      std::shared_lock lock(remote_sessions_mutex_);
      const auto it = lan_controllers_.find(remote_id);
      if (it == lan_controllers_.end() || !it->second.session) return true;
      session = it->second.session;
    }
    if (!session) return true;
    std::string peer_address = session->incoming
        ? (session->channel ? session->channel->remote_address : std::string{})
        : session->target.address;
    if (peer_address.rfind("::ffff:", 0) == 0) peer_address.erase(0, 7);
    auto endpoint = TrustedDevices::LocalEndpoint::FromJson(message.at("endpoint"));
    if (!endpoint) return true;
    // The address this session actually reached always wins over the claim,
    // which keeps multi-homed hosts reachable without trusting a self-report.
    if (!peer_address.empty() && deskflow_share::PrivateV4(peer_address))
      endpoint.ip = peer_address;
    TrustedDevices::Device device;
    const auto& identity = message.at("device");
    device.public_key = identity.at("public_key").get<std::string>();
    device.device_id = identity.at("device_id").get<std::string>();
    device.name = identity.at("name").get<std::string>();
    device.desktop_in = device.desktop_out = true;
    device.lan_desktop_in = device.lan_desktop_out = true;
    device.share_in = device.share_out = true;
    device.endpoint = endpoint;
    if (trusted_devices_) {
      const auto existing = trusted_devices_->Find(device.public_key);
      if (existing) {
        auto updated = *existing;
        // Keep whatever this record already allows, but always refresh the
        // endpoint: a peer that moved to another address must stay reachable.
        updated.endpoint = endpoint;
        if (!existing->endpoint || existing->endpoint != endpoint)
          AddTrustedDevice(updated);
        return true;
      }
    }
    if (AddTrustedDevice(device)) {
      LOG_INFO("Keyboard sharing endpoint learned from the authenticated LAN session");
    }
  } catch (const std::exception& error) {
    LOG_WARN("Ignored invalid keyboard sharing pairing: {}", error.what());
  }
  return true;
#else
  (void)remote_id;
  return true;
#endif
}

bool GuiRuntime::RemoveTrustedDevice(const std::string& public_key) {
#ifdef _WIN32
  if (managed_host_frontend_) return SendLocalHostCommand({{"op", "trust_remove"}, {"key", public_key}});
#endif
  if (!trusted_devices_) return false;
  try { trusted_devices_->Remove(public_key); }
  catch (const std::exception& error) { LOG_ERROR("Cannot remove trusted device: {}", error.what()); return false; }
  TickControllerTrust();
  return PublishSharedIdentity();
}
}  // namespace crossdesk
