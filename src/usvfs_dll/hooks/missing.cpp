#include "missing.h"

#include <algorithm>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <unordered_map>

#include <stringcast.h>
#include <stringutils.h>
#include <treegeneration.h>

#include "../hookcallcontext.h"
#include "../maptracker.h"
#include "../stats.h"
#include "dirlisting.h"

namespace ush = usvfs::shared;

namespace usvfs::missing
{

namespace
{

  ULONGLONG keepFor()
  {
    static const ULONGLONG ms = [] {
      wchar_t buffer[32];
      const DWORD length =
          GetEnvironmentVariableW(L"USVFS_MISSING_TTL_MS", buffer, ARRAYSIZE(buffer));
      if (length > 0 && length < ARRAYSIZE(buffer)) {
        return static_cast<ULONGLONG>(_wtoi64(buffer));
      }
      return 30000ULL;
    }();
    return ms;
  }

  // what the disk says of a directory of the tree
  struct Checked
  {
    bool missing;            // its own path is not on the disk
    bool sourceIsDirectory;  // the directory it is rerouted to is
    bool sourceChecked;      // sourceIsDirectory was asked
    LONG64 diskChanges;      // of every process of the instance
    LONG64 generation;
    ULONGLONG time;
  };

  std::shared_mutex g_Mutex;
  std::unordered_map<std::wstring, Checked> g_Checked;

  // The answers shared by the processes of the instance: a table of fixed size in a
  // named block, the same for the 32-bit and the 64-bit DLL. A slot is written under
  // its sequence number (odd while it is written) and read only when the number was
  // even and the same before and after the read. An answer holds while no process of
  // the instance has created, removed or renamed a file or a directory (disk changes),
  // the tree has not changed and the time to keep it has not passed.
  struct SharedSlot
  {
    volatile LONG sequence;
    ULONG flags;  // 1 missing, 2 sourceIsDirectory, 4 sourceChecked
    ULONGLONG key;
    LONG64 diskChanges;
    LONG64 generation;
    ULONGLONG time;
    ULONGLONG reserved;
  };
  static_assert(sizeof(SharedSlot) == 48);

  constexpr size_t SharedSlots = 16384;
  constexpr size_t SharedProbe = 4;
  SharedSlot* g_Shared         = nullptr;

  ULONGLONG keyOf(const std::wstring& upperPath)
  {
    // FNV-1a, 64 bits
    ULONGLONG hash = 14695981039346656037ULL;
    for (const wchar_t c : upperPath) {
      hash ^= static_cast<ULONGLONG>(c);
      hash *= 1099511628211ULL;
    }
    return hash != 0 ? hash : 1;
  }

  std::optional<Checked> sharedFind(ULONGLONG key, LONG64 diskChanges,
                                    LONG64 generation, ULONGLONG now, ULONGLONG ttl)
  {
    if (g_Shared == nullptr) {
      return std::nullopt;
    }
    for (size_t i = 0; i < SharedProbe; ++i) {
      const SharedSlot& slot = g_Shared[(key + i) & (SharedSlots - 1)];
      const LONG before      = slot.sequence;
      if (before & 1) {
        continue;
      }
      MemoryBarrier();
      SharedSlot copy;
      copy.key         = slot.key;
      copy.flags       = slot.flags;
      copy.diskChanges = slot.diskChanges;
      copy.generation  = slot.generation;
      copy.time        = slot.time;
      MemoryBarrier();
      if (slot.sequence != before || copy.key != key) {
        continue;
      }
      if (copy.diskChanges != diskChanges || copy.generation != generation ||
          now - copy.time > ttl) {
        return std::nullopt;
      }
      Checked found{};
      found.missing           = (copy.flags & 1) != 0;
      found.sourceIsDirectory = (copy.flags & 2) != 0;
      found.sourceChecked     = (copy.flags & 4) != 0;
      return found;
    }
    return std::nullopt;
  }

  void sharedStore(ULONGLONG key, const Checked& checked, LONG64 diskChanges,
                   LONG64 generation, ULONGLONG now)
  {
    if (g_Shared == nullptr) {
      return;
    }
    // the slot of the key, else the oldest of the probed ones
    SharedSlot* target = nullptr;
    for (size_t i = 0; i < SharedProbe; ++i) {
      SharedSlot& slot = g_Shared[(key + i) & (SharedSlots - 1)];
      if (slot.key == key) {
        target = &slot;
        break;
      }
      if (target == nullptr || slot.time < target->time) {
        target = &slot;
      }
    }
    const LONG before = target->sequence;
    if ((before & 1) ||
        InterlockedCompareExchange(&target->sequence, before + 1, before) != before) {
      // another process writes it: this answer is left out
      return;
    }
    target->key         = key;
    target->flags       = (checked.missing ? 1u : 0u) |
                          (checked.sourceIsDirectory ? 2u : 0u) |
                          (checked.sourceChecked ? 4u : 0u);
    target->diskChanges = diskChanges;
    target->generation  = generation;
    target->time        = now;
    MemoryBarrier();
    InterlockedIncrement(&target->sequence);
  }

  // the attributes of a path on the disk itself, no hook rerouting it
  NTSTATUS diskAttributes(const std::wstring& path, ULONG& attributes)
  {
    std::wstring nt = LR"(\??\)" + path;
    if (nt.size() * sizeof(wchar_t) >= 0xFFFF) {
      return STATUS_OBJECT_NAME_INVALID;
    }
    UNICODE_STRING name;
    name.Buffer        = nt.data();
    name.Length        = static_cast<USHORT>(nt.size() * sizeof(wchar_t));
    name.MaximumLength = name.Length;
    OBJECT_ATTRIBUTES objectAttributes{};
    objectAttributes.Length     = sizeof(objectAttributes);
    objectAttributes.ObjectName = &name;
    objectAttributes.Attributes = 0x40;  // OBJ_CASE_INSENSITIVE
    FILE_BASIC_INFORMATION info{};
    NTSTATUS status;
    {
      FunctionGroupLock lock(MutExHookGroup::ALL_GROUPS);
      status = ::NtQueryAttributesFile(&objectAttributes, &info);
    }
    attributes = info.FileAttributes;
    return status;
  }

  bool isMissingStatus(NTSTATUS status)
  {
    return status == STATUS_OBJECT_NAME_NOT_FOUND ||
           status == STATUS_OBJECT_PATH_NOT_FOUND;
  }

  // a component the disk would look up as a plain name; Windows drops the spaces and
  // dots that end a name in some calls and not in others, and searches match them
  // loosely
  bool plainName(std::wstring_view name)
  {
    if (name.empty() || name.back() == L' ' || name.back() == L'.') {
      return false;
    }
    for (const wchar_t c : name) {
      if (c < 32 || c == L'*' || c == L'?' || c == L'<' || c == L'>' || c == L'"' ||
          c == L'|' || c == L':' || c == L'/') {
        return false;
      }
    }
    return true;
  }

  // source null: a path the tree does not have, whose source is not asked
  Checked check(const std::wstring& path, const std::wstring* source)
  {
    Checked result{};
    ULONG attributes = 0;
    result.missing   = isMissingStatus(diskAttributes(path, attributes));
    if (result.missing && source != nullptr) {
      result.sourceChecked     = true;
      result.sourceIsDirectory = diskAttributes(*source, attributes) >= 0 &&
                                 (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    }
    return result;
  }

  // what the disk says of a path, asked again once a process of the instance has
  // created, removed or renamed a file, the tree has changed or the time to keep it has
  // passed
  Checked checked(const std::wstring& path, const std::wstring* source, ULONGLONG ttl)
  {
    const std::wstring key   = ush::to_upper(std::wstring(path));
    const LONG64 diskChanges = ush::diskChanges();
    const LONG64 generation  = ush::treeGeneration();
    const ULONGLONG now      = GetTickCount64();
    {
      std::shared_lock lock(g_Mutex);
      const auto iter = g_Checked.find(key);
      if (iter == g_Checked.end()) {
        USVFS_COUNT("missing.new");
      } else if (iter->second.diskChanges != diskChanges) {
        USVFS_COUNT("missing.changed");
      } else if (iter->second.generation != generation) {
        USVFS_COUNT("missing.tree");
      } else if (now - iter->second.time > ttl) {
        USVFS_COUNT("missing.expired");
      } else if (source != nullptr && iter->second.missing &&
                 !iter->second.sourceChecked) {
        USVFS_COUNT("missing.nosource");
      } else {
        USVFS_COUNT("missing.hit");
        return iter->second;
      }
    }
    // what another process of the instance found
    const ULONGLONG sharedKey = keyOf(key);
    if (auto shared = sharedFind(sharedKey, diskChanges, generation, now, ttl);
        shared && (source == nullptr || !shared->missing || shared->sourceChecked)) {
      USVFS_COUNT("missing.shared");
      shared->diskChanges = diskChanges;
      shared->generation  = generation;
      shared->time        = now;
      std::unique_lock lock(g_Mutex);
      if (g_Checked.size() >= 16384) {
        g_Checked.clear();
      }
      g_Checked[key] = *shared;
      return *shared;
    }

    Checked fresh     = check(path, source);
    fresh.diskChanges = diskChanges;
    fresh.generation  = generation;
    fresh.time        = now;
    sharedStore(sharedKey, fresh, diskChanges, generation, now);
    {
      std::unique_lock lock(g_Mutex);
      if (g_Checked.size() >= 16384) {
        USVFS_COUNT("missing.cleared");
        g_Checked.clear();
      }
      g_Checked[key] = fresh;
    }
    return fresh;
  }

}  // namespace

Known lookup(const HookContext::ConstPtr& context, std::wstring_view plainPath)
{
  Known known;
  const ULONGLONG ttl = keepFor();
  if (ttl == 0) {
    usvfs::stats::noteReason("ttl-off");
    return known;
  }

  // the tree has the path in UTF-8, and the first missing component is found there
  const std::string utf8 = ush::string_cast<std::string>(
      plainPath.data(), ush::CodePage::UTF8, plainPath.size());
  size_t missingStart = 0;
  const auto node = context->redirectionTable()->findDeepestUtf8(utf8, missingStart);
  if (node.get() == nullptr || missingStart == 0) {
    usvfs::stats::noteReason(node.get() == nullptr ? "in-tree-or-no-root"
                                                   : "outside-tree");
    return known;
  }

  // the rest of the path, from the first component the tree does not have: names the
  // disk would look up as they are
  const std::wstring rest = ush::string_cast<std::wstring>(
      utf8.c_str() + missingStart, ush::CodePage::UTF8, utf8.size() - missingStart);
  if (rest.empty()) {
    usvfs::stats::noteReason("empty-rest");
    return known;
  }
  size_t components = 1;
  for (size_t start = 0;;) {
    const size_t end = rest.find(L'\\', start);
    if (!plainName(std::wstring_view(rest).substr(
            start, end == std::wstring::npos ? std::wstring::npos : end - start))) {
      usvfs::stats::noteReason("not-plain-name");
      return known;
    }
    if (end == std::wstring::npos) {
      break;
    }
    ++components;
    start = end + 1;
  }

  // the directory of the tree, as the caller named it
  std::wstring directory =
      ush::string_cast<std::wstring>(utf8.c_str(), ush::CodePage::UTF8, missingStart);
  while (directory.size() > 3 && directory.back() == L'\\') {
    directory.pop_back();
  }
  if (directory.size() <= 3) {
    // a drive: always on the disk
    usvfs::stats::noteReason("drive");
    return known;
  }

  std::wstring source;
  if (!node->data().linkTarget.empty()) {
    source = ush::string_cast<std::wstring>(node->data().linkTarget.c_str(),
                                            ush::CodePage::UTF8);
    std::replace(source.begin(), source.end(), L'/', L'\\');
    while (source.size() > 3 && source.back() == L'\\') {
      source.pop_back();
    }
  } else {
    source = directory;
  }

  const Checked found = checked(directory, &source, ttl);

  if (!found.missing) {
    // The directory is on the disk, so the disk is asked for the path under it. When
    // the first name below it is not on the disk either and more names follow, the
    // path is below a missing folder there too (the game's own folder asked for
    // Interface\..., which only its data folder has).
    if (components >= 2) {
      const std::wstring below = directory + L'\\' + rest.substr(0, rest.find(L'\\'));
      if (checked(below, nullptr, ttl).missing) {
        known.belowMissing = true;
        return known;
      }
    }
    usvfs::stats::noteReason("dir-on-disk");
    return known;
  }
  known.belowMissing = true;
  if (components == 1) {
    known.parentInTree            = true;
    known.parentSourceIsDirectory = found.sourceIsDirectory;
    known.parentSource            = std::move(source);
  }
  return known;
}

bool directoryAbsent(std::wstring_view plainPath)
{
  const ULONGLONG ttl = keepFor();
  // a directory opened to be searched is named with a backslash at the end
  while (plainPath.size() > 3 && plainPath.back() == L'\\') {
    plainPath.remove_suffix(1);
  }
  if (ttl == 0 || !RerouteW::isPlainDrivePath(plainPath)) {
    return false;
  }
  // from the folder below the drive down: the first that is missing settles it
  for (size_t end = plainPath.find(L'\\', 3);; end = plainPath.find(L'\\', end + 1)) {
    const std::wstring prefix(plainPath.substr(0, end));
    if (prefix.size() <= 3) {
      return false;
    }
    if (checked(prefix, nullptr, ttl).missing) {
      return true;
    }
    if (end == std::wstring_view::npos) {
      return false;
    }
  }
}

void attachShared(const char* instanceName)
{
  if (g_Shared != nullptr || instanceName == nullptr) {
    return;
  }
  std::wstring name = L"usvfs_missing_";
  for (const char* c = instanceName; *c != '\0'; ++c) {
    name += (*c == '\\') ? L'_' : static_cast<wchar_t>(static_cast<unsigned char>(*c));
  }
  constexpr DWORD size = static_cast<DWORD>(SharedSlots * sizeof(SharedSlot));
  // kept open for the life of the process; a new block is zeroed, which is an empty
  // table (key 0 is never used)
  HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                      size, name.c_str());
  if (mapping == nullptr) {
    return;
  }
  void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, size);
  if (view == nullptr) {
    CloseHandle(mapping);
    return;
  }
  g_Shared = static_cast<SharedSlot*>(view);
}

Known lookupNt(const HookContext::ConstPtr& context, std::wstring_view ntPath)
{
  if (ntPath.size() < 4 || ntPath.substr(0, 4) != LR"(\??\)") {
    usvfs::stats::noteReason("not-dos-nt-path");
    return Known();
  }
  ntPath.remove_prefix(4);
  if (!RerouteW::isPlainDrivePath(ntPath)) {
    usvfs::stats::noteReason("not-plain-path");
    return Known();
  }
  return lookup(context, ntPath);
}

}  // namespace usvfs::missing
