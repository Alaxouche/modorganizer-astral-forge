#ifndef LINKDEPLOYMENT_H
#define LINKDEPLOYMENT_H

#include <QFuture>
#include <QObject>
#include <QString>
#include <atomic>
#include <filemapping.h>
#include <memory>
#include <mutex>
#include <vector>

#include <Windows.h>

class QWinEventNotifier;

// Runs a program without the VFS: the files the VFS would show are hard links made in
// the real folders before it starts, removed when it ends. Heavy tools (DynDOLOD,
// xLODGen, Synthesis) then read the disk directly. It needs the mods and the game on
// the same drive; small single files on another drive (profile files) are copied.
//
// What is there before is noted in a journal in the instance folder before anything
// is changed: the time, the files and folders already in the game folders, and the
// files moved aside because a mod replaces them. When the program ends (and the
// programs it started that still run), or at the next start of Mod Organizer after a
// crash, the journal tells what to undo:
//  - a hard link still shared with its mod file is removed (a file changed in place
//    changed the mod file, as through the VFS),
//  - a file made or written since the links were made was written by the program and
//    goes to the folder that receives new files there (overwrite, or the custom
//    overwrite of the program), as through the VFS; where none does, it stays,
//  - an older file that is not shared (a link whose mod file was replaced meanwhile)
//    is never deleted: it goes to linked-leftovers in the instance folder,
//  - a profile file changed by both the program and Mod Organizer keeps Mod
//    Organizer's version, the program's goes next to it (.linked-run),
//  - a copy that changed is copied back to its source,
//  - the files moved aside come back and the folders made for the links go.
// A named object per game folder keeps a second Mod Organizer from linking there too.
class LinkDeployment : public QObject
{
  Q_OBJECT

public:
  explicit LinkDeployment(QString instanceFolder);
  ~LinkDeployment();

  // whether links are in place, or a journal left by a crash waits to be undone
  bool active() const;

  // "Linking files 123/4567" and the like while deploying or undeploying, else empty
  QString progressText() const;

  // Makes the links of the mapping, on any thread. On failure, undoes what it did and
  // throws with the reason.
  void deploy(const MappingType& mapping);

  // the program that runs on the links: they are removed when it ends (main thread)
  void attach(HANDLE process);

  // whether the attached program has ended (or none is attached)
  bool programEnded() const;

  // Removes the links, as told above, on any thread. Returns false when some could
  // not be removed; the journal is then kept.
  bool undeploy();

  struct Finished
  {
    // a program started by the one that ended, still running: nothing was removed
    HANDLE child = nullptr;
    bool removed = false;
  };
  // after the program ended, on any thread: undeploy(), unless it left a program
  // running
  Finished finish();
  // waits for that program instead (main thread)
  void followChild(const Finished& finished);

  // At start: undoes a deployment left by a Mod Organizer that ended while its program
  // ran or crashed. When that program still runs, waits for it to end.
  void recover();

signals:
  // the links of an attached program were removed after it ended
  void undeployed();

private:
  QString m_Journal;
  QString m_Leftovers;
  mutable std::mutex m_Mutex;
  std::atomic<int> m_Phase{0};
  std::atomic<size_t> m_Done{0};
  std::atomic<size_t> m_Total{0};
  HANDLE m_Process              = nullptr;
  QWinEventNotifier* m_Notifier = nullptr;
  // the program watched last, whose children are looked for when it ends
  std::atomic<DWORD> m_WatchedPid{0};
  std::atomic<ULONGLONG> m_WatchedCreated{0};
  QFuture<Finished> m_Pending;
  std::vector<HANDLE> m_Locks;

  bool lockFolders(const std::vector<std::wstring>& roots);
  void unlockFolders();
  void follow(HANDLE process);
  void watch(HANDLE process);
  void onProgramEnded();
  // undeploy() with m_Mutex held
  bool undeployLocked();
};

#endif  // LINKDEPLOYMENT_H
