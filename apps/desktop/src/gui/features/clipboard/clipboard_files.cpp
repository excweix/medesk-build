#include "features/clipboard/clipboard_files.h"

#include <algorithm>
#include <cstring>
#include <ctime>
#include <fstream>
#include <set>
#include <shared_mutex>
#include <system_error>

#include <nlohmann/json.hpp>

#include "filesystem_utf8.h"
#include "rd_log.h"
#include "runtime/gui_runtime.h"

namespace crossdesk {
namespace {

using Json = nlohmann::json;

constexpr char kType[] = "clipboard_files";
// Every data frame is a fixed header followed by the payload:
// "MCF1" | batch | id | epoch | bytes | offset, all little endian.
constexpr size_t kChunkHeader = 4 + 4 + 4 + 4 + 4 + 8;

std::string Utf8Of(const std::filesystem::path& path) {
  const auto text = path.u8string();
  return std::string(text.begin(), text.end());
}

std::string Utf8Name(const std::filesystem::path& path) {
  return Utf8Of(path.filename());
}

void Put32(std::string* out, uint32_t value) {
  out->push_back(static_cast<char>(value & 0xFF));
  out->push_back(static_cast<char>((value >> 8) & 0xFF));
  out->push_back(static_cast<char>((value >> 16) & 0xFF));
  out->push_back(static_cast<char>((value >> 24) & 0xFF));
}

void Put64(std::string* out, uint64_t value) {
  for (int index = 0; index < 8; ++index)
    out->push_back(static_cast<char>((value >> (index * 8)) & 0xFF));
}

uint32_t Get32(const char* data) {
  return static_cast<uint32_t>(static_cast<unsigned char>(data[0])) |
         static_cast<uint32_t>(static_cast<unsigned char>(data[1])) << 8 |
         static_cast<uint32_t>(static_cast<unsigned char>(data[2])) << 16 |
         static_cast<uint32_t>(static_cast<unsigned char>(data[3])) << 24;
}

uint64_t Get64(const char* data) {
  uint64_t value = 0;
  for (int index = 7; index >= 0; --index)
    value = (value << 8) | static_cast<unsigned char>(data[index]);
  return value;
}

// Wire-supplied relative paths must never escape the folder being pasted.
bool SafeRel(const std::string& raw, std::string* out) {
  if (raw.empty() || raw.size() > clipboard_files::kMaxRelBytes) return false;
  std::string result;
  size_t depth = 0;
  size_t start = 0;
  for (;;) {
    const auto slash = raw.find('/', start);
    const auto stop = slash == std::string::npos ? raw.size() : slash;
    std::string part = raw.substr(start, stop - start);
    if (part.empty() || part == "." || part == ".." || part.size() > 120)
      return false;
    for (const char ch : part) {
      const auto byte = static_cast<unsigned char>(ch);
      if (byte < 32 || ch == '\\' || ch == ':' || ch == '*' || ch == '?' ||
          ch == '"' || ch == '<' || ch == '>' || ch == '|')
        return false;
    }
    while (!part.empty() && (part.back() == '.' || part.back() == ' '))
      part.pop_back();
    if (part.empty()) return false;
    if (++depth > 32) return false;
    if (!result.empty()) result.push_back('/');
    result += part;
    if (slash == std::string::npos) break;
    start = slash + 1;
  }
  *out = result;
  return true;
}

std::string ToWirePath(const std::filesystem::path& path) {
  auto text = Utf8Of(path);
  std::replace(text.begin(), text.end(), '\\', '/');
  return text;
}

// file_time_type has its own epoch, so translate through a pair of "now"s
// instead of relying on clock_cast (not available everywhere we build).
int64_t FileTimeToUnix(std::filesystem::file_time_type stamp) {
  using namespace std::chrono;
  const auto system = time_point_cast<system_clock::duration>(
      stamp - std::filesystem::file_time_type::clock::now() +
      system_clock::now());
  return duration_cast<seconds>(system.time_since_epoch()).count();
}

}  // namespace

ClipboardFiles::ClipboardFiles(GuiRuntime& owner)
    : owner_(owner), alive_(std::make_shared<std::atomic<bool>>(true)) {}

ClipboardFiles::~ClipboardFiles() { Shutdown(); }

void ClipboardFiles::Shutdown() {
  if (stopping_.load()) return;
  stopping_.store(true);
  if (alive_) alive_->store(false);
  std::vector<std::shared_ptr<Pull>> pulls;
  {
    std::lock_guard lock(mutex_);
    for (auto& [_, pull] : pulls_) pulls.push_back(pull);
    pulls_.clear();
    offers_.clear();
    drafts_.clear();
  }
  for (auto& pull : pulls) {
    {
      std::lock_guard lock(pull->sync);
      pull->cancelled = true;
    }
    pull->cv.notify_all();
  }
  for (auto& pull : pulls)
    if (pull->thread.joinable()) pull->thread.join();
  {
    std::lock_guard lock(paste_mutex_);
    published_.reset();
    streams_.clear();
    stream_index_.clear();
  }
  paste_cv_.notify_all();
  Clipboard::ClearVirtualFiles();
}

void ClipboardFiles::Poll() {
  std::vector<std::shared_ptr<Pull>> finished;
  {
    std::lock_guard lock(mutex_);
    for (auto it = pulls_.begin(); it != pulls_.end();) {
      if (it->second->finished.load()) {
        finished.push_back(it->second);
        it = pulls_.erase(it);
      } else {
        ++it;
      }
    }
    const auto now = std::chrono::steady_clock::now();
    for (auto it = offers_.begin(); it != offers_.end();) {
      if (now - it->second->at >
          std::chrono::minutes(clipboard_files::kOfferIdleMinutes))
        it = offers_.erase(it);
      else
        ++it;
    }
  }
  for (auto& pull : finished) {
    {
      std::lock_guard lock(pull->sync);
      pull->cancelled = true;
    }
    pull->cv.notify_all();
    if (pull->thread.joinable()) pull->thread.join();
  }

  bool replaced = false;
  {
    std::lock_guard lock(paste_mutex_);
    // The publish happens on the clipboard thread, so give it a moment before
    // treating a missing marker as "the user copied something else". A single
    // miss can also mean the clipboard was briefly locked by another program.
    if (published_ && std::chrono::steady_clock::now() - published_at_ >
                          std::chrono::seconds(5)) {
      if (Clipboard::HasVirtualFiles()) {
        missing_checks_ = 0;
      } else if (++missing_checks_ >= 3) {
        missing_checks_ = 0;
        replaced = true;
      }
    }
  }
  if (replaced) ReleasePublished();
}

ClipboardFiles::PeerRef ClipboardFiles::Resolve(const std::string& remote) {
  PeerRef ref;
  const auto props = owner_.FindRemoteSession(remote);
  if (props) {
    std::shared_lock lock(owner_.remote_sessions_mutex_);
    if (props->closing_) return {};
    ref.peer = props->peer_;
    ref.events = props->peer_events_;
    if (ref.events) ref.wire = ref.events->WireId(remote);
    return ref;
  }
  ref.events = owner_.ControllerEvents(remote);
  if (!ref.events) return {};
  ref.peer = ref.events->IsDirect() ? ref.events->DirectPeer() : owner_.peer_;
  ref.wire = ref.events->WireId(remote);
  return ref;
}

bool ClipboardFiles::SendTo(const PeerRef& target, const std::string& frame,
                            const char* label) {
  if (!target || frame.empty()) return false;
  auto callback = target.events->EnterCallback();
  if (!callback || !target.events->DataAllowed()) return false;
  return PeerSendReliableDataFrameToPeer(target.peer, frame.data(), frame.size(),
                                         label, target.wire.data(),
                                         target.wire.size()) == 0;
}

bool ClipboardFiles::SendControl(const std::string& remote,
                                 const std::string& frame) {
  auto ref = Resolve(remote);
  if (!ref) return false;
  return SendTo(ref, frame, clipboard_files::kControlStream);
}

std::vector<std::string> ClipboardFiles::Targets() {
  std::vector<std::string> targets;
  {
    std::shared_lock lock(owner_.remote_sessions_mutex_);
    for (const auto& [id, props] : owner_.remote_sessions_) {
      if (!props || props->closing_ || !props->peer_) continue;
      if (!props->connection_established_ || !props->clipboard_allowed_.load())
        continue;
      targets.push_back(id);
    }
  }
  for (const auto& id : owner_.ConnectedControllers()) targets.push_back(id);
  std::sort(targets.begin(), targets.end());
  targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
  return targets;
}

std::string ClipboardFiles::Key(const std::vector<Item>& items) {
  std::vector<std::string> parts;
  parts.reserve(items.size());
  for (const auto& item : items)
    parts.push_back(item.rel + "|" + std::to_string(item.size));
  std::sort(parts.begin(), parts.end());
  std::string key;
  for (const auto& part : parts) {
    key += part;
    key.push_back('\n');
  }
  return key;
}

void ClipboardFiles::CollectTree(const std::filesystem::path& root,
                                 std::vector<Item>* items,
                                 std::vector<std::string>* dirs,
                                 std::unordered_set<std::string>* seen_dirs,
                                 uint64_t* total) {
  const auto root_name = Utf8Name(root);
  if (root_name.empty()) return;
  if (seen_dirs->insert(root_name).second) dirs->push_back(root_name);

  std::error_code ec;
  std::filesystem::recursive_directory_iterator it(
      root, std::filesystem::directory_options::skip_permission_denied, ec);
  if (ec) return;
  const std::filesystem::recursive_directory_iterator end;
  for (; it != end; it.increment(ec)) {
    if (ec) {
      ec.clear();
      continue;
    }
    if (items->size() >= clipboard_files::kMaxFiles) {
      LOG_WARN("Clipboard copy truncated at {} files", clipboard_files::kMaxFiles);
      return;
    }
    if (*total >= clipboard_files::kMaxTotalBytes) {
      LOG_WARN("Clipboard copy truncated at {} bytes",
               clipboard_files::kMaxTotalBytes);
      return;
    }
    const auto& entry_path = it->path();
    // Symlinks can point anywhere or loop; the copy is skipped, not followed.
    if (it->is_symlink(ec)) {
      ec.clear();
      if (it->is_directory(ec)) it.disable_recursion_pending();
      ec.clear();
      continue;
    }
    const auto relative = std::filesystem::relative(entry_path, root, ec);
    if (ec) {
      ec.clear();
      continue;
    }
    auto rel = root_name + "/" + ToWirePath(relative);
    if (rel.size() > clipboard_files::kMaxRelBytes) continue;
    if (it->is_directory(ec)) {
      if (seen_dirs->insert(rel).second) dirs->push_back(std::move(rel));
      ec.clear();
      continue;
    }
    if (!it->is_regular_file(ec)) {
      ec.clear();
      continue;
    }
    const auto size = std::filesystem::file_size(entry_path, ec);
    if (ec || size > clipboard_files::kMaxFileBytes) {
      ec.clear();
      continue;
    }
    if (*total + size > clipboard_files::kMaxTotalBytes) return;
    std::error_code time_ec;
    const auto stamp = std::filesystem::last_write_time(entry_path, time_ec);
    Item item;
    item.id = file_transfer::Session::NextFileId();
    item.rel = std::move(rel);
    item.size = size;
    item.mtime = time_ec ? 0 : FileTimeToUnix(stamp);
    item.path = entry_path;
    items->push_back(std::move(item));
    *total += size;
  }
}

void ClipboardFiles::OfferLocalFiles(const std::vector<std::string>& paths) {
  if (stopping_.load() || paths.empty()) return;
  // A new local copy always replaces whatever this machine was offering.
  ReleasePublished();

  std::vector<Item> items;
  std::vector<std::string> dirs;
  std::unordered_set<std::string> seen_dirs;
  uint64_t total = 0;
  for (const auto& raw : paths) {
    if (items.size() >= clipboard_files::kMaxFiles) break;
    if (total >= clipboard_files::kMaxTotalBytes) break;
    if (raw.empty()) continue;
    const auto path = PathFromUtf8(raw);
    std::error_code ec;
    if (std::filesystem::is_directory(path, ec)) {
      CollectTree(path, &items, &dirs, &seen_dirs, &total);
      continue;
    }
    if (!std::filesystem::is_regular_file(path, ec)) continue;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size > clipboard_files::kMaxFileBytes) continue;
    const auto name = Utf8Name(path);
    if (name.empty()) continue;
    if (total + size > clipboard_files::kMaxTotalBytes) break;
    std::error_code time_ec;
    const auto stamp = std::filesystem::last_write_time(path, time_ec);
    Item item;
    item.id = file_transfer::Session::NextFileId();
    item.rel = name;
    item.size = size;
    item.mtime = time_ec ? 0 : FileTimeToUnix(stamp);
    item.path = path;
    items.push_back(std::move(item));
    total += size;
  }
  if (items.empty()) return;

  const auto key = Key(items);
  {
    std::lock_guard lock(mutex_);
    // Repeated clipboard notifications must not resend the same local copy.
    if (key == last_offer_key_) return;
    last_offer_key_ = key;
  }

  for (const auto& remote : Targets()) {
    auto ref = Resolve(remote);
    if (!ref) continue;
    auto offer = std::make_shared<Offer>();
    offer->batch = next_batch_.fetch_add(1);
    offer->remote = remote;
    offer->events = ref.events;
    offer->items = items;
    offer->dirs = dirs;
    offer->at = std::chrono::steady_clock::now();
    {
      std::lock_guard lock(mutex_);
      offers_[remote] = offer;
    }
    if (!SendManifest(ref, *offer)) {
      std::lock_guard lock(mutex_);
      const auto it = offers_.find(remote);
      if (it != offers_.end() && it->second == offer) offers_.erase(it);
    }
  }
}

// One folder copy can exceed a single control frame, so the manifest is sent
// as consecutive chunks: seq 0 starts a new draft, `last` closes it.
bool ClipboardFiles::SendManifest(const PeerRef& target, const Offer& offer) {
  std::vector<Json> chunks;
  Json rows = Json::array();
  size_t bytes = 0;
  for (const auto& item : offer.items) {
    rows.push_back(Json::array({item.id, item.rel, item.size, item.mtime}));
    bytes += item.rel.size() + 48;
    if (rows.size() >= clipboard_files::kManifestChunk ||
        bytes >= clipboard_files::kManifestChunkBytes) {
      chunks.push_back(std::move(rows));
      rows = Json::array();
      bytes = 0;
    }
  }
  if (!rows.empty()) chunks.push_back(std::move(rows));
  if (chunks.empty()) return false;
  for (size_t index = 0; index < chunks.size(); ++index) {
    Json frame{{"type", kType},
               {"op", "offer"},
               {"batch", offer.batch},
               {"seq", static_cast<uint32_t>(index)},
               {"last", index + 1 == chunks.size()},
               {"f", std::move(chunks[index])}};
    if (index == 0) frame["d"] = offer.dirs;
    if (!SendTo(target,
                frame.dump(-1, ' ', false, Json::error_handler_t::replace),
                clipboard_files::kControlStream))
      return false;
  }
  return true;
}

void ClipboardFiles::HandleControl(const char* data, size_t size,
                                   PeerEventHandler* handler,
                                   const std::string& remote) {
  if (!data || size < 2 || size > 1024 * 1024) return;
  const auto message = Json::parse(data, data + size, nullptr, false);
  if (!message.is_object() || message.value("type", Json{}) != kType) return;
  const auto op = message.value("op", std::string{});
  const auto batch = message.value("batch", 0u);

  if (op == "fail") {
    const auto id = message.value("id", 0u);
    std::lock_guard lock(paste_mutex_);
    const auto index = stream_index_.find({batch, id});
    if (index == stream_index_.end()) return;
    const auto found = streams_.find(index->second);
    if (found == streams_.end()) return;
    found->second.failed = true;
    paste_cv_.notify_all();
    return;
  }

  if (op == "open" || op == "close" || op == "cancel") {
    const auto props = owner_.FindRemoteSession(remote);
    auto events = props ? props->peer_events_ : owner_.ControllerEvents(remote);
    if (!events || events.get() != handler) return;
    if (op == "open") {
      const auto id = message.value("id", 0u);
      const auto epoch = message.value("epoch", 0u);
      const auto offset = message.value("off", 0ull);
      std::shared_ptr<Offer> offer;
      {
        std::lock_guard lock(mutex_);
        const auto it = offers_.find(remote);
        if (it == offers_.end() || it->second->batch != batch) return;
        offer = it->second;
      }
      const Item* wanted = nullptr;
      for (const auto& item : offer->items)
        if (item.id == id) {
          wanted = &item;
          break;
        }
      if (!wanted || wanted->size == 0 || offset >= wanted->size) return;
      StartPull(offer, *wanted, offset, epoch, remote, events);
      return;
    }
    if (op == "close") {
      StopPull(remote, message.value("id", 0u), false);
      return;
    }
    {
      std::lock_guard lock(mutex_);
      const auto it = offers_.find(remote);
      if (it != offers_.end() && it->second->batch == batch) offers_.erase(it);
      // The peer moved on; copying the same files again must offer them again.
      last_offer_key_.clear();
    }
    StopPull(remote, 0, true);
    return;
  }

  if (op != "offer") return;

  const auto props = owner_.FindRemoteSession(remote);
  auto events = props ? props->peer_events_ : owner_.ControllerEvents(remote);
  if (!events || events.get() != handler || !events->DataAllowed()) return;
  if (props && (!props->connection_established_ || props->closing_ ||
                !props->clipboard_allowed_.load()))
    return;
  if (!props && !owner_.IsAuthorizedController(remote)) return;
  if (owner_.unattended_host_) return;

  // Collect the manifest first: a copied folder spans several frames.
  std::vector<Item> items;
  std::vector<std::string> dirs;
  {
    std::lock_guard lock(mutex_);
    auto& draft = drafts_[remote];
    const auto seq = message.value("seq", 0u);
    if (seq == 0) {
      draft = Draft{};
      draft.batch = batch;
    } else if (draft.batch != batch || seq != draft.next) {
      drafts_.erase(remote);
      return;
    }
    draft.next = seq + 1;

    if (message.contains("f") && message["f"].is_array()) {
      for (const auto& row : message["f"]) {
        if (!row.is_array() || row.size() < 3 || !row[0].is_number_unsigned() ||
            !row[1].is_string() || !row[2].is_number_unsigned()) {
          drafts_.erase(remote);
          return;
        }
        Item item;
        std::string rel;
        item.id = row[0].get<uint32_t>();
        item.size = row[2].get<uint64_t>();
        if (row.size() > 3 && row[3].is_number_integer())
          item.mtime = row[3].get<int64_t>();
        if (!item.id || !SafeRel(row[1].get<std::string>(), &rel) ||
            item.size > clipboard_files::kMaxFileBytes) {
          drafts_.erase(remote);
          return;
        }
        item.rel = std::move(rel);
        draft.items.push_back(std::move(item));
      }
    }
    if (message.contains("d") && message["d"].is_array() && !message["d"].empty()) {
      if (message["d"].size() > clipboard_files::kMaxFiles * 4) {
        drafts_.erase(remote);
        return;
      }
      for (const auto& row : message["d"]) {
        std::string rel;
        if (!row.is_string() || !SafeRel(row.get<std::string>(), &rel)) {
          drafts_.erase(remote);
          return;
        }
        draft.dirs.push_back(std::move(rel));
      }
    }
    if (draft.items.size() > clipboard_files::kMaxFiles) {
      drafts_.erase(remote);
      return;
    }
    if (!message.value("last", true)) return;

    items = std::move(draft.items);
    dirs = std::move(draft.dirs);
    drafts_.erase(remote);
  }
  if (items.empty()) return;

  uint64_t total = 0;
  for (const auto& item : items) total += item.size;
  if (total > clipboard_files::kMaxTotalBytes) return;

  // Explorer needs the parents before their children, so list folders first.
  std::sort(dirs.begin(), dirs.end(), [](const std::string& left,
                                         const std::string& right) {
    if (left.size() != right.size()) return left.size() < right.size();
    return left < right;
  });
  dirs.erase(std::unique(dirs.begin(), dirs.end()), dirs.end());

  auto offer = std::make_shared<Offer>();
  offer->batch = batch;
  offer->remote = remote;
  offer->events = events;
  offer->at = std::chrono::steady_clock::now();
  offer->dirs = dirs;
  offer->items.reserve(dirs.size() + items.size());
  const auto now = std::time(nullptr);
  for (const auto& dir : dirs) {
    Item item;
    item.rel = dir;
    item.directory = true;
    item.mtime = now;
    offer->items.push_back(std::move(item));
  }
  for (auto& file : items) {
    if (file.mtime <= 0) file.mtime = now;
    offer->items.push_back(std::move(file));
  }
  Publish(std::move(offer));
}

void ClipboardFiles::StartPull(const std::shared_ptr<Offer>& offer,
                               const Item& item, uint64_t offset,
                               uint32_t epoch, const std::string& remote,
                               const std::shared_ptr<PeerEventHandler>& events) {
  StopPull(remote, item.id, false);
  auto pull = std::make_shared<Pull>();
  pull->batch = offer->batch;
  pull->id = item.id;
  pull->epoch = epoch;
  pull->remote = remote;
  pull->events = events;
  pull->path = item.path;
  pull->size = item.size;
  pull->sent = offset;
  pull->acked = offset;
  {
    std::lock_guard lock(mutex_);
    pulls_[{remote, item.id}] = pull;
  }
  pull->thread = std::thread([this, pull] { RunPull(pull); });
}

void ClipboardFiles::RunPull(std::shared_ptr<Pull> pull) {
  // Reported on every exit path so Poll() can reap the thread.
  struct Finish {
    explicit Finish(std::shared_ptr<Pull> value) : pull(std::move(value)) {}
    ~Finish() { pull->finished.store(true); }
    std::shared_ptr<Pull> pull;
  } finish{pull};

  std::ifstream file(pull->path, std::ios::binary);
  if (!file) {
    LOG_WARN("Clipboard file disappeared before it was pasted: {}",
             Utf8Of(pull->path));
    auto ref = Resolve(pull->remote);
    if (ref) SendPullFailure(ref, pull->batch, pull->id);
    return;
  }
  file.seekg(static_cast<std::streamoff>(pull->sent), std::ios::beg);
  if (!file) {
    auto ref = Resolve(pull->remote);
    if (ref) SendPullFailure(ref, pull->batch, pull->id);
    return;
  }

  std::vector<char> chunk(clipboard_files::kChunkBytes);
  uint64_t position = pull->sent;
  while (position < pull->size) {
    if (pull->cancelled || stopping_.load()) return;
    {
      std::unique_lock lock(pull->sync);
      const bool room = pull->cv.wait_for(lock, std::chrono::seconds(30), [&] {
        return pull->cancelled || stopping_.load() ||
               pull->sent - pull->acked <= clipboard_files::kWindowBytes;
      });
      if (pull->cancelled || stopping_.load()) return;
      if (!room) {
        LOG_WARN("Paste stalled on the other computer: {}",
                 Utf8Of(pull->path));
        return;
      }
    }

    const auto want = static_cast<size_t>(std::min<uint64_t>(
        clipboard_files::kChunkBytes, pull->size - position));
    file.read(chunk.data(), static_cast<std::streamsize>(want));
    const auto got = static_cast<size_t>(file.gcount());
    if (got == 0) {
      LOG_WARN("Clipboard file shrank while it was being pasted: {}",
               Utf8Of(pull->path));
      auto ref = Resolve(pull->remote);
      if (ref) SendPullFailure(ref, pull->batch, pull->id);
      return;
    }

    std::string frame;
    frame.reserve(kChunkHeader + got);
    frame.append("MCF1", 4);
    Put32(&frame, pull->batch);
    Put32(&frame, pull->id);
    Put32(&frame, pull->epoch);
    Put32(&frame, static_cast<uint32_t>(got));
    Put64(&frame, position);
    frame.append(chunk.data(), got);

    int waited_ms = 0;
    for (;;) {
      if (pull->cancelled || stopping_.load()) return;
      auto ref = Resolve(pull->remote);
      if (!ref || ref.events != pull->events) return;
      if (SendTo(ref, frame, clipboard_files::kFileStream)) break;
      if (!ref.events->IsActive() || !ref.events->DataAllowed()) return;
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      waited_ms += 2;
      if (waited_ms > 15000) {
        LOG_WARN("Paste peer stopped accepting data: {}", pull->remote);
        return;
      }
    }
    position += got;
    {
      std::lock_guard lock(pull->sync);
      pull->sent = position;
    }
  }
}

void ClipboardFiles::StopPull(const std::string& remote, uint32_t id,
                              bool all_for_remote) {
  std::lock_guard lock(mutex_);
  for (auto it = pulls_.begin(); it != pulls_.end();) {
    const bool match = all_for_remote ? it->first.first == remote
                                      : it->first.first == remote &&
                                            it->first.second == id;
    if (!match) {
      ++it;
      continue;
    }
    {
      std::lock_guard pull_lock(it->second->sync);
      it->second->cancelled = true;
    }
    it->second->cv.notify_all();
    it = pulls_.erase(it);
  }
}

void ClipboardFiles::SendPullFailure(const PeerRef& target, uint32_t batch,
                                     uint32_t id) {
  Json frame{{"type", kType}, {"op", "fail"}, {"batch", batch}, {"id", id}};
  SendTo(target, frame.dump(), clipboard_files::kControlStream);
}

void ClipboardFiles::HandleFeedback(const char* data, size_t size,
                                    PeerEventHandler* handler,
                                    const std::string& remote) {
  (void)handler;
  if (!data || size < 2 || size > 64 * 1024) return;
  const auto message = Json::parse(data, data + size, nullptr, false);
  if (!message.is_object() || message.value("type", Json{}) != kType) return;
  if (message.value("op", std::string{}) != "ack") return;
  const auto batch = message.value("batch", 0u);
  const auto id = message.value("id", 0u);
  const auto offset = message.value("off", 0ull);
  std::shared_ptr<Pull> pull;
  {
    std::lock_guard lock(mutex_);
    const auto it = pulls_.find({remote, id});
    if (it == pulls_.end() || it->second->batch != batch) return;
    pull = it->second;
  }
  {
    std::lock_guard lock(pull->sync);
    if (offset > pull->acked) pull->acked = offset;
  }
  pull->cv.notify_all();
}

void ClipboardFiles::HandleData(const char* data, size_t size,
                                PeerEventHandler* handler,
                                const std::string& remote) {
  (void)remote;
  if (!data || size <= kChunkHeader || size > kChunkHeader + 1024 * 1024) return;
  if (std::memcmp(data, "MCF1", 4) != 0) return;
  const auto batch = Get32(data + 4);
  const auto id = Get32(data + 8);
  const auto epoch = Get32(data + 12);
  const auto bytes = Get32(data + 16);
  const auto offset = Get64(data + 20);
  if (bytes + kChunkHeader != size) return;

  std::lock_guard lock(paste_mutex_);
  if (!published_ || published_->batch != batch) return;
  if (!published_->events || published_->events.get() != handler) return;
  const auto index = stream_index_.find({batch, id});
  if (index == stream_index_.end()) return;
  const auto found = streams_.find(index->second);
  if (found == streams_.end()) return;
  auto& stream = found->second;
  // Chunks from an abandoned seek are simply dropped.
  if (stream.failed || stream.epoch != epoch) return;

  const uint64_t end = stream.base + stream.buf.size();
  const uint64_t consumed = stream.base + stream.head;
  if (offset + bytes <= consumed) return;  // already read: duplicate
  if (offset > end) {
    // A chunk arrived out of order; the paste cannot continue reliably.
    stream.failed = true;
    paste_cv_.notify_all();
    return;
  }
  std::string tail(data + kChunkHeader, bytes);
  if (offset < end) tail.erase(0, static_cast<size_t>(end - offset));
  stream.buf += tail;
  stream.progress = std::chrono::steady_clock::now();
  paste_cv_.notify_all();
}

int64_t ClipboardFiles::ReadVirtual(size_t index, uint64_t offset, void* buffer,
                                    size_t capacity) {
  if (!buffer || capacity == 0) return 0;

  std::string remote;
  uint32_t batch = 0;
  uint32_t id = 0;
  uint64_t size = 0;
  {
    std::lock_guard lock(paste_mutex_);
    if (!published_ || index >= published_->items.size()) return -1;
    const auto& item = published_->items[index];
    if (item.directory || item.size == 0) return 0;
    if (offset >= item.size) return 0;
    remote = published_->remote;
    batch = published_->batch;
    id = item.id;
    size = item.size;
  }

  bool open = false;
  uint32_t epoch = 0;
  {
    std::lock_guard lock(paste_mutex_);
    if (!published_ || published_->batch != batch) return -1;
    auto& stream = streams_[index];
    if (stream.id != id || stream.batch != batch) {
      stream = Stream{};
      stream.id = id;
      stream.batch = batch;
      stream.size = size;
      stream.base = offset;
      stream.acked = offset;
      stream.epoch = next_epoch_.fetch_add(1);
      stream.progress = std::chrono::steady_clock::now();
      stream_index_[{batch, id}] = index;
      epoch = stream.epoch;
      open = true;
    } else {
      const uint64_t consumed = stream.base + stream.head;
      const uint64_t end = stream.base + stream.buf.size();
      if (offset < consumed || offset > end) {
        // The shell jumped inside the file; fetch again from that point.
        stream.buf.clear();
        stream.head = 0;
        stream.base = offset;
        stream.acked = offset;
        stream.failed = false;
        stream.epoch = next_epoch_.fetch_add(1);
        stream.progress = std::chrono::steady_clock::now();
        epoch = stream.epoch;
        open = true;
      }
    }
  }
  if (open) SendOpen(remote, batch, id, epoch, offset);

  for (;;) {
    std::unique_lock lock(paste_mutex_);
    const auto found = streams_.find(index);
    if (found == streams_.end()) return -1;
    auto& stream = found->second;
    if (stream.failed) return -1;
    if (std::chrono::steady_clock::now() - stream.progress >
        std::chrono::seconds(clipboard_files::kStallSeconds)) {
      stream.failed = true;
      return -1;
    }

    const uint64_t consumed = stream.base + stream.head;
    const uint64_t end = stream.base + stream.buf.size();
    if (offset < consumed) return -1;
    if (offset >= end) {
      if (end >= stream.size) return 0;  // everything arrived
      if (stopping_.load()) return -1;
      paste_cv_.wait_for(lock, std::chrono::milliseconds(300));
      continue;
    }

    const size_t skip = static_cast<size_t>(offset - consumed);
    const size_t available = static_cast<size_t>(end - offset);
    const size_t take = std::min(capacity, available);
    std::memcpy(buffer, stream.buf.data() + stream.head + skip, take);
    stream.head += skip + take;
    if (stream.head >= 1024 * 1024) {
      stream.buf.erase(0, stream.head);
      stream.base += stream.head;
      stream.head = 0;
    }
    const uint64_t moved = stream.base + stream.head;
    const bool ack = moved - stream.acked >= clipboard_files::kAckBytes;
    if (ack) stream.acked = moved;
    lock.unlock();
    if (ack) SendAck(remote, batch, id, moved);
    return static_cast<int64_t>(take);
  }
}

void ClipboardFiles::CloseVirtual(size_t index) {
  uint32_t batch = 0;
  uint32_t id = 0;
  bool found = false;
  {
    std::lock_guard lock(paste_mutex_);
    const auto it = streams_.find(index);
    if (it == streams_.end()) return;
    batch = it->second.batch;
    id = it->second.id;
    streams_.erase(it);
    stream_index_.erase({batch, id});
    found = true;
  }
  paste_cv_.notify_all();
  if (!found) return;
  std::string remote;
  {
    std::lock_guard lock(paste_mutex_);
    if (!published_ || published_->batch != batch) return;
    remote = published_->remote;
  }
  SendClose(remote, batch, id);
}

void ClipboardFiles::SendOpen(const std::string& remote, uint32_t batch,
                              uint32_t id, uint32_t epoch, uint64_t offset) {
  Json frame{{"type", kType},   {"op", "open"}, {"batch", batch},
             {"id", id},        {"epoch", epoch}, {"off", offset}};
  SendControl(remote, frame.dump());
}

void ClipboardFiles::SendAck(const std::string& remote, uint32_t batch,
                             uint32_t id, uint64_t offset) {
  Json frame{{"type", kType}, {"op", "ack"},   {"batch", batch},
             {"id", id},       {"off", offset}};
  auto ref = Resolve(remote);
  if (!ref) return;
  SendTo(ref, frame.dump(), clipboard_files::kFeedbackStream);
}

void ClipboardFiles::SendClose(const std::string& remote, uint32_t batch,
                               uint32_t id) {
  Json frame{{"type", kType}, {"op", "close"}, {"batch", batch}, {"id", id}};
  SendControl(remote, frame.dump());
}

void ClipboardFiles::Publish(std::shared_ptr<Offer> offer) {
  std::shared_ptr<Offer> previous;
  {
    std::lock_guard lock(paste_mutex_);
    previous = published_;
    published_ = offer;
    published_at_ = std::chrono::steady_clock::now();
    missing_checks_ = 0;
    streams_.clear();
    stream_index_.clear();
  }
  paste_cv_.notify_all();
  LOG_INFO("Clipboard now offers {} remote entries ({} files) from {}",
           offer->items.size(), offer->items.size() - offer->dirs.size(),
           offer->remote);

  std::vector<Clipboard::VirtualFile> files;
  files.reserve(offer->items.size());
  for (const auto& item : offer->items) {
    Clipboard::VirtualFile file;
    file.name = item.rel;
    file.size = item.size;
    file.directory = item.directory;
    file.mtime_unix = item.mtime;
    files.push_back(std::move(file));
  }
  const bool published = Clipboard::SetVirtualFiles(
      std::move(files),
      [this, alive = alive_](size_t index, uint64_t offset, void* buffer,
                             size_t capacity) -> int64_t {
        // The clipboard object can outlive this manager during shutdown.
        if (!alive->load()) return -1;
        return ReadVirtual(index, offset, buffer, capacity);
      },
      [this, alive = alive_](size_t index) {
        if (alive->load()) CloseVirtual(index);
      });
  if (!published) {
    LOG_WARN("Could not offer the remote files on the clipboard");
    std::lock_guard lock(paste_mutex_);
    if (published_ == offer) published_.reset();
    return;
  }
  if (previous && (previous->remote != offer->remote ||
                   previous->batch != offer->batch)) {
    Json frame{{"type", kType}, {"op", "cancel"}, {"batch", previous->batch}};
    SendControl(previous->remote, frame.dump());
  }
}

void ClipboardFiles::ReleasePublished() {
  std::shared_ptr<Offer> offer;
  {
    std::lock_guard lock(paste_mutex_);
    offer = published_;
    published_.reset();
    streams_.clear();
    stream_index_.clear();
  }
  paste_cv_.notify_all();
  if (!offer) return;
  Clipboard::ClearVirtualFiles();
  // Shutting down: the sessions are already going away.
  if (stopping_.load()) return;
  Json frame{{"type", kType}, {"op", "cancel"}, {"batch", offer->batch}};
  SendControl(offer->remote, frame.dump());
}

void ClipboardFiles::Cancel(PeerEventHandler* handler, const std::string& remote) {
  std::vector<std::shared_ptr<Pull>> stopped;
  {
    std::lock_guard lock(mutex_);
    for (auto it = pulls_.begin(); it != pulls_.end();) {
      if (it->second->events.get() == handler &&
          (remote.empty() || it->first.first == remote)) {
        stopped.push_back(it->second);
        it = pulls_.erase(it);
      } else {
        ++it;
      }
    }
    for (auto it = offers_.begin(); it != offers_.end();) {
      if (it->second->events.get() == handler &&
          (remote.empty() || it->first == remote))
        it = offers_.erase(it);
      else
        ++it;
    }
    if (remote.empty()) {
      drafts_.clear();
      last_offer_key_.clear();
    } else {
      drafts_.erase(remote);
    }
  }
  for (auto& pull : stopped) {
    {
      std::lock_guard lock(pull->sync);
      pull->cancelled = true;
    }
    pull->cv.notify_all();
  }

  bool mine = false;
  {
    std::lock_guard lock(paste_mutex_);
    mine = published_ && published_->events.get() == handler &&
           (remote.empty() || published_->remote == remote);
  }
  if (mine) ReleasePublished();
}

}  // namespace crossdesk
