#include "envfs.h"
#include "env.h"
#include "shared/util.h"
#include <log.h>
#include <utility.h>

#include <algorithm>
#include <cstring>
#include <optional>

using namespace MOBase;

typedef struct _UNICODE_STRING
{
  USHORT Length;
  USHORT MaximumLength;
  PWSTR Buffer;
} UNICODE_STRING, *PUNICODE_STRING;
typedef const UNICODE_STRING* PCUNICODE_STRING;

typedef struct _OBJECT_ATTRIBUTES
{
  ULONG Length;
  HANDLE RootDirectory;
  PUNICODE_STRING ObjectName;
  ULONG Attributes;
  PVOID SecurityDescriptor;
  PVOID SecurityQualityOfService;
} OBJECT_ATTRIBUTES, *POBJECT_ATTRIBUTES;

typedef struct _FILE_DIRECTORY_INFORMATION
{
  ULONG NextEntryOffset;
  ULONG FileIndex;
  LARGE_INTEGER CreationTime;
  LARGE_INTEGER LastAccessTime;
  LARGE_INTEGER LastWriteTime;
  LARGE_INTEGER ChangeTime;
  LARGE_INTEGER EndOfFile;
  LARGE_INTEGER AllocationSize;
  ULONG FileAttributes;
  ULONG FileNameLength;
  WCHAR FileName[1];
} FILE_DIRECTORY_INFORMATION, *PFILE_DIRECTORY_INFORMATION;

#define FILE_SHARE_VALID_FLAGS 0x00000007
#define OBJ_CASE_INSENSITIVE 0x00000040L

// copied from ntstatus.h
#define STATUS_SUCCESS ((NTSTATUS)0x00000000L)
#define STATUS_BUFFER_OVERFLOW ((NTSTATUS)0x80000005L)
#define STATUS_NO_MORE_FILES ((NTSTATUS)0x80000006L)
#define STATUS_NO_SUCH_FILE ((NTSTATUS)0xC000000FL)

typedef struct _IO_STATUS_BLOCK IO_STATUS_BLOCK;

typedef struct _IO_STATUS_BLOCK* PIO_STATUS_BLOCK;
// typedef VOID (NTAPI *PIO_APC_ROUTINE )(__in PVOID ApcContext, __in
// PIO_STATUS_BLOCK IoStatusBlock, __in ULONG Reserved);
typedef VOID(NTAPI* PIO_APC_ROUTINE)(PVOID ApcContext, PIO_STATUS_BLOCK IoStatusBlock,
                                     ULONG Reserved);

typedef enum _FILE_INFORMATION_CLASS
{
  FileDirectoryInformation = 1
} FILE_INFORMATION_CLASS;

typedef struct _FILE_NETWORK_OPEN_INFORMATION
{
  LARGE_INTEGER CreationTime;
  LARGE_INTEGER LastAccessTime;
  LARGE_INTEGER LastWriteTime;
  LARGE_INTEGER ChangeTime;
  LARGE_INTEGER AllocationSize;
  LARGE_INTEGER EndOfFile;
  ULONG FileAttributes;
} FILE_NETWORK_OPEN_INFORMATION, *PFILE_NETWORK_OPEN_INFORMATION;

typedef NTSTATUS(WINAPI* NtQueryFullAttributesFile_type)(
    POBJECT_ATTRIBUTES, PFILE_NETWORK_OPEN_INFORMATION);

typedef NTSTATUS(WINAPI* NtQueryDirectoryFile_type)(HANDLE, HANDLE, PIO_APC_ROUTINE,
                                                    PVOID, PIO_STATUS_BLOCK, PVOID,
                                                    ULONG, FILE_INFORMATION_CLASS,
                                                    BOOLEAN, PUNICODE_STRING, BOOLEAN);

typedef NTSTATUS(WINAPI* NtOpenFile_type)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES,
                                          PIO_STATUS_BLOCK, ULONG, ULONG);

typedef NTSTATUS(WINAPI* NtClose_type)(HANDLE);

NtOpenFile_type NtOpenFile                     = nullptr;
NtQueryDirectoryFile_type NtQueryDirectoryFile = nullptr;
extern NtClose_type NtClose                    = nullptr;
NtQueryFullAttributesFile_type NtQueryFullAttributesFile = nullptr;

#define FILE_DIRECTORY_FILE 0x00000001
#define FILE_WRITE_THROUGH 0x00000002
#define FILE_SEQUENTIAL_ONLY 0x00000004
#define FILE_NO_INTERMEDIATE_BUFFERING 0x00000008

#define FILE_SYNCHRONOUS_IO_ALERT 0x00000010
#define FILE_SYNCHRONOUS_IO_NONALERT 0x00000020
#define FILE_NON_DIRECTORY_FILE 0x00000040
#define FILE_CREATE_TREE_CONNECTION 0x00000080

#define FILE_COMPLETE_IF_OPLOCKED 0x00000100
#define FILE_NO_EA_KNOWLEDGE 0x00000200
#define FILE_OPEN_REMOTE_INSTANCE 0x00000400
#define FILE_RANDOM_ACCESS 0x00000800

#define FILE_DELETE_ON_CLOSE 0x00001000
#define FILE_OPEN_BY_FILE_ID 0x00002000
#define FILE_OPEN_FOR_BACKUP_INTENT 0x00004000
#define FILE_NO_COMPRESSION 0x00008000

#if (_WIN32_WINNT >= _WIN32_WINNT_WIN7)
#define FILE_OPEN_REQUIRING_OPLOCK 0x00010000
#endif

#define FILE_RESERVE_OPFILTER 0x00100000
#define FILE_OPEN_REPARSE_POINT 0x00200000
#define FILE_OPEN_NO_RECALL 0x00400000
#define FILE_OPEN_FOR_FREE_SPACE_QUERY 0x00800000

#define FILE_VALID_OPTION_FLAGS 0x00ffffff
#define FILE_VALID_PIPE_OPTION_FLAGS 0x00000032
#define FILE_VALID_MAILSLOT_OPTION_FLAGS 0x00000032
#define FILE_VALID_SET_FLAGS 0x00000036

typedef struct _IO_STATUS_BLOCK
{
#pragma warning(push)
#pragma warning(disable : 4201)  // we'll always use the Microsoft compiler
  union
  {
    NTSTATUS Status;
    PVOID Pointer;
  } DUMMYUNIONNAME;
#pragma warning(pop)

  ULONG_PTR Information;
} IO_STATUS_BLOCK, *PIO_STATUS_BLOCK;

namespace env
{

std::wstring_view toStringView(const UNICODE_STRING* s)
{
  if (s && s->Buffer) {
    return {s->Buffer, (s->Length / sizeof(wchar_t))};
  } else {
    return {};
  }
}

std::wstring_view toStringView(POBJECT_ATTRIBUTES poa)
{
  if (poa->ObjectName) {
    return toStringView(poa->ObjectName);
  }

  return {};
}

QString toString(POBJECT_ATTRIBUTES poa)
{
  const auto sv = toStringView(poa);
  return QString::fromWCharArray(sv.data(), static_cast<int>(sv.size()));
}

class HandleCloserThread
{
public:
  HandleCloserThread() : m_ready(false) { m_handles.reserve(50000); }

  void shrink() { m_handles.shrink_to_fit(); }

  void add(HANDLE h) { m_handles.push_back(h); }

  void wakeup()
  {
    {
      std::unique_lock lock(m_mutex);
      m_ready = true;
    }

    m_cv.notify_one();
  }

  void run()
  {
    MOShared::SetThisThreadName("HandleCloserThread");

    std::unique_lock lock(m_mutex);
    m_cv.wait(lock, [&] {
      return m_ready;
    });

    closeHandles();
  }

private:
  std::vector<HANDLE> m_handles;
  std::condition_variable m_cv;
  std::mutex m_mutex;
  bool m_ready;

  void closeHandles()
  {
    for (auto& h : m_handles) {
      NtClose(h);
    }

    m_handles.clear();
    m_ready = false;
  }
};

// one buffer per level of depth, kept by each walker of the thread pools for the next
// walk: with 1 MiB, the ten refresher threads held about 100 MiB for good. A folder
// that does not fit is read in more calls.
constexpr std::size_t AllocSize = 64 * 1024;
static ThreadPool<HandleCloserThread> g_handleClosers;

void setHandleCloserThreadCount(std::size_t n)
{
  g_handleClosers.setMax(n);
}

namespace
{

  // the kinds of the entries of FolderCache; a name is stored with one byte per
  // character when it is all ASCII, as nearly all are
  enum : unsigned char
  {
    EntryFile     = 1,
    EntryFolder   = 2,
    EntryEnd      = 3,
    EntryWide     = 0x80,
    EntryKindMask = 0x7f
  };

  std::int64_t now()
  {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return static_cast<std::int64_t>(
        (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime);
  }

  // whether the plugin list reads the header of this file
  bool isPlugin(std::wstring_view name)
  {
    if (name.size() < 4) {
      return false;
    }
    const auto ext = name.substr(name.size() - 4);
    return _wcsnicmp(ext.data(), L".esp", 4) == 0 ||
           _wcsnicmp(ext.data(), L".esm", 4) == 0 ||
           _wcsnicmp(ext.data(), L".esl", 4) == 0;
  }

  // writes the entries of a folder as it is walked
  class Recorder
  {
  public:
    // the time of the folder just opened, asked before its entries are read
    void folderOpened(HANDLE folder)
    {
      FILE_BASIC_INFO info{};
      if (!GetFileInformationByHandleEx(folder, FileBasicInfo, &info, sizeof(info)) ||
          now() - info.LastWriteTime.QuadPart < 20'000'000) {
        m_ok = false;
      }
      put(info.LastWriteTime.QuadPart);
    }

    void folderStarts(std::wstring_view name) { putName(EntryFolder, name); }
    void folderEnds() { m_data.push_back(EntryEnd); }

    void file(std::wstring_view name, std::int64_t time, std::int64_t size)
    {
      putName(EntryFile, name);
      put(time);
      put(size);
    }

    void failed() { m_ok = false; }
    bool ok() const { return m_ok; }

    std::vector<unsigned char> take()
    {
      m_data.shrink_to_fit();
      return std::move(m_data);
    }

  private:
    std::vector<unsigned char> m_data;
    bool m_ok = true;

    template <class T>
    void put(T value)
    {
      const auto* p = reinterpret_cast<const unsigned char*>(&value);
      m_data.insert(m_data.end(), p, p + sizeof(value));
    }

    void putName(unsigned char kind, std::wstring_view name)
    {
      const bool ascii = std::all_of(name.begin(), name.end(), [](wchar_t c) {
        return c < 0x80;
      });
      m_data.push_back(ascii ? kind : static_cast<unsigned char>(kind | EntryWide));
      put(static_cast<std::uint16_t>(name.size()));
      if (ascii) {
        for (const wchar_t c : name) {
          m_data.push_back(static_cast<unsigned char>(c));
        }
      } else {
        const auto* p = reinterpret_cast<const unsigned char*>(name.data());
        m_data.insert(m_data.end(), p, p + name.size() * sizeof(wchar_t));
      }
    }
  };

  // reads what Recorder wrote
  class Player
  {
  public:
    explicit Player(std::vector<unsigned char>& data) : m_data(data) {}

    bool atEnd() const { return m_at >= m_data.size(); }

    std::int64_t time() { return get<std::int64_t>(); }

    // the kind of the next entry; its name is then in name()
    unsigned char next()
    {
      const unsigned char kind = m_data[m_at++];
      if ((kind & EntryKindMask) != EntryEnd) {
        const std::size_t size = get<std::uint16_t>();
        m_name.resize(size);
        if (kind & EntryWide) {
          std::memcpy(m_name.data(), m_data.data() + m_at, size * sizeof(wchar_t));
          m_at += size * sizeof(wchar_t);
        } else {
          for (std::size_t i = 0; i < size; ++i) {
            m_name[i] = m_data[m_at + i];
          }
          m_at += size;
        }
      }
      return kind & EntryKindMask;
    }

    const std::wstring& name() const { return m_name; }

    // replaces the last two values read, the time and size of a file
    void setFile(std::int64_t time, std::int64_t size)
    {
      std::memcpy(m_data.data() + m_at - 16, &time, 8);
      std::memcpy(m_data.data() + m_at - 8, &size, 8);
    }

  private:
    std::vector<unsigned char>& m_data;
    std::size_t m_at = 0;
    std::wstring m_name;

    template <class T>
    T get()
    {
      T value;
      std::memcpy(&value, m_data.data() + m_at, sizeof(value));
      m_at += sizeof(value);
      return value;
    }
  };

  bool attributes(const std::wstring& ntpath, FILE_NETWORK_OPEN_INFORMATION& info)
  {
    UNICODE_STRING name = {};
    name.Buffer         = const_cast<wchar_t*>(ntpath.c_str());
    name.Length         = static_cast<USHORT>(ntpath.size() * sizeof(wchar_t));
    name.MaximumLength  = name.Length;

    OBJECT_ATTRIBUTES oa = {};
    oa.Length            = sizeof(oa);
    oa.ObjectName        = &name;
    oa.Attributes        = OBJ_CASE_INSENSITIVE;
    return NtQueryFullAttributesFile(&oa, &info) >= 0;
  }

  // Whether every folder still has the time it was read at; the plugins get the time
  // and size they have now.
  bool unchanged(const std::wstring& ntpath, std::vector<unsigned char>& entries)
  {
    Player player(entries);
    std::wstring path = ntpath;
    std::vector<std::size_t> parents;
    FILE_NETWORK_OPEN_INFORMATION info;

    const auto sameTime = [&] {
      const std::int64_t time = player.time();
      return attributes(path, info) &&
             (info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
             info.LastWriteTime.QuadPart == time;
    };

    if (!sameTime()) {
      return false;
    }
    while (!player.atEnd()) {
      switch (player.next()) {
      case EntryFolder:
        parents.push_back(path.size());
        path += L'\\';
        path += player.name();
        if (!sameTime()) {
          return false;
        }
        break;

      case EntryEnd:
        path.resize(parents.back());
        parents.pop_back();
        break;

      default:
        const std::int64_t time = player.time();
        const std::int64_t size = player.time();
        if (parents.empty() && isPlugin(player.name())) {
          const std::size_t length = path.size();
          path += L'\\';
          path += player.name();
          if (!attributes(path, info)) {
            return false;
          }
          path.resize(length);
          if (info.LastWriteTime.QuadPart != time || info.EndOfFile.QuadPart != size) {
            player.setFile(info.LastWriteTime.QuadPart, info.EndOfFile.QuadPart);
          }
        }
      }
    }
    return true;
  }

  void replay(std::vector<unsigned char>& entries, void* cx, DirStartF* dirStartF,
              DirEndF* dirEndF, FileF* fileF)
  {
    Player player(entries);
    std::vector<std::wstring> folders;

    player.time();
    while (!player.atEnd()) {
      switch (player.next()) {
      case EntryFolder:
        folders.push_back(player.name());
        player.time();
        dirStartF(cx, folders.back());
        break;

      case EntryEnd:
        dirEndF(cx, folders.back());
        folders.pop_back();
        break;

      default:
        LARGE_INTEGER time;
        time.QuadPart           = player.time();
        const std::int64_t size = player.time();
        fileF(cx, player.name(),
              FILETIME{time.LowPart, static_cast<DWORD>(time.HighPart)},
              static_cast<uint64_t>(size));
      }
    }
  }

}  // namespace

void FolderCache::begin(const std::wstring& root)
{
  static const bool disabled = qEnvironmentVariableIsSet("MO2_NO_REFRESH_CACHE");

  wchar_t volume[MAX_PATH + 1] = {}, system[MAX_PATH + 1] = {};
  m_usable = !disabled &&
             GetVolumePathNameW(root.c_str(), volume, static_cast<DWORD>(MAX_PATH)) &&
             GetVolumeInformationW(volume, nullptr, 0, nullptr, nullptr, nullptr,
                                   system, static_cast<DWORD>(MAX_PATH)) &&
             (_wcsicmp(system, L"NTFS") == 0 || _wcsicmp(system, L"ReFS") == 0);

  std::scoped_lock lock(m_mutex);
  ++m_generation;
  m_replayed = 0;
  m_read     = 0;
  if (!m_usable) {
    m_folders.clear();
  }
}

void FolderCache::end()
{
  std::scoped_lock lock(m_mutex);
  std::erase_if(m_folders, [this](const auto& folder) {
    return folder.second->generation != m_generation;
  });
}

std::shared_ptr<FolderCache::Folder> FolderCache::find(const std::wstring& path)
{
  std::scoped_lock lock(m_mutex);
  const auto it = m_folders.find(path);
  if (it == m_folders.end()) {
    return {};
  }
  it->second->generation = m_generation;
  return it->second;
}

void FolderCache::store(const std::wstring& path, std::vector<unsigned char> entries)
{
  std::scoped_lock lock(m_mutex);
  if (entries.empty()) {
    m_folders.erase(path);
    return;
  }
  auto folder        = std::make_shared<Folder>();
  folder->entries    = std::move(entries);
  folder->generation = m_generation;
  m_folders.insert_or_assign(path, std::move(folder));
}

void forEachEntryImpl(void* cx, HandleCloserThread& hc,
                      std::vector<std::unique_ptr<unsigned char[]>>& buffers,
                      POBJECT_ATTRIBUTES poa, std::size_t depth, DirStartF* dirStartF,
                      DirEndF* dirEndF, FileF* fileF, Recorder* recorder)
{
  IO_STATUS_BLOCK iosb;
  UNICODE_STRING ObjectName;
  OBJECT_ATTRIBUTES oa = {sizeof(oa), 0, &ObjectName};
  NTSTATUS status;

  status = NtOpenFile(&oa.RootDirectory, FILE_GENERIC_READ, poa, &iosb,
                      FILE_SHARE_VALID_FLAGS,
                      FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_FOR_BACKUP_INTENT);

  if (status < 0) {
    log::error("failed to open directory '{}': {}", toString(poa),
               formatNtMessage(status));

    if (recorder) {
      recorder->failed();
    }
    return;
  }

  hc.add(oa.RootDirectory);
  if (recorder) {
    recorder->folderOpened(oa.RootDirectory);
  }
  unsigned char* buffer;

  if (depth >= buffers.size()) {
    buffers.emplace_back(std::make_unique<unsigned char[]>(AllocSize));
    buffer = buffers.back().get();
  } else {
    buffer = buffers[depth].get();
  }

  union
  {
    PVOID pv;
    PBYTE pb;
    PFILE_DIRECTORY_INFORMATION DirInfo;
  };

  for (;;) {
    status =
        NtQueryDirectoryFile(oa.RootDirectory, NULL, NULL, NULL, &iosb, buffer,
                             AllocSize, FileDirectoryInformation, FALSE, NULL, FALSE);

    if (status == STATUS_NO_MORE_FILES) {
      break;
    } else if (status < 0) {
      log::error("failed to read directory '{}': {}", toString(poa),
                 formatNtMessage(status));

      if (recorder) {
        recorder->failed();
      }
      break;
    }

    ULONG NextEntryOffset = 0;

    pv = buffer;

    auto isDotDir = [](auto* o) {
      if (o->Length == 2 && o->Buffer[0] == '.') {
        return true;
      }

      if (o->Length == 4 && o->Buffer[0] == '.' && o->Buffer[1] == '.') {
        return true;
      }

      return false;
    };

    std::size_t count = 0;

    for (;;) {
      ++count;
      pb += NextEntryOffset;

      ObjectName.Buffer = DirInfo->FileName;
      ObjectName.Length = (USHORT)DirInfo->FileNameLength;

      if (!isDotDir(&ObjectName)) {
        ObjectName.MaximumLength = ObjectName.Length;

        if (DirInfo->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
          if (dirStartF && dirEndF) {
            dirStartF(cx, toStringView(&oa));
            if (recorder) {
              recorder->folderStarts(toStringView(&oa));
            }
            forEachEntryImpl(cx, hc, buffers, &oa, depth + 1, dirStartF, dirEndF, fileF,
                             recorder);
            if (recorder) {
              recorder->folderEnds();
            }
            dirEndF(cx, toStringView(&oa));
          }
        } else {
          FILETIME ft;
          ft.dwLowDateTime  = DirInfo->LastWriteTime.LowPart;
          ft.dwHighDateTime = DirInfo->LastWriteTime.HighPart;

          // the size of the file, not the space it takes on the disk
          fileF(cx, toStringView(&oa), ft, DirInfo->EndOfFile.QuadPart);
          if (recorder) {
            recorder->file(toStringView(&oa), DirInfo->LastWriteTime.QuadPart,
                           DirInfo->EndOfFile.QuadPart);
          }
        }
      }

      NextEntryOffset = DirInfo->NextEntryOffset;

      if (NextEntryOffset == 0) {
        break;
      }
    }
  }
}

std::wstring makeNtPath(const std::wstring& path)
{
  constexpr const wchar_t* nt_prefix     = L"\\??\\";
  constexpr const wchar_t* nt_unc_prefix = L"\\??\\UNC\\";
  constexpr const wchar_t* share_prefix  = L"\\\\";

  if (path.starts_with(nt_prefix)) {
    // already an nt path
    return path;
  } else if (path.starts_with(share_prefix)) {
    // network shared need \??\UNC\ as a prefix
    return nt_unc_prefix + path.substr(2);
  } else {
    // prepend the \??\ prefix
    return nt_prefix + path;
  }
}

void DirectoryWalker::forEachEntry(const std::wstring& path, void* cx,
                                   DirStartF* dirStartF, DirEndF* dirEndF, FileF* fileF)
{
  if (!NtOpenFile) {
    LibraryPtr m(::LoadLibraryW(L"ntdll.dll"));
    // the last one set is the one tested above: other threads may be here too
    NtQueryFullAttributesFile = (NtQueryFullAttributesFile_type)::GetProcAddress(
        m.get(), "NtQueryFullAttributesFile");
    NtQueryDirectoryFile =
        (NtQueryDirectoryFile_type)::GetProcAddress(m.get(), "NtQueryDirectoryFile");
    NtClose    = (NtClose_type)::GetProcAddress(m.get(), "NtClose");
    NtOpenFile = (NtOpenFile_type)::GetProcAddress(m.get(), "NtOpenFile");
  }

  const std::wstring ntpath = makeNtPath(path);

  UNICODE_STRING ObjectName = {};
  ObjectName.Buffer         = const_cast<wchar_t*>(ntpath.c_str());
  ObjectName.Length         = (USHORT)ntpath.size() * sizeof(wchar_t);
  ObjectName.MaximumLength  = ObjectName.Length;

  OBJECT_ATTRIBUTES oa = {};
  oa.Length            = sizeof(oa);
  oa.ObjectName        = &ObjectName;

  const bool useCache = m_cache != nullptr && m_cache->m_usable && dirStartF && dirEndF;
  std::optional<Recorder> recorder;
  if (useCache) {
    if (const auto folder = m_cache->find(path)) {
      if (unchanged(ntpath, folder->entries)) {
        ++m_cache->m_replayed;

        static const bool verify =
            qEnvironmentVariableIsSet("MO2_VERIFY_REFRESH_CACHE");
        if (verify) {
          Recorder again;
          auto& closer = g_handleClosers.request();
          forEachEntryImpl(
              nullptr, closer, m_buffers, &oa, 0, [](void*, std::wstring_view) {},
              [](void*, std::wstring_view) {},
              [](void*, std::wstring_view, FILETIME, uint64_t) {}, &again);
          closer.wakeup();
          if (again.take() != folder->entries) {
            log::error("refresh cache: {} is not what the disk holds", path);
          }
        }
        replay(folder->entries, cx, dirStartF, dirEndF, fileF);
        return;
      }
    }
    ++m_cache->m_read;
    recorder.emplace();
  }

  auto& hc = g_handleClosers.request();

  forEachEntryImpl(cx, hc, m_buffers, &oa, 0, dirStartF, dirEndF, fileF,
                   recorder ? &*recorder : nullptr);
  hc.wakeup();

  if (recorder) {
    m_cache->store(path,
                   recorder->ok() ? recorder->take() : std::vector<unsigned char>());
  }
}

void forEachEntry(const std::wstring& path, void* cx, DirStartF* dirStartF,
                  DirEndF* dirEndF, FileF* fileF)
{
  DirectoryWalker().forEachEntry(path, cx, dirStartF, dirEndF, fileF);
}

Directory getFilesAndDirs(const std::wstring& path)
{
  struct Context
  {
    std::stack<Directory*> current;
  };

  Directory root;

  Context cx;
  cx.current.push(&root);

  env::forEachEntry(
      path, &cx,
      [](void* pcx, std::wstring_view path) {
        Context* cx = (Context*)pcx;

        cx->current.top()->dirs.push_back(Directory(path));
        cx->current.push(&cx->current.top()->dirs.back());
      },

      [](void* pcx, std::wstring_view path) {
        Context* cx = (Context*)pcx;
        cx->current.pop();
      },

      [](void* pcx, std::wstring_view path, FILETIME ft, uint64_t s) {
        Context* cx = (Context*)pcx;

        cx->current.top()->files.push_back(File(path, ft, s));
      });

  return root;
}

File::File(std::wstring_view n, FILETIME ft, uint64_t s)
    : name(n.begin(), n.end()), lcname(MOShared::ToLowerCopy(name)), lastModified(ft),
      size(s)
{}

Directory::Directory() {}

Directory::Directory(std::wstring_view n)
    : name(n.begin(), n.end()), lcname(MOShared::ToLowerCopy(name))
{}

void getFilesAndDirsWithFindImpl(const std::wstring& path, Directory& d)
{
  const std::wstring searchString = path + L"\\*";

  WIN32_FIND_DATAW findData;

  HANDLE searchHandle =
      ::FindFirstFileExW(searchString.c_str(), FindExInfoBasic, &findData,
                         FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);

  if (searchHandle != INVALID_HANDLE_VALUE) {
    BOOL result = true;

    while (result) {
      if (findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        if ((wcscmp(findData.cFileName, L".") != 0) &&
            (wcscmp(findData.cFileName, L"..") != 0)) {
          const std::wstring newPath = path + L"\\" + findData.cFileName;
          d.dirs.push_back(Directory(findData.cFileName));
          getFilesAndDirsWithFindImpl(newPath, d.dirs.back());
        }
      } else {
        const auto size =
            (findData.nFileSizeHigh * (MAXDWORD + 1)) + findData.nFileSizeLow;

        d.files.push_back(File(findData.cFileName, findData.ftLastWriteTime, size));
      }

      result = ::FindNextFileW(searchHandle, &findData);
    }
  }

  ::FindClose(searchHandle);
}

Directory getFilesAndDirsWithFind(const std::wstring& path)
{
  Directory d;
  getFilesAndDirsWithFindImpl(path, d);
  return d;
}

}  // namespace env
