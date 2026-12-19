#ifndef MO_REGISTER_FILESORIGIN_INCLUDED
#define MO_REGISTER_FILESORIGIN_INCLUDED

#include "fileregisterfwd.h"

#include <cstdint>

namespace MOShared
{

// represents a mod or the data directory, providing files to the tree
class FilesOrigin
{
public:
  FilesOrigin();

  FilesOrigin(OriginID ID, const std::wstring& name, const std::wstring& path,
              int priority, boost::shared_ptr<FileRegister> fileRegister,
              boost::shared_ptr<OriginConnection> originConnection);

  // noncopyable
  FilesOrigin(const FilesOrigin&)            = delete;
  FilesOrigin& operator=(const FilesOrigin&) = delete;

  // sets priority for this origin (does not automatically refresh
  // the structure)
  void setPriority(int priority);

  int getPriority() const { return m_Priority; }

  void setName(const std::wstring& name);
  const std::wstring& getName() const { return m_Name; }

  OriginID getID() const { return m_ID; }

  const std::wstring& getPath() const { return m_Path; }

  std::vector<FileEntryPtr> getFiles() const;
  FileEntryPtr findFile(FileIndex index) const;

  size_t fileCount() const
  {
    std::scoped_lock lock(m_Mutex);
    return m_Files.size();
  }

  void enable(bool enabled, DirectoryStats& stats);
  void enable(bool enabled);

  bool isDisabled() const { return m_Disabled; }

  void addFile(FileIndex index)
  {
    std::scoped_lock lock(m_Mutex);
    m_Files.insert(index);
  }

  void removeFile(FileIndex index);

  // the files of the folder of the origin and their total size, as counted the last
  // time the folder was read; archives are not opened, they count as files
  void resetDiskStats()
  {
    m_DiskFiles = 0;
    m_DiskBytes = 0;
  }
  void addDiskFile(uint64_t size)
  {
    ++m_DiskFiles;
    m_DiskBytes += size;
  }
  uint64_t diskFiles() const { return m_DiskFiles; }
  uint64_t diskBytes() const { return m_DiskBytes; }

  bool containsArchive(std::wstring archiveName);

private:
  OriginID m_ID;
  bool m_Disabled;
  std::set<FileIndex> m_Files;
  std::wstring m_Name;
  std::wstring m_Path;
  int m_Priority;
  boost::weak_ptr<FileRegister> m_FileRegister;
  boost::weak_ptr<OriginConnection> m_OriginConnection;
  mutable std::mutex m_Mutex;
  // written by the one thread that reads the folder
  uint64_t m_DiskFiles = 0;
  uint64_t m_DiskBytes = 0;
};

}  // namespace MOShared

#endif  // MO_REGISTER_FILESORIGIN_INCLUDED
