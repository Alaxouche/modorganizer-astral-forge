#include "vfstrace.h"

#include "shared/util.h"
#include "thread_utils.h"
#include "usvfsconnector.h"

#include <log.h>

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QStringList>

#include <Windows.h>

#include <algorithm>
#include <chrono>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace MOBase;

namespace
{

// exports of the Astral Forge usvfs, looked up: the official usvfs has none
using TraceStart = BOOL(WINAPI*)();
using TraceSave  = size_t(WINAPI*)(LPCWSTR);

TraceStart traceStart()
{
  static const auto f = reinterpret_cast<TraceStart>(
      GetProcAddress(GetModuleHandleW(L"usvfs_x64.dll"), "usvfsTraceStart"));
  return f;
}

TraceSave traceSave()
{
  static const auto f = reinterpret_cast<TraceSave>(
      GetProcAddress(GetModuleHandleW(L"usvfs_x64.dll"), "usvfsTraceSave"));
  return f;
}

bool turnedOff()
{
  static const bool off = qEnvironmentVariableIsSet("MO2_NO_VFS_PREFETCH");
  return off;
}

constexpr uint64_t MaxFileBytes   = 64ULL << 20;
constexpr uint64_t MaxBudgetBytes = 8ULL << 30;
constexpr ULONGLONG MaxReadMs     = 5 * 60 * 1000;
// a program that does not show up on the VFS by then did not start
constexpr ULONGLONG StartTimeoutMs = 60 * 1000;
constexpr ULONGLONG PollMs         = 1000;
constexpr int MaxLines             = 65536;

struct ListedFile
{
  QString path;
  // when the list was written, -1 when not known
  int64_t size = -1;
};

using FileList = std::vector<ListedFile>;

// a path per line, with its size after a tab once save() has written it
FileList readList(const QString& file)
{
  QFile f(file);
  if (!f.open(QIODevice::ReadOnly)) {
    return {};
  }
  FileList lines;
  while (!f.atEnd()) {
    const QByteArray line = f.readLine().trimmed();
    if (line.isEmpty()) {
      continue;
    }
    ListedFile listed;
    const auto tab = line.lastIndexOf('\t');
    if (tab > 0) {
      bool ok           = false;
      const qint64 size = line.mid(tab + 1).toLongLong(&ok);
      listed.size       = ok ? size : -1;
    }
    listed.path = QString::fromUtf8(tab > 0 ? line.left(tab) : line);
    lines.push_back(std::move(listed));
  }
  return lines;
}

bool writeList(const QString& file, const FileList& lines)
{
  QSaveFile f(file);
  if (!f.open(QIODevice::WriteOnly)) {
    return false;
  }
  for (const ListedFile& line : lines) {
    f.write(line.path.toUtf8());
    if (line.size >= 0) {
      f.write("\t");
      f.write(QByteArray::number(static_cast<qint64>(line.size)));
    }
    f.write("\n");
  }
  return f.commit();
}

// The largest file to read for the budget to reach the end of the list. A program waits
// about as long for the disk to find a small file as a large one: without this, the
// large textures at the beginning used the budget and most files were not read.
uint64_t fileLimit(const FileList& files, uint64_t budget)
{
  std::vector<uint64_t> sizes;
  sizes.reserve(files.size());
  for (const ListedFile& file : files) {
    if (file.size >= 0 && static_cast<uint64_t>(file.size) <= MaxFileBytes) {
      sizes.push_back(static_cast<uint64_t>(file.size));
    }
  }
  std::sort(sizes.begin(), sizes.end());

  uint64_t sum = 0;
  for (size_t i = 0; i < sizes.size(); ++i) {
    sum += sizes[i];
    if (sum > budget) {
      return i > 0 ? sizes[i - 1] : 0;
    }
  }
  return MaxFileBytes;
}

QString listFileOf(const QString& binary)
{
  return VfsTrace::folder() + "/" + QFileInfo(binary).fileName().toLower() + ".txt";
}

}  // namespace

VfsTrace::VfsTrace() = default;

VfsTrace::~VfsTrace()
{
  {
    std::scoped_lock lock(m_Mutex);
    m_Stop = true;
  }
  m_Wake.notify_all();
  if (m_Thread.joinable()) {
    m_Thread.join();
  }
}

QString VfsTrace::folder()
{
  return QCoreApplication::applicationDirPath() + "/logs/vfs-trace";
}

void VfsTrace::programStarting(const QString& binary)
{
  if (turnedOff() || traceStart() == nullptr || traceSave() == nullptr) {
    return;
  }
  if (m_Running && m_Seen && UsvfsConnector::vfsProcesses().empty()) {
    // the program before has just ended and its thread has not noticed yet
    {
      std::scoped_lock lock(m_Mutex);
      m_Stop = true;
    }
    m_Wake.notify_all();
    m_Thread.join();
  }
  if (m_Running) {
    // the list of the program that runs goes on; it has what this one opens too
    log::debug("vfs trace: a program runs on the VFS, its list goes on");
    return;
  }
  if (m_Thread.joinable()) {
    m_Thread.join();
  }

  // a list started while a process of the VFS runs would mix its writes with the
  // new ones: the files are read ahead, no list is kept
  bool tracing = false;
  if (UsvfsConnector::vfsProcesses().empty()) {
    tracing = traceStart()() != FALSE;
  }

  m_Stop    = false;
  m_Seen    = false;
  m_Running = true;
  m_Thread  = MOShared::startSafeThread(
      [this, list = QDir::toNativeSeparators(listFileOf(binary)).toStdWString(),
       tracing] {
        MOShared::SetThisThreadName("VFS read ahead");
        run(list, tracing);
        m_Running = false;
      });
}

void VfsTrace::run(std::wstring listFile, bool tracing)
{
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

  const QString name   = QFileInfo(QString::fromStdWString(listFile)).fileName();
  const FileList files = readList(QString::fromStdWString(listFile));

  MEMORYSTATUSEX memory = {};
  memory.dwLength       = sizeof(memory);
  uint64_t budget       = MaxBudgetBytes;
  if (GlobalMemoryStatusEx(&memory)) {
    budget = std::min<uint64_t>(budget, memory.ullAvailPhys / 2);
  }

  const uint64_t maxFile = fileLimit(files, budget);

  const ULONGLONG started = GetTickCount64();
  ULONGLONG lastCheck     = 0;
  bool seen               = false;
  bool ended              = false;
  bool stopped            = false;

  size_t next        = 0;
  bool reading       = !files.empty();
  uint64_t readBytes = 0;
  int readFiles = 0, skipped = 0, missing = 0;
  std::vector<char> buffer(reading ? 1024 * 1024 : 0);

  auto summary = [&] {
    log::info("vfs trace: read ahead {} of the {} files listed in {} ({} MiB, {} over "
              "{} KiB or past the budget, {} gone) in {:.1f} s",
              readFiles, files.size(), name, readBytes >> 20, skipped, maxFile >> 10,
              missing, (GetTickCount64() - started) / 1000.0);
  };

  for (;;) {
    {
      std::unique_lock lock(m_Mutex);
      if (m_Stop) {
        stopped = true;
        break;
      }
      if (!reading) {
        m_Wake.wait_for(lock, std::chrono::milliseconds(PollMs), [this] {
          return m_Stop.load();
        });
        if (m_Stop) {
          stopped = true;
          break;
        }
      }
    }

    const ULONGLONG now = GetTickCount64();
    if (now - lastCheck >= PollMs) {
      lastCheck = now;
      if (!UsvfsConnector::vfsProcesses().empty()) {
        seen   = true;
        m_Seen = true;
      } else if (seen || now - started > StartTimeoutMs) {
        ended = seen;
        break;
      }
    }

    if (!reading) {
      continue;
    }
    if (next >= files.size() || readBytes >= budget || now - started > MaxReadMs) {
      reading = false;
      summary();
      continue;
    }

    const ListedFile& file = files[next++];
    if (file.size >= 0 && static_cast<uint64_t>(file.size) > maxFile) {
      ++skipped;
      continue;
    }
    const std::wstring path = file.path.toStdWString();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
      ++missing;
      continue;
    }
    LARGE_INTEGER size = {};
    if (!GetFileSizeEx(h, &size) || static_cast<uint64_t>(size.QuadPart) > maxFile ||
        readBytes + static_cast<uint64_t>(size.QuadPart) > budget) {
      ++skipped;
      CloseHandle(h);
      continue;
    }
    // behind the reads of the program; not every system has the hint (Wine)
    FILE_IO_PRIORITY_HINT_INFO hint = {};
    hint.PriorityHint               = IoPriorityHintLow;
    SetFileInformationByHandle(h, FileIoPriorityHintInfo, &hint, sizeof(hint));

    DWORD read = 0;
    while (
        !m_Stop &&
        ReadFile(h, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr) &&
        read > 0) {
    }
    CloseHandle(h);
    readBytes += static_cast<uint64_t>(size.QuadPart);
    ++readFiles;
  }

  if (reading) {
    summary();
  }

  // a program that ended, or the files opened until Mod Organizer closes
  if (tracing && seen && (ended || stopped)) {
    save(listFile, ended);
  }
}

void VfsTrace::save(const std::wstring& listFile, bool readSizes)
{
  const QString list  = QString::fromStdWString(listFile);
  const QString fresh = list + ".new";
  QDir().mkpath(folder());

  const size_t count =
      traceSave()(QDir::toNativeSeparators(fresh).toStdWString().c_str());
  if (count == 0) {
    log::debug("vfs trace: no file was opened through the VFS");
    return;
  }

  FileList lines       = readList(fresh);
  const FileList older = readList(list);
  QFile::remove(fresh);

  // a short run (quit at the menu, a crash) keeps what the runs before read too, after
  // its own files
  if (lines.size() < older.size() / 2) {
    std::unordered_set<QString> listed;
    for (const ListedFile& line : lines) {
      listed.insert(line.path.toLower());
    }
    for (const ListedFile& line : older) {
      if (lines.size() >= MaxLines) {
        break;
      }
      if (listed.insert(line.path.toLower()).second) {
        lines.push_back(line);
      }
    }
  }

  // the sizes, so that the next start knows what to read without asking the disk; when
  // Mod Organizer closes, it does not wait for that and keeps the ones known
  std::unordered_map<QString, int64_t> known;
  if (!readSizes) {
    for (const ListedFile& line : older) {
      known.emplace(line.path.toLower(), line.size);
    }
  }
  for (ListedFile& line : lines) {
    if (readSizes && !m_Stop) {
      WIN32_FILE_ATTRIBUTE_DATA data = {};
      if (GetFileAttributesExW(line.path.toStdWString().c_str(), GetFileExInfoStandard,
                               &data)) {
        line.size =
            (static_cast<int64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
      }
    } else if (const auto it = known.find(line.path.toLower()); it != known.end()) {
      line.size = it->second;
    }
  }

  if (!writeList(list, lines)) {
    log::warn("vfs trace: cannot write {}", list);
    return;
  }
  log::debug("vfs trace: {} files opened through the VFS, {} listed in {}", count,
             lines.size(), list);
}
