#include <cstring>
#include <utility>

#include <display_stream_id.h>

#include "rd_log.h"
#include "platform.h"
#ifdef _WIN32
#include "platform/windows/gui/deskflow/deskflow_runtime.h"
#endif
#include "runtime/gui_runtime.h"
#if defined(__linux__) && !defined(__OHOS__)
#include "platform/linux/headless/headless_console.h"
#endif

namespace crossdesk {
void GuiRuntime::RegisterStreams(MiniRtcPeerPtr* peer, size_t displays) {
  for (size_t i = 0; i < displays; ++i) {
    const auto id = MakeDisplayStreamId(i);
    MiniRtcAddVideoStream(peer, id.c_str());
  }
  MiniRtcAddAudioStream(peer, audio_label_.c_str());
  MiniRtcAddDataStream(peer, data_label_.c_str(), false);
  for (const auto& label :
       {mouse_label_, keyboard_label_, control_data_label_, file_label_,
        file_feedback_label_, clipboard_label_,
        std::string(clipboard_files::kControlStream),
        std::string(clipboard_files::kFileStream),
        std::string(clipboard_files::kFeedbackStream)})
    MiniRtcAddDataStream(peer, label.c_str(), true);
}
void GuiRuntime::InitializeLan() {
  if (unattended_host_ || stopping_ || lan_ ||
      !config_center_->IsIpDirectEnabled()) return;
#if defined(__linux__) && !defined(__OHOS__)
  if (HeadlessConsole::Instance().active()) return;
#endif
  lan_error_.clear();
  lan::SessionManager::Hooks hooks;
  hooks.prove = [this](const std::string& nonce, const std::string& host_lan_id) {
    if (!trusted_devices_) throw std::runtime_error("Device trust unavailable");
    return trusted_devices_->Prove(TrustedDevices::LanProofNonce(nonce, host_lan_id),
                                   client_id_, GetHostName(), true);
  };
  hooks.verify = [this](const nlohmann::json& proof, const std::string& nonce) {
    if (!lan_ || !trusted_devices_) return std::string{};
    const auto device = TrustedDevices::Verify(proof,
        TrustedDevices::LanProofNonce(nonce, lan_->identity().id()), true);
    return device ? device->public_key : std::string{};
  };
#ifdef _WIN32
  hooks.still_trusted = [this](const std::string& key, bool incoming, const std::string& address) {
    // An enrolled device is authorized independently of the "ask every time"
    // policy, which only governs ordinary password logins. The master
    // admission switch still applies to enrolled devices.
    if (!config_center_ || !config_center_->IsAllowBeingControlled()) return false;
    if (!trusted_devices_ || !lan_ || lan_stopping_) return false;
    const auto device = trusted_devices_->Find(key);
    // The public-key proof in the handshake already authenticates the peer,
    // so a changed address (DHCP lease, VPN, another NIC) must not silently
    // break a pairing: refresh the pinned endpoint instead of failing, which
    // used to force a password prompt on every single connection.
    if (!device || (incoming ? !device->lan_desktop_in : !device->lan_desktop_out))
      return false;
    trusted_devices_->TouchEndpoint(key, address);
    return true;
  };
#endif
  hooks.allow_control = [this] {
    return config_center_ && config_center_->IsAllowBeingControlled();
  };
  hooks.error = [this](const std::string& error) {
    if (!lan_stopping_ && !stopping_) lan_error_ = error;
  };
  hooks.prepare = [this](const std::shared_ptr<lan::Session>& session) {
    if (stopping_ || lan_stopping_ || devices_.EnsureCaptureReady() != 0)
      throw std::runtime_error("Capture initialization failed");
    const size_t displays = devices_.display_info_list().size();
    auto events = std::make_shared<PeerEventHandler>(*this);
    events->BindDirect(session);
    // Direct initialization must not depend on cloud login/configuration having
    // successfully populated the managed peer's MiniRtcParams snapshot.
    MiniRtcParams params{};
    std::snprintf(params.log_path, sizeof(params.log_path), "%s",
                  dll_log_path_.c_str());
    params.hardware_acceleration = true;
    params.native_video_output = true;
    params.av1_encoding = config_center_->GetVideoEncodeFormat() ==
                          ConfigCenter::VIDEO_ENCODE_FORMAT::AV1;
    params.enable_srtp = true;
    params.turn_mode = MiniRtcTurnMode::MiniRtcTurnDisabled;
    params.video_content_type = MiniRtcVideoContentType::ScreenContent;
    params.video_quality = MiniRtcVideoQuality::MiniRtcVideoQualityHigh;
    params.video_frame_rate = 30;
    params.video_degradation_preference =
        MiniRtcVideoDegradationPreference::MaintainResolution;
    params.on_receive_video_frame = PeerEventHandler::OnReceiveVideoBuffer;
    params.on_receive_audio_buffer = PeerEventHandler::OnReceiveAudioBuffer;
    params.on_receive_data_buffer = PeerEventHandler::OnReceiveDataBuffer;
    params.on_connection_status = PeerEventHandler::OnConnectionStatus;
    params.on_net_status_report = PeerEventHandler::OnNetStatusReport;
    params.user_id = session->local_id.c_str();
    params.user_data = events.get();
    if (!session->incoming) {
      auto props = FindRemoteSession(session->key);
      if (!props) throw std::runtime_error("LAN session cancelled");
      props->peer_events_ = events;
      props->local_id_ = session->local_id;
    }
    return [this, session, events, params, displays] {
      lan::SessionManager::Prepared result;
      result.callback_owner = events;
      result.drain_callbacks = [events] { events->Deactivate(); };
      result.peer = MiniRtcCreatePeer(&params);
      events->SetDirectPeer(result.peer);
      if (result.peer) RegisterStreams(result.peer, displays);
      return result;
    };
  };
  hooks.attached = [this](const std::shared_ptr<lan::Session>& session) {
    auto events =
        std::static_pointer_cast<PeerEventHandler>(session->callback_owner);
    std::unique_lock lock(remote_sessions_mutex_);
    if (session->incoming)
      lan_controllers_[session->key] = {session, events};
    else if (auto it = remote_sessions_.find(session->key);
             it != remote_sessions_.end())
      it->second->peer_ = session->peer;
  };
  hooks.connected = [this](const std::shared_ptr<lan::Session>& session) {
    auto events =
        std::static_pointer_cast<PeerEventHandler>(session->callback_owner);
    events->ApplyConnectionStatus(MiniRtcConnectionStatus::MiniRtcConnectionConnected, session->key);
    events->FlushEarlyData();
  };
  hooks.closed = [this](const std::shared_ptr<lan::Session>& session) {
    auto events =
        std::static_pointer_cast<PeerEventHandler>(session->callback_owner);
    bool attached = !session->incoming;
    if (session->incoming) {
      std::shared_lock lock(remote_sessions_mutex_);
      attached = lan_controllers_.count(session->key) != 0;
    }
    if (events) {
      if (attached)
        events->ApplyConnectionStatus(MiniRtcConnectionStatus::MiniRtcConnectionClosed, session->key);
      events->StopAccepting();
      transfers_.Cancel(events.get());
    }
    if (session->incoming) {
      std::unique_lock lock(remote_sessions_mutex_);
      lan_controllers_.erase(session->key);
    } else if (auto props = FindRemoteSession(session->key)) {
      // Surface the admission switch rejection so the dialog explains why the
      // host refused the connection instead of hinting at a wrong password.
      if (session->error == "ControlDisabled") lan_error_ = "ControlDisabled";
      // A rejected password must not be replayed from the credential store on
      // the next attempt; drop it and let the prompt ask again. A failed trust
      // handshake never carried a password, so its stored credential survives
      // and the fallback retry below reuses it instead of re-prompting.
      if (session->error == "InvalidCredentials") {
        if (props->remote_password_[0]) {
          if (!props->credential_target_.empty())
            MedeskForgetCredentialAt(props->credential_target_);
          if (!props->credential_endpoint_target_.empty() &&
              props->credential_endpoint_target_ != props->credential_target_)
            MedeskForgetCredentialAt(props->credential_endpoint_target_);
          std::memset(props->remote_password_, 0, sizeof(props->remote_password_));
          props->remember_password_ = false;
        } else if (session->target.address.size() >= 7) {
          // The host is not enrolled (one-sided pairing) or refused the trust
          // proof: silently retry once with the password the host accepted
          // before, so a paired-but-not-enrolled peer stays password-free.
          std::string stored;
          if (!props->credential_target_.empty())
            stored = MedeskReadCredentialAt(props->credential_target_);
          if (!lan::ValidPassword(stored) &&
              !props->credential_endpoint_target_.empty() &&
              props->credential_endpoint_target_ != props->credential_target_)
            stored = MedeskReadCredentialAt(props->credential_endpoint_target_);
          if (lan::ValidPassword(stored))
            lan_trust_fallback_ = {session->target.address, session->target.port,
                                   stored};
        }
      }
      CloseRemoteSession(props);
    }
  };
  try {
    lan_ = std::make_unique<lan::SessionManager>(
        path_manager_->GetConfigPath() / "lan", std::move(hooks));
  } catch (const std::exception& error) {
    lan_error_ = error.what();
    LOG_ERROR("LAN initialization failed: {}", error.what());
  }
}
void GuiRuntime::ApplyLanSettings() {
  if (config_center_->IsIpDirectEnabled()) {
    InitializeLan();
  } else {
    lan_connecting_.reset();
    lan_error_.clear();
    if (lan_ && !lan_stopping_) {
      lan_stopping_ = true;
      lan_->Stop();
    }
  }
}
bool GuiRuntime::LanAvailable() const {
  return lan_ && !lan_stopping_ && !stopping_;
}
void GuiRuntime::TickLan() {
  // The trust-fallback slot is filled by the closed hook; the retry must run
  // outside that callback, once the failed session has been torn down.
  if (lan_trust_fallback_ && LanAvailable() &&
      (!lan_connecting_ || lan_connecting_->closing)) {
    const auto fallback = *std::exchange(lan_trust_fallback_, std::nullopt);
    ConnectLan(fallback.address, fallback.port, fallback.password, true);
  }
  if (lan_) lan_->Tick();
  if (lan_ && lan_stopping_ && lan_->Quiescent()) {
    // Drain async authentication, media preparation and callbacks before
    // releasing the manager. A quick off/on waits here before rebinding.
    lan_.reset();
    lan_stopping_ = false;
    InitializeLan();
  }
}
void GuiRuntime::ConnectLan(const std::string& address, unsigned port,
                            std::string password, bool remember_password,
                            const TrustedDevices::Device* trusted) {
  if (!LanAvailable() || (lan_connecting_ && !lan_connecting_->closing))
    return;
  try {
    auto props = std::make_shared<RemoteSession>();
    // Key the password by the endpoint the transport really dials. The raw
    // input still carries an optional ":port" suffix, and the UI resolves the
    // stored password from the normalised pair, so both sides must agree here.
    const auto [endpoint_ip, endpoint_port] = lan::ParseEndpoint(address, port);
    props->credential_endpoint_target_ = MedeskLanCredentialTarget(
        endpoint_ip + ":" + std::to_string(endpoint_port));
    // A signed LAN identity survives address changes, so prefer it; the
    // endpoint stays as a fallback for peers first reached by a typed IP.
    const std::string signed_identity =
        trusted && !trusted->endpoint.lan_id.empty()
            ? std::string(trusted->endpoint.lan_id)
            : std::string{};
    props->credential_target_ =
        signed_identity.empty() ? props->credential_endpoint_target_
                                : MedeskLanCredentialTarget(signed_identity);
    // A signed handshake is password-free by contract (the host rejects a
    // trust key combined with a password), so only the typed-IP path resolves
    // a stored credential, and it always uses the endpoint key.
    bool stored = false;
    if (!trusted && !lan::ValidPassword(password)) {
      password = MedeskReadCredentialAt(props->credential_endpoint_target_);
      stored = lan::ValidPassword(password);
    }
    if (lan::ValidPassword(password)) {
      const auto width = std::min(sizeof(props->remote_password_) - 1, password.size());
      std::memcpy(props->remote_password_, password.data(), width);
    }
    // A stored credential is already persistent; one typed into the prompt is
    // only kept when "remember password" is still ticked.
    props->remember_password_ = stored || remember_password;
    auto session = trusted
        ? lan_->Connect(address, port, password, trusted->public_key,
                        trusted->endpoint.lan_certificate, trusted->endpoint.lan_id)
        : lan_->Connect(address, port, std::move(password));
    lan_connecting_ = session;
    props->lan_session_ = session;
    props->remote_id_ = session->key;
    props->connection_status_ = MiniRtcConnectionStatus::MiniRtcConnectionConnecting;
    props->connection_auth_.Complete();
    {
      std::unique_lock lock(remote_sessions_mutex_);
      remote_sessions_[session->key] = props;
    }
    focused_remote_id_ = session->key;
    show_connection_status_window_ = false;
    lan_error_.clear();
  } catch (const std::exception& error) {
    lan_error_ = error.what();
  }
}
std::shared_ptr<PeerEventHandler> GuiRuntime::ControllerEvents(
    const std::string& id) {
  std::shared_lock lock(remote_sessions_mutex_);
  auto it = lan_controllers_.find(id);
  return it == lan_controllers_.end()
             ? (id.rfind("lan/", 0) == 0 ? nullptr : peer_events_)
             : it->second.events;
}
int GuiRuntime::WithController(
    const std::string& id,
    const std::function<int(MiniRtcPeerPtr*, const std::string&)>& operation,
    bool require_trusted) {
  if (require_trusted && !TrustedControllerAllowed(id)) return -1;
  std::shared_lock lock(remote_sessions_mutex_);
  auto it = lan_controllers_.find(id);
  auto events = it == lan_controllers_.end() ? peer_events_ : it->second.events;
  if (it == lan_controllers_.end() && id.rfind("lan/", 0) == 0) return -1;
  MiniRtcPeerPtr* peer =
      it == lan_controllers_.end() ? peer_ : it->second.session->peer;
  if (!peer || !events || !events->DataAllowed()) return -1;
  auto callback = events->EnterCallback();
  if (!callback) return -1;
  const auto wire_id = events->WireId(id);
  lock.unlock();
  return operation(peer, wire_id);
}
int GuiRuntime::SendControllerData(const std::string& id, const char* data,
                                   size_t size, const char* label) {
  return WithController(id, [&](MiniRtcPeerPtr* peer, const std::string& wire) {
    return PeerSendReliableDataFrameToPeer(peer, data, size, label, wire.data(),
                                       wire.size());
  });
}
std::vector<std::string> GuiRuntime::ConnectedControllers() {
  std::vector<std::string> ids;
  std::shared_lock lock(connection_status_mutex_);
  ids.reserve(connection_status_.size());
  for (const auto& [id, status] : connection_status_)
    if (status == MiniRtcConnectionStatus::MiniRtcConnectionConnected) ids.push_back(id);
  return ids;
}
void GuiRuntime::BeginShutdown() {
  if (stopping_) return;
  stopping_ = true;
  shutdown_report_at_ =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  if (lan_) lan_->Stop();
  CloseAllRemoteSessions();
  RestoreHostDisplayResolutions(true);
}
bool GuiRuntime::ShutdownDrained() {
  TickLan();
  HandleSessionCleanup();
  const bool drained =
      (!lan_ || lan_->Quiescent()) && !connection_peer_cleanup_.valid() &&
      session_cleanup_tasks_.empty() && controller_cleanup_tasks_.empty();
  if (drained) RestoreHostDisplayResolutions(true);
  if (!drained && std::chrono::steady_clock::now() >= shutdown_report_at_) {
    LOG_WARN(
        "Shutdown waiting: LAN [{}], cloud peer={}, viewers={}, controllers={}",
        lan_ ? lan_->PendingWork() : "none", connection_peer_cleanup_.valid(),
        session_cleanup_tasks_.size(), controller_cleanup_tasks_.size());
    shutdown_report_at_ =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
  }
  return drained;
}
}  // namespace crossdesk
