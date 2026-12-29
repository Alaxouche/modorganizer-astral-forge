#ifndef MODORGANIZER_VFSTRACE_INCLUDED
#define MODORGANIZER_VFSTRACE_INCLUDED

#include <QString>

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

// Reads ahead the files a program read the last time it ran on the VFS.
//
// When a program starts on the VFS with no other program running on it, usvfs starts a
// list of the files its processes open to read through the VFS (usvfsTraceStart, an
// export of the Astral Forge usvfs, looked up). Once they all ended, the list is kept
// in logs/vfs-trace/<program>.txt, the first file opened first. The next time the same
// program starts, a thread reads those files in that order while it loads, at a low I/O
// priority, so that it finds them in memory: within half the free memory (8 GiB at
// most), files over 64 MiB left out (archives the game reads only parts of), five
// minutes at most, and it stops when the program ends.
//
// MO2_NO_VFS_PREFETCH turns both off. Nothing happens with a usvfs without the exports.
class VfsTrace
{
public:
  VfsTrace();
  ~VfsTrace();

  VfsTrace(const VfsTrace&)            = delete;
  VfsTrace& operator=(const VfsTrace&) = delete;

  // before the VFS starts a program: starts the list when no program runs on the VFS,
  // and reads ahead what the program read the last time
  void programStarting(const QString& binary);

  // the folder of the lists
  static QString folder();

private:
  // waits for the processes of the VFS to end, reading ahead meanwhile, then keeps
  // the list (when this one started it)
  void run(std::wstring listFile, bool tracing);
  void save(const std::wstring& listFile, bool readSizes);

  std::thread m_Thread;
  std::atomic<bool> m_Running{false};
  // the program was seen in the VFS
  std::atomic<bool> m_Seen{false};
  std::mutex m_Mutex;
  std::condition_variable m_Wake;
  std::atomic<bool> m_Stop{false};
};

#endif  // MODORGANIZER_VFSTRACE_INCLUDED
