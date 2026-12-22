#ifndef ENV_ENVFS_H
#define ENV_ENVFS_H

#include "thread_utils.h"
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include <windows.h>
#pragma comment(lib, "Synchronization.lib")

namespace env
{

struct File
{
  std::wstring name;
  std::wstring lcname;
  FILETIME lastModified;
  uint64_t size;

  File(std::wstring_view name, FILETIME ft, uint64_t size);
};

struct Directory
{
  std::wstring name;
  std::wstring lcname;

  std::vector<Directory> dirs;
  std::vector<File> files;

  Directory();
  Directory(std::wstring_view name);
};

template <class T>
class ThreadPool
{
public:
  ThreadPool(std::size_t max = 1) { setMax(max); }

  ~ThreadPool() { stopAndJoin(); }

  void setMax(std::size_t n)
  {
    while (m_threads.size() > n) {
      m_threads.pop_back();
    }
    while (m_threads.size() < n) {
      m_threads.emplace_back(this);
    }
  }

  void stopAndJoin()
  {
    for (auto& ti : m_threads) {
      ti.stop = true;
      ti.wakeup();
    }

    for (auto& ti : m_threads) {
      if (ti.thread.joinable()) {
        ti.thread.join();
      }
    }
  }

  // Both used to poll with a 1 ms sleep, which lasts a whole timer tick on Windows,
  // up to 15.6 ms: with thousands of short jobs, a refresh spent most of its time
  // asleep. They now wait for a thread to report that it is free.
  void waitForAll()
  {
    for (;;) {
      const auto freed = m_freed.load();

      bool done = true;
      for (auto& ti : m_threads) {
        if (ti.busy) {
          done = false;
          break;
        }
      }

      if (done) {
        break;
      }

      waitFreed(freed);
    }
  }

  T& request()
  {
    if (m_threads.empty()) {
      std::terminate();
    }

    for (;;) {
      const auto freed = m_freed.load();

      for (auto& ti : m_threads) {
        bool expected = false;

        if (ti.busy.compare_exchange_strong(expected, true)) {
          ti.wakeup();
          return ti.o;
        }
      }

      // returns at once if a thread was freed since the load
      waitFreed(freed);
    }
  }

  template <class F>
  void forEach(F&& f)
  {
    for (auto& ti : m_threads) {
      f(ti.o);
    }
  }

private:
  // WaitOnAddress rather than std::atomic::wait: the latter comes from
  // msvcp140_atomic_wait.dll, which neither MO2 nor every Visual C++ runtime ships;
  // this is the same wait, from Windows itself (and Wine)
  void waitFreed(std::uint64_t seen)
  {
    WaitOnAddress(&m_freed, &seen, sizeof(seen), INFINITE);
  }

  void notifyFreed()
  {
    m_freed.fetch_add(1);
    WakeByAddressAll(&m_freed);
  }

  struct ThreadInfo
  {
    ThreadPool* pool;
    std::thread thread;
    std::atomic<bool> busy;
    T o;

    std::condition_variable cv;
    std::mutex mutex;
    bool ready;

    std::atomic<bool> stop;

    explicit ThreadInfo(ThreadPool* p) : pool(p), busy(true), ready(false), stop(false)
    {
      thread = MOShared::startSafeThread([&] {
        run();
      });
    }

    ~ThreadInfo()
    {
      if (thread.joinable()) {
        stop = true;
        wakeup();
        thread.join();
      }
    }

    void wakeup()
    {
      {
        std::scoped_lock lock(mutex);
        ready = true;
      }

      cv.notify_one();
    }

    void run()
    {
      busy = false;
      pool->notifyFreed();

      while (!stop) {
        std::unique_lock lock(mutex);
        cv.wait(lock, [&] {
          return ready;
        });

        if (stop) {
          break;
        }

        o.run();

        ready = false;
        busy  = false;
        pool->notifyFreed();
      }
    }
  };

  // counts the times a thread was freed, so a waiter can tell it missed none
  std::atomic<std::uint64_t> m_freed{0};
  std::list<ThreadInfo> m_threads;
};

using DirStartF = void(void*, std::wstring_view);
using DirEndF   = void(void*, std::wstring_view);
using FileF     = void(void*, std::wstring_view, FILETIME, uint64_t);

void setHandleCloserThreadCount(std::size_t n);

// What the folders walked by the last refresh held, so that the next one only reads the
// ones that changed: reading 50 000 folders again took 1.1 s and 10 s of processor time
// at each refresh of a large list, asking for their times takes a tenth of it.
//
// Creating, deleting or renaming an entry changes the time of its folder, and the whole
// folder given to the walker is then read again. Writing into a file does not: the size
// and time of a plugin are asked for each time, as the plugin list relies on them, and
// the other files keep the ones they had when the folder was read. A folder that
// changed less than two seconds before it was read is read again the next time, since a
// later change could have the same time.
//
// Each folder is walked by one thread at a time.
class FolderCache
{
public:
  // starts a refresh of the folders inside this one; everything is forgotten when its
  // file system does not keep the times of folders
  void begin(const std::wstring& root);

  // forgets the folders that were not walked since begin()
  void end();

  // the folders replayed from the cache, and read, since begin()
  std::size_t replayed() const { return m_replayed; }
  std::size_t read() const { return m_read; }

private:
  friend class DirectoryWalker;

  // The entries in the order they are given to the callbacks, packed: they are kept for
  // the whole session, for hundreds of thousands of files.
  struct Folder
  {
    std::vector<unsigned char> entries;
    std::uint64_t generation = 0;
  };

  std::mutex m_mutex;
  std::unordered_map<std::wstring, std::shared_ptr<Folder>> m_folders;
  std::uint64_t m_generation = 0;
  bool m_usable              = false;
  std::atomic<std::size_t> m_replayed{0}, m_read{0};

  std::shared_ptr<Folder> find(const std::wstring& path);
  void store(const std::wstring& path, std::vector<unsigned char> entries);
};

class DirectoryWalker
{
public:
  // with a cache, a folder that has not changed since it was last walked with the same
  // cache is given to the callbacks without reading it
  void setCache(FolderCache* cache) { m_cache = cache; }

  void forEachEntry(const std::wstring& path, void* cx, DirStartF* dirStartF,
                    DirEndF* dirEndF, FileF* fileF);

private:
  std::vector<std::unique_ptr<unsigned char[]>> m_buffers;
  FolderCache* m_cache = nullptr;
};

void forEachEntry(const std::wstring& path, void* cx, DirStartF* dirStartF,
                  DirEndF* dirEndF, FileF* fileF);

Directory getFilesAndDirs(const std::wstring& path);
Directory getFilesAndDirsWithFind(const std::wstring& path);

}  // namespace env

#endif  // ENV_ENVFS_H
