#ifndef CROSSDESK_GUI_CLIPBOARD_FILES_H_
#define CROSSDESK_GUI_CLIPBOARD_FILES_H_

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include <minirtc.h>

#include "clipboard.h"
#include "file_transfer.h"

namespace crossdesk {

class GuiRuntime;
class PeerEventHandler;

namespace clipboard_files {
// Separate streams keep clipboard files out of the user-facing file transfer
// window and away from older peers that do not know this feature.
inline constexpr char kControlStream[] = "clipboard_ctrl";
inline constexpr char kFileStream[] = "clipboard_file";
inline constexpr char kFeedbackStream[] = "clipboard_file_ack";
// Only the manifest travels at copy time, so the limits are just sanity ones.
inline constexpr size_t kMaxFiles = 20000;
inline constexpr uint64_t kMaxFileBytes = 4ull * 1024 * 1024 * 1024 * 1024;
inline constexpr uint64_t kMaxTotalBytes = 16ull * 1024 * 1024 * 1024 * 1024;
// A copied folder tree needs many rows; keep every control frame small enough
// for one reliable MiniRTC message and split the manifest across frames.
inline constexpr size_t kManifestChunk = 128;
// ...and stay below the fragmentation window even with long paths.
inline constexpr size_t kManifestChunkBytes = 24 * 1024;
// Windows describes each pasted file with a 260 character name, so a relative
// path has to fit; UTF-8 never takes fewer bytes than UTF-16 units.
inline constexpr size_t kMaxRelBytes = 240;
// Data frames match the file transfer chunk that MiniRTC already handles.
inline constexpr size_t kChunkBytes = 64 * 1024;
// How far the sender may run ahead of what the shell has consumed. This is the
// only buffer the paste needs, so a 100 GB file costs 8 MB of memory.
inline constexpr uint64_t kWindowBytes = 8ull * 1024 * 1024;
// Tell the sender how much room is free again at this granularity.
inline constexpr uint64_t kAckBytes = 1024ull * 1024;
// A paste that stops making progress is a dead peer, not a slow disk.
inline constexpr int kStallSeconds = 45;
// The copying side forgets an offer this long after the copy happened.
inline constexpr int kOfferIdleMinutes = 10;
}  // namespace clipboard_files

// Copies files and whole folders between two computers through the clipboard.
//
// Nothing is transferred when the user copies: only the list of names travels.
// When the other side pastes, Explorer asks for one file at a time and each
// read is pulled from this machine on demand, so copying is instant, folders
// keep their layout and no temporary copy is written to either disk.
class ClipboardFiles {
 public:
  explicit ClipboardFiles(GuiRuntime& owner);
  ~ClipboardFiles();

  void Shutdown();
  // UI thread: release finished transfers and drop clipboard state that no
  // longer applies.
  void Poll();
  // UI thread: the local clipboard now holds these paths (files or folders).
  void OfferLocalFiles(const std::vector<std::string>& paths);
  void HandleControl(const char* data, size_t size, PeerEventHandler* handler,
                     const std::string& remote);
  void HandleData(const char* data, size_t size, PeerEventHandler* handler,
                  const std::string& remote);
  void HandleFeedback(const char* data, size_t size, PeerEventHandler* handler,
                      const std::string& remote);
  void Cancel(PeerEventHandler* handler, const std::string& remote = {});

 private:
  struct Item {
    uint32_t id = 0;
    // Path relative to what was copied, always '/'-separated and non-empty:
    // a loose file is "photo.jpg", a folder copy is "Holiday/day1/a.jpg".
    std::string rel;
    uint64_t size = 0;
    int64_t mtime = 0;
    bool directory = false;
    // Only filled on the side that copied the files.
    std::filesystem::path path;
  };
  // Files this machine copied, waiting for the peer to paste them.
  struct Offer {
    uint32_t batch = 0;
    std::string remote;
    std::shared_ptr<PeerEventHandler> events;
    std::vector<Item> items;
    std::vector<std::string> dirs;
    std::chrono::steady_clock::time_point at{};
  };
  // One file currently being served to a pasting peer.
  struct Pull {
    uint32_t batch = 0;
    uint32_t id = 0;
    // Bumped whenever the shell seeks, so late chunks can be dropped.
    uint32_t epoch = 0;
    std::string remote;
    std::shared_ptr<PeerEventHandler> events;
    std::filesystem::path path;
    uint64_t size = 0;
    uint64_t sent = 0;
    uint64_t acked = 0;
    std::atomic<bool> cancelled{false};
    std::mutex sync;
    std::condition_variable cv;
    std::thread thread;
    std::atomic<bool> finished{false};
  };
  // One file currently being fetched for a local paste.
  struct Stream {
    uint32_t batch = 0;
    uint32_t id = 0;
    uint32_t epoch = 0;
    uint64_t size = 0;
    // buf[head..] holds bytes [base + head, base + buf.size()).
    std::string buf;
    uint64_t base = 0;
    size_t head = 0;
    uint64_t acked = 0;
    bool failed = false;
    std::chrono::steady_clock::time_point progress{};
  };
  // A folder copy arrives as several manifest frames; collect them first.
  struct Draft {
    uint32_t batch = 0;
    uint32_t next = 0;
    std::vector<Item> items;
    std::vector<std::string> dirs;
  };

  struct PeerRef {
    MiniRtcPeerPtr* peer = nullptr;
    std::shared_ptr<PeerEventHandler> events;
    std::string wire;
    explicit operator bool() const { return peer && events; }
  };
  PeerRef Resolve(const std::string& remote);
  bool SendTo(const PeerRef& target, const std::string& frame, const char* label);
  bool SendControl(const std::string& remote, const std::string& frame);
  bool SendManifest(const PeerRef& target, const Offer& offer);
  void CollectTree(const std::filesystem::path& root, std::vector<Item>* items,
                   std::vector<std::string>* dirs,
                   std::unordered_set<std::string>* seen_dirs, uint64_t* total);
  std::vector<std::string> Targets();

  // Serving side: answer a paste request from the peer.
  void StartPull(const std::shared_ptr<Offer>& offer, const Item& item,
                 uint64_t offset, uint32_t epoch, const std::string& remote,
                 const std::shared_ptr<PeerEventHandler>& events);
  void RunPull(std::shared_ptr<Pull> pull);
  void StopPull(const std::string& remote, uint32_t id, bool all_for_remote);
  void SendPullFailure(const PeerRef& target, uint32_t batch, uint32_t id);

  // Pasting side: feed Explorer's file streams from the peer.
  int64_t ReadVirtual(size_t index, uint64_t offset, void* buffer,
                      size_t capacity);
  void CloseVirtual(size_t index);
  void SendOpen(const std::string& remote, uint32_t batch, uint32_t id,
                uint32_t epoch, uint64_t offset);
  void SendAck(const std::string& remote, uint32_t batch, uint32_t id,
               uint64_t offset);
  void SendClose(const std::string& remote, uint32_t batch, uint32_t id);
  void Publish(std::shared_ptr<Offer> offer);
  void ReleasePublished();

  static std::string Key(const std::vector<Item>& items);

  GuiRuntime& owner_;
  // Copying side.
  std::mutex mutex_;
  std::map<std::string, std::shared_ptr<Offer>> offers_;
  std::map<std::pair<std::string, uint32_t>, std::shared_ptr<Pull>> pulls_;
  std::map<std::string, Draft> drafts_;
  std::string last_offer_key_;
  std::atomic<uint32_t> next_batch_{1};
  // Pasting side.
  std::mutex paste_mutex_;
  std::condition_variable paste_cv_;
  std::shared_ptr<Offer> published_;
  std::map<size_t, Stream> streams_;
  std::map<std::pair<uint32_t, uint32_t>, size_t> stream_index_;
  std::chrono::steady_clock::time_point published_at_{};
  // Consecutive checks that found the clipboard taken over by someone else.
  int missing_checks_ = 0;
  std::atomic<uint32_t> next_epoch_{1};
  // Shared with the clipboard callbacks, which may outlive this object.
  std::shared_ptr<std::atomic<bool>> alive_;
  std::atomic<bool> stopping_{false};
};

}  // namespace crossdesk

#endif  // CROSSDESK_GUI_CLIPBOARD_FILES_H_
