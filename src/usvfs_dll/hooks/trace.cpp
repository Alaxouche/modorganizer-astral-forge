#include "trace.h"

#include <cstring>
#include <string>
#include <unordered_set>

#ifndef FILE_OPEN
#define FILE_OPEN 0x00000001
#endif
#ifndef FILE_DIRECTORY_FILE
#define FILE_DIRECTORY_FILE 0x00000001
#endif

namespace usvfs::trace
{

namespace
{

  // A block of fixed size, the same for the 32-bit and the 64-bit DLL: a header, then
  // slots. A process takes the next slot with an atomic increment, writes the path, then
  // the epoch of the list last. The controller starts a new list by a new epoch; a slot
  // of another epoch is not part of the list (left from an older one, or not written
  // to the end by a process that died).
  struct Header
  {
    ULONG magic;
    ULONG slots;
    volatile LONG epoch;
    ULONG reserved0;
    volatile LONG64 next;
    ULONGLONG reserved[5];
  };
  static_assert(sizeof(Header) == 64);

  constexpr size_t MaxChars = 252;
  struct Slot
  {
    volatile LONG epoch;
    USHORT length;
    USHORT reserved;
    wchar_t path[MaxChars];
  };
  static_assert(sizeof(Slot) == 512);

  constexpr ULONG Magic     = 0x45435254;  // "TRCE"
  constexpr ULONG SlotCount = 65536;       // 32 MiB
  constexpr DWORD BlockSize =
      static_cast<DWORD>(sizeof(Header) + SlotCount * sizeof(Slot));

  Header* g_Header = nullptr;
  Slot* g_Slots    = nullptr;

  // the files this process noted in the current epoch, by a hash of the path
  SRWLOCK g_SeenLock = SRWLOCK_INIT;
  std::unordered_set<ULONGLONG>* g_Seen = nullptr;
  LONG g_SeenEpoch                      = 0;

  std::wstring blockName(const char* instanceName)
  {
    std::wstring name = L"usvfs_trace_";
    for (const char* c = instanceName; *c != '\0'; ++c) {
      name +=
          (*c == '\\') ? L'_' : static_cast<wchar_t>(static_cast<unsigned char>(*c));
    }
    return name;
  }

  bool map(HANDLE mapping)
  {
    void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, BlockSize);
    if (view == nullptr) {
      return false;
    }
    Header* header = static_cast<Header*>(view);
    if (header->magic != 0 && (header->magic != Magic || header->slots != SlotCount)) {
      // a block of another layout: leave it alone
      UnmapViewOfFile(view);
      return false;
    }
    g_Seen   = new std::unordered_set<ULONGLONG>();
    g_Slots  = reinterpret_cast<Slot*>(static_cast<char*>(view) + sizeof(Header));
    g_Header = header;
    return true;
  }

  ULONGLONG keyOf(const wchar_t* path, size_t length)
  {
    // FNV-1a, 64 bits, ASCII letters folded to upper case
    ULONGLONG hash = 14695981039346656037ULL;
    for (size_t i = 0; i < length; ++i) {
      wchar_t c = path[i];
      if (c >= L'a' && c <= L'z') {
        c = static_cast<wchar_t>(c - L'a' + L'A');
      } else if (c == L'/') {
        c = L'\\';
      }
      hash ^= static_cast<ULONGLONG>(c);
      hash *= 1099511628211ULL;
    }
    return hash;
  }

}  // namespace

void attach(const char* instanceName)
{
  if (g_Header != nullptr || instanceName == nullptr) {
    return;
  }
  // only open: the controller makes the block when it wants the list
  HANDLE mapping =
      OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, blockName(instanceName).c_str());
  if (mapping == nullptr) {
    return;
  }
  // the view keeps the block; the handle is not needed
  map(mapping);
  CloseHandle(mapping);
}

void noteOpen(const wchar_t* ntPath, size_t length, ACCESS_MASK access,
              ULONG disposition, ULONG options)
{
  if (g_Header == nullptr || ntPath == nullptr) {
    return;
  }
  constexpr ACCESS_MASK reading = FILE_READ_DATA | FILE_EXECUTE | GENERIC_READ |
                                  GENERIC_EXECUTE | GENERIC_ALL | MAXIMUM_ALLOWED;
  if ((options & FILE_DIRECTORY_FILE) != 0 || disposition != FILE_OPEN ||
      (access & reading) == 0) {
    return;
  }
  if (length >= 4 && std::wcsncmp(ntPath, LR"(\??\)", 4) == 0) {
    ntPath += 4;
    length -= 4;
  }
  if (length < 3 || length > MaxChars) {
    return;
  }

  const LONG epoch    = g_Header->epoch;
  const ULONGLONG key = keyOf(ntPath, length);
  // most opens are of files already noted: a shared lock answers them
  AcquireSRWLockShared(&g_SeenLock);
  const bool known = g_SeenEpoch == epoch && g_Seen->find(key) != g_Seen->end();
  ReleaseSRWLockShared(&g_SeenLock);
  if (known) {
    return;
  }
  AcquireSRWLockExclusive(&g_SeenLock);
  if (g_SeenEpoch != epoch) {
    g_Seen->clear();
    g_SeenEpoch = epoch;
  }
  const bool added = g_Seen->size() < SlotCount && g_Seen->insert(key).second;
  ReleaseSRWLockExclusive(&g_SeenLock);
  if (!added) {
    return;
  }

  const LONG64 index = InterlockedIncrement64(&g_Header->next) - 1;
  if (index < 0 || index >= static_cast<LONG64>(SlotCount)) {
    return;
  }
  Slot& slot = g_Slots[index];
  std::memcpy(slot.path, ntPath, length * sizeof(wchar_t));
  slot.length = static_cast<USHORT>(length);
  MemoryBarrier();
  slot.epoch = epoch;
}

bool start(const char* instanceName)
{
  if (g_Header == nullptr) {
    if (instanceName == nullptr) {
      return false;
    }
    // kept open for the life of the controller, so the block outlives the programs
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                        0, BlockSize, blockName(instanceName).c_str());
    if (mapping == nullptr) {
      return false;
    }
    if (!map(mapping)) {
      CloseHandle(mapping);
      return false;
    }
  }
  if (g_Header->magic == 0) {
    g_Header->slots = SlotCount;
    MemoryBarrier();
    g_Header->magic = Magic;
  }
  InterlockedExchange64(&g_Header->next, 0);
  LONG epoch = InterlockedIncrement(&g_Header->epoch);
  if (epoch == 0) {
    // 0 is the epoch of slots never written
    InterlockedIncrement(&g_Header->epoch);
  }
  return true;
}

size_t save(const wchar_t* file)
{
  if (g_Header == nullptr || file == nullptr) {
    return 0;
  }
  const LONG epoch   = g_Header->epoch;
  LONG64 used        = g_Header->next;
  if (used > static_cast<LONG64>(SlotCount)) {
    used = SlotCount;
  }

  std::unordered_set<ULONGLONG> written;
  std::string text;
  text.reserve(static_cast<size_t>(used) * 100);
  std::string line;
  size_t count = 0;
  for (LONG64 i = 0; i < used; ++i) {
    const Slot& slot = g_Slots[i];
    if (slot.epoch != epoch) {
      continue;
    }
    MemoryBarrier();
    const size_t length = slot.length;
    if (length == 0 || length > MaxChars) {
      continue;
    }
    wchar_t path[MaxChars];
    std::memcpy(path, slot.path, length * sizeof(wchar_t));
    if (!written.insert(keyOf(path, length)).second) {
      // noted by another process
      continue;
    }
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, path, static_cast<int>(length),
                                          nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) {
      continue;
    }
    line.resize(static_cast<size_t>(bytes));
    WideCharToMultiByte(CP_UTF8, 0, path, static_cast<int>(length), line.data(), bytes,
                        nullptr, nullptr);
    text += line;
    text += '\n';
    ++count;
  }
  if (count == 0) {
    return 0;
  }

  HANDLE h = CreateFileW(file, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    return 0;
  }
  DWORD done = 0;
  const BOOL ok =
      WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &done, nullptr);
  CloseHandle(h);
  if (!ok || done != text.size()) {
    DeleteFileW(file);
    return 0;
  }
  return count;
}

}  // namespace usvfs::trace
