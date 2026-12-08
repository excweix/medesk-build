// Remote files on the local clipboard.
//
// Windows lets a clipboard owner describe files it does not have on disk: a
// "file group" format lists the names, sizes and folder layout, and a stream
// per entry is only asked for when the user pastes. Explorer then writes the
// files itself and shows its normal copy dialog, so a 4 GB folder can be
// copied instantly and is fetched only if it is actually pasted.
//
// The data object must live in a single threaded apartment that keeps pumping
// messages, otherwise Explorer's calls into it would time out, so everything
// below runs on a dedicated thread that owns the clipboard.

#include <windows.h>
#include <objidl.h>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <iterator>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "clipboard.h"
#include "rd_log.h"

namespace crossdesk {
namespace {

// One shell read never needs more than this from the network at a time.
constexpr size_t kMaxReadBytes = 4 * 1024 * 1024;
// A single paste can describe many files; keep the descriptor block sane.
constexpr size_t kMaxEntries = 20000;

UINT GroupFormat() {
  static const UINT format = RegisterClipboardFormatW(L"FileGroupDescriptorW");
  return format;
}

UINT ContentsFormat() {
  static const UINT format = RegisterClipboardFormatW(L"FileContents");
  return format;
}

UINT DropEffectFormat() {
  static const UINT format = RegisterClipboardFormatW(L"Preferred DropEffect");
  return format;
}

UINT MarkerFormat() {
  static const UINT format = RegisterClipboardFormatW(L"MedeskRemoteFiles");
  return format;
}

std::wstring Widen(const std::string& utf8) {
  if (utf8.empty()) return {};
  const int size = MultiByteToWideChar(CP_UTF8, 0, utf8.data(),
                                       static_cast<int>(utf8.size()), nullptr, 0);
  if (size <= 0) return {};
  std::wstring wide(static_cast<size_t>(size), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                      wide.data(), size);
  return wide;
}

FILETIME FileTimeOf(int64_t unix_seconds) {
  // 100 ns ticks between 1601-01-01 and 1970-01-01.
  constexpr int64_t kEpochOffset = 11644473600LL;
  const int64_t seconds = unix_seconds > 0 ? unix_seconds : 0;
  const int64_t ticks = (seconds + kEpochOffset) * 10000000LL;
  FILETIME time{};
  time.dwLowDateTime = static_cast<DWORD>(ticks & 0xFFFFFFFFull);
  time.dwHighDateTime = static_cast<DWORD>((ticks >> 32) & 0xFFFFFFFFull);
  return time;
}

HGLOBAL GlobalCopy(const void* data, size_t bytes) {
  HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
  if (!memory) return nullptr;
  void* target = GlobalLock(memory);
  if (!target) {
    GlobalFree(memory);
    return nullptr;
  }
  memcpy(target, data, bytes);
  GlobalUnlock(memory);
  return memory;
}

// ---------------------------------------------------------------------------
// One stream per pasted file. Explorer calls Read() on a shell worker thread
// and blocks there, which is exactly what makes "fetch on paste" possible.
// ---------------------------------------------------------------------------
class VirtualFileStream : public IStream {
 public:
  VirtualFileStream(size_t index, uint64_t size, FILETIME mtime,
                    Clipboard::VirtualFileReader reader,
                    Clipboard::VirtualFileCloser closer)
      : index_(index),
        size_(size),
        mtime_(mtime),
        reader_(std::move(reader)),
        closer_(std::move(closer)) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
    if (!out) return E_POINTER;
    if (id == IID_IUnknown || id == IID_ISequentialStream || id == IID_IStream) {
      *out = static_cast<IStream*>(this);
      AddRef();
      return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
  }

  ULONG STDMETHODCALLTYPE AddRef() override {
    return static_cast<ULONG>(++refs_);
  }

  ULONG STDMETHODCALLTYPE Release() override {
    const auto left = static_cast<ULONG>(--refs_);
    if (left == 0) {
      if (closer_) {
        auto closer = std::move(closer_);
        closer_(index_);
      }
      delete this;
    }
    return left;
  }

  HRESULT STDMETHODCALLTYPE Read(void* buffer, ULONG bytes,
                                 ULONG* read) override {
    if (read) *read = 0;
    if (!buffer && bytes) return STG_E_INVALIDPOINTER;
    if (!reader_ || pos_ >= size_ || bytes == 0) return S_OK;
    const uint64_t left = size_ - pos_;
    size_t want = static_cast<size_t>(std::min<uint64_t>(bytes, left));
    want = std::min(want, kMaxReadBytes);
    const int64_t got = reader_(index_, pos_, buffer, want);
    if (got < 0) return STG_E_READFAULT;
    if (got == 0) {
      // The peer went away in the middle of the file.
      return pos_ < size_ ? STG_E_READFAULT : S_OK;
    }
    pos_ += static_cast<uint64_t>(got);
    if (read) *read = static_cast<ULONG>(got);
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE Write(const void*, ULONG, ULONG*) override {
    return STG_E_ACCESSDENIED;
  }

  HRESULT STDMETHODCALLTYPE Seek(LARGE_INTEGER move, DWORD origin,
                                 ULARGE_INTEGER* position) override {
    int64_t base = 0;
    switch (origin) {
      case STREAM_SEEK_SET:
        base = 0;
        break;
      case STREAM_SEEK_CUR:
        base = static_cast<int64_t>(pos_);
        break;
      case STREAM_SEEK_END:
        base = static_cast<int64_t>(size_);
        break;
      default:
        return STG_E_INVALIDFUNCTION;
    }
    const int64_t target = base + move.QuadPart;
    if (target < 0) return STG_E_INVALIDFUNCTION;
    pos_ = static_cast<uint64_t>(target);
    if (position) position->QuadPart = pos_;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE SetSize(ULARGE_INTEGER) override {
    return STG_E_ACCESSDENIED;
  }

  HRESULT STDMETHODCALLTYPE CopyTo(IStream*, ULARGE_INTEGER, ULARGE_INTEGER*,
                                   ULARGE_INTEGER*) override {
    return STG_E_UNIMPLEMENTEDFUNCTION;
  }

  HRESULT STDMETHODCALLTYPE Commit(DWORD) override {
    return STG_E_UNIMPLEMENTEDFUNCTION;
  }

  HRESULT STDMETHODCALLTYPE Revert() override {
    return STG_E_UNIMPLEMENTEDFUNCTION;
  }

  HRESULT STDMETHODCALLTYPE LockRegion(ULARGE_INTEGER, ULARGE_INTEGER,
                                       DWORD) override {
    return STG_E_UNIMPLEMENTEDFUNCTION;
  }

  HRESULT STDMETHODCALLTYPE UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER,
                                         DWORD) override {
    return STG_E_UNIMPLEMENTEDFUNCTION;
  }

  HRESULT STDMETHODCALLTYPE Stat(STATSTG* stat, DWORD) override {
    if (!stat) return STG_E_INVALIDPOINTER;
    *stat = STATSTG{};
    stat->type = STGTY_STREAM;
    stat->cbSize.QuadPart = size_;
    stat->mtime = mtime_;
    stat->grfMode = STGM_READ;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE Clone(IStream** stream) override {
    if (stream) *stream = nullptr;
    return E_NOTIMPL;
  }

 private:
  std::atomic<long> refs_{1};
  size_t index_ = 0;
  uint64_t size_ = 0;
  uint64_t pos_ = 0;
  FILETIME mtime_{};
  Clipboard::VirtualFileReader reader_;
  Clipboard::VirtualFileCloser closer_;
};

// ---------------------------------------------------------------------------
// The clipboard data object: a file group plus one stream per entry.
// ---------------------------------------------------------------------------
class VirtualFileDataObject : public IDataObject {
 public:
  VirtualFileDataObject(std::vector<Clipboard::VirtualFile> files,
                        Clipboard::VirtualFileReader reader,
                        Clipboard::VirtualFileCloser closer)
      : files_(std::move(files)),
        reader_(std::move(reader)),
        closer_(std::move(closer)) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
    if (!out) return E_POINTER;
    if (id == IID_IUnknown || id == IID_IDataObject) {
      *out = static_cast<IDataObject*>(this);
      AddRef();
      return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
  }

  ULONG STDMETHODCALLTYPE AddRef() override {
    return static_cast<ULONG>(++refs_);
  }

  ULONG STDMETHODCALLTYPE Release() override {
    const auto left = static_cast<ULONG>(--refs_);
    if (left == 0) delete this;
    return left;
  }

  HRESULT STDMETHODCALLTYPE GetData(FORMATETC* format,
                                    STGMEDIUM* medium) override {
    if (!format || !medium) return E_INVALIDARG;
    *medium = STGMEDIUM{};
    const UINT format_id = format->cfFormat;

    if (format_id == GroupFormat() && (format->tymed & TYMED_HGLOBAL)) {
      HGLOBAL block = BuildGroup();
      if (!block) return E_OUTOFMEMORY;
      medium->tymed = TYMED_HGLOBAL;
      medium->hGlobal = block;
      return S_OK;
    }
    if (format_id == ContentsFormat() && (format->tymed & TYMED_ISTREAM) &&
        format->lindex >= 0 &&
        static_cast<size_t>(format->lindex) < files_.size()) {
      const auto index = static_cast<size_t>(format->lindex);
      const auto& file = files_[index];
      auto* stream = new (std::nothrow)
          VirtualFileStream(index, file.size, FileTimeOf(file.mtime_unix),
                            reader_, closer_);
      if (!stream) return E_OUTOFMEMORY;
      medium->tymed = TYMED_ISTREAM;
      medium->pstm = stream;
      return S_OK;
    }
    if (format_id == DropEffectFormat() && (format->tymed & TYMED_HGLOBAL)) {
      DWORD effect = DROPEFFECT_COPY;
      HGLOBAL block = GlobalCopy(&effect, sizeof(effect));
      if (!block) return E_OUTOFMEMORY;
      medium->tymed = TYMED_HGLOBAL;
      medium->hGlobal = block;
      return S_OK;
    }
    if (format_id == MarkerFormat() && (format->tymed & TYMED_HGLOBAL)) {
      const char marker[] = "medesk-remote-files/1";
      HGLOBAL block = GlobalCopy(marker, sizeof(marker));
      if (!block) return E_OUTOFMEMORY;
      medium->tymed = TYMED_HGLOBAL;
      medium->hGlobal = block;
      return S_OK;
    }
    return DV_E_FORMATETC;
  }

  HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override {
    return E_NOTIMPL;
  }

  HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* format) override {
    if (!format) return E_INVALIDARG;
    const UINT format_id = format->cfFormat;
    if (format_id == GroupFormat()) {
      return (format->tymed & TYMED_HGLOBAL) ? S_OK : DV_E_TYMED;
    }
    if (format_id == ContentsFormat()) {
      if (!(format->tymed & TYMED_ISTREAM)) return DV_E_TYMED;
      if (format->lindex < 0 ||
          static_cast<size_t>(format->lindex) >= files_.size())
        return DV_E_LINDEX;
      return S_OK;
    }
    if (format_id == DropEffectFormat() || format_id == MarkerFormat()) {
      return (format->tymed & TYMED_HGLOBAL) ? S_OK : DV_E_TYMED;
    }
    return DV_E_FORMATETC;
  }

  HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC* in,
                                                  FORMATETC* out) override {
    if (!in || !out) return E_INVALIDARG;
    *out = *in;
    out->ptd = nullptr;
    return DATA_S_SAMEFORMATETC;
  }

  HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM*, BOOL) override {
    return E_NOTIMPL;
  }

  HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD direction,
                                          IEnumFORMATETC** out) override;

  HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*,
                                    DWORD*) override {
    return OLE_E_ADVISENOTSUPPORTED;
  }

  HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override {
    return OLE_E_ADVISENOTSUPPORTED;
  }

  HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override {
    return OLE_E_ADVISENOTSUPPORTED;
  }

 private:
  HGLOBAL BuildGroup() const {
    const size_t count = std::min(files_.size(), kMaxEntries);
    if (count == 0) return nullptr;
    const size_t bytes = sizeof(FILEGROUPDESCRIPTORW) +
                         (count - 1) * sizeof(FILEDESCRIPTORW);
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
    if (!memory) return nullptr;
    auto* group = static_cast<FILEGROUPDESCRIPTORW*>(GlobalLock(memory));
    if (!group) {
      GlobalFree(memory);
      return nullptr;
    }
    group->cItems = static_cast<UINT>(count);
    for (size_t index = 0; index < count; ++index) {
      const auto& file = files_[index];
      auto& entry = group->fgd[index];
      entry.dwFlags =
          FD_ATTRIBUTES | FD_FILESIZE | FD_WRITESTIME | FD_PROGRESSUI;
      entry.dwFileAttributes = file.directory ? FILE_ATTRIBUTE_DIRECTORY
                                              : FILE_ATTRIBUTE_NORMAL;
      entry.nFileSizeLow = static_cast<DWORD>(file.size & 0xFFFFFFFFull);
      entry.nFileSizeHigh = static_cast<DWORD>((file.size >> 32) & 0xFFFFFFFFull);
      entry.ftLastWriteTime = FileTimeOf(file.mtime_unix);
      // Explorer rebuilds the folder layout from the relative path.
      std::string name = file.name;
      std::replace(name.begin(), name.end(), '/', '\\');
      const auto wide = Widen(name);
      const size_t limit = std::size(entry.cFileName) - 1;
      const size_t length = std::min(wide.size(), limit);
      std::copy_n(wide.begin(), length, entry.cFileName);
      entry.cFileName[length] = L'\0';
    }
    GlobalUnlock(memory);
    return memory;
  }

  std::atomic<long> refs_{1};
  std::vector<Clipboard::VirtualFile> files_;
  Clipboard::VirtualFileReader reader_;
  Clipboard::VirtualFileCloser closer_;
};

class FormatEnumerator : public IEnumFORMATETC {
 public:
  FormatEnumerator() {
    formats_.push_back(Make(GroupFormat(), TYMED_HGLOBAL, -1));
    formats_.push_back(Make(ContentsFormat(), TYMED_ISTREAM, -1));
    formats_.push_back(Make(DropEffectFormat(), TYMED_HGLOBAL, -1));
    formats_.push_back(Make(MarkerFormat(), TYMED_HGLOBAL, -1));
  }

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
    if (!out) return E_POINTER;
    if (id == IID_IUnknown || id == IID_IEnumFORMATETC) {
      *out = static_cast<IEnumFORMATETC*>(this);
      AddRef();
      return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
  }

  ULONG STDMETHODCALLTYPE AddRef() override {
    return static_cast<ULONG>(++refs_);
  }

  ULONG STDMETHODCALLTYPE Release() override {
    const auto left = static_cast<ULONG>(--refs_);
    if (left == 0) delete this;
    return left;
  }

  HRESULT STDMETHODCALLTYPE Next(ULONG count, FORMATETC* out,
                                 ULONG* fetched) override {
    if (!out) return E_INVALIDARG;
    ULONG copied = 0;
    while (copied < count && cursor_ < formats_.size()) {
      out[copied++] = formats_[cursor_++];
    }
    if (fetched) *fetched = copied;
    return copied == count ? S_OK : S_FALSE;
  }

  HRESULT STDMETHODCALLTYPE Skip(ULONG count) override {
    cursor_ = std::min(cursor_ + count, formats_.size());
    return cursor_ < formats_.size() ? S_OK : S_FALSE;
  }

  HRESULT STDMETHODCALLTYPE Reset() override {
    cursor_ = 0;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE Clone(IEnumFORMATETC** out) override {
    if (!out) return E_INVALIDARG;
    auto* copy = new (std::nothrow) FormatEnumerator();
    if (!copy) return E_OUTOFMEMORY;
    copy->cursor_ = cursor_;
    *out = copy;
    return S_OK;
  }

 private:
  static FORMATETC Make(UINT format, DWORD tymed, LONG index) {
    FORMATETC entry{};
    entry.cfFormat = static_cast<CLIPFORMAT>(format);
    entry.ptd = nullptr;
    entry.dwAspect = DVASPECT_CONTENT;
    entry.lindex = index;
    entry.tymed = tymed;
    return entry;
  }

  std::atomic<long> refs_{1};
  std::vector<FORMATETC> formats_;
  size_t cursor_ = 0;
};

HRESULT STDMETHODCALLTYPE VirtualFileDataObject::EnumFormatEtc(
    DWORD direction, IEnumFORMATETC** out) {
  if (!out) return E_INVALIDARG;
  *out = nullptr;
  if (direction != DATADIR_GET) return E_NOTIMPL;
  auto* enumerator = new (std::nothrow) FormatEnumerator();
  if (!enumerator) return E_OUTOFMEMORY;
  *out = enumerator;
  return S_OK;
}

// ---------------------------------------------------------------------------
// Clipboard owner thread. Explorer marshals its calls into this apartment, so
// it has to keep pumping messages for the whole life of the process.
// ---------------------------------------------------------------------------
class VirtualFilesOwner {
 public:
  static VirtualFilesOwner& Instance() {
    // Never destroyed: the clipboard object may still be referenced while the
    // process is shutting down.
    static VirtualFilesOwner* instance = new VirtualFilesOwner();
    return *instance;
  }

  void Publish(std::vector<Clipboard::VirtualFile> files,
               Clipboard::VirtualFileReader reader,
               Clipboard::VirtualFileCloser closer) {
    auto command = std::make_shared<Command>();
    command->kind = Command::Kind::kPublish;
    command->files = std::move(files);
    command->reader = std::move(reader);
    command->closer = std::move(closer);
    Enqueue(std::move(command));
  }

  void Clear() {
    auto command = std::make_shared<Command>();
    command->kind = Command::Kind::kClear;
    Enqueue(std::move(command));
  }

 private:
  struct Command {
    enum class Kind { kPublish, kClear };
    Kind kind = Kind::kClear;
    std::vector<Clipboard::VirtualFile> files;
    Clipboard::VirtualFileReader reader;
    Clipboard::VirtualFileCloser closer;
  };

  VirtualFilesOwner() {
    ready_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    thread_ = std::thread([this] { Run(); });
    if (ready_) {
      WaitForSingleObject(ready_, 5000);
      CloseHandle(ready_);
      ready_ = nullptr;
    }
  }

  void Enqueue(std::shared_ptr<Command> command) {
    const DWORD thread_id = thread_id_.load();
    if (!thread_id) return;
    {
      std::lock_guard lock(mutex_);
      queue_.push_back(std::move(command));
    }
    PostThreadMessageW(thread_id, kCommandMessage, 0, 0);
  }

  void Run() {
    const HRESULT hr = OleInitialize(nullptr);
    if (FAILED(hr)) {
      LOG_ERROR("Cannot initialise OLE for the clipboard: 0x{:08X}",
                static_cast<unsigned>(hr));
    }
    // Force the message queue into existence before publishing the thread id,
    // otherwise the first command could be posted into the void.
    MSG warmup{};
    PeekMessageW(&warmup, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    thread_id_.store(GetCurrentThreadId());
    if (ready_) SetEvent(ready_);

    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
      if (message.message == kCommandMessage) {
        Drain();
        continue;
      }
      TranslateMessage(&message);
      DispatchMessageW(&message);
    }
    if (SUCCEEDED(hr)) OleUninitialize();
  }

  void Drain() {
    std::deque<std::shared_ptr<Command>> pending;
    {
      std::lock_guard lock(mutex_);
      pending.swap(queue_);
    }
    for (const auto& command : pending) Apply(*command);
  }

  void Apply(const Command& command) {
    if (command.kind == Command::Kind::kClear) {
      // Only drop the clipboard when it is still ours; another application may
      // have copied something in the meantime and must not be wiped.
      if (!IsClipboardFormatAvailable(MarkerFormat())) return;
      OleSetClipboard(nullptr);
      return;
    }
    auto* object = new (std::nothrow)
        VirtualFileDataObject(command.files, command.reader, command.closer);
    if (!object) {
      LOG_ERROR("Cannot allocate the remote files clipboard object");
      return;
    }
    HRESULT hr = E_FAIL;
    // Another application may be holding the clipboard open for a moment.
    for (int attempt = 0; attempt < 10; ++attempt) {
      hr = OleSetClipboard(object);
      if (SUCCEEDED(hr)) break;
      Sleep(20);
    }
    object->Release();
    if (FAILED(hr)) {
      LOG_WARN("Cannot publish remote files to the clipboard: 0x{:08X}",
               static_cast<unsigned>(hr));
    }
  }

  static constexpr UINT kCommandMessage = WM_APP + 0x51;

  std::mutex mutex_;
  std::deque<std::shared_ptr<Command>> queue_;
  std::atomic<DWORD> thread_id_{0};
  HANDLE ready_ = nullptr;
  std::thread thread_;
};

}  // namespace

bool Clipboard::SetVirtualFiles(std::vector<VirtualFile> files,
                                VirtualFileReader reader,
                                VirtualFileCloser closer) {
  if (files.empty() || !reader) return false;
  VirtualFilesOwner::Instance().Publish(std::move(files), std::move(reader),
                                        std::move(closer));
  return true;
}

bool Clipboard::HasVirtualFiles() {
  return IsClipboardFormatAvailable(MarkerFormat()) != FALSE;
}

void Clipboard::ClearVirtualFiles() { VirtualFilesOwner::Instance().Clear(); }

}  // namespace crossdesk
