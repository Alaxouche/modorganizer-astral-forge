#ifndef LINKDEPLOYMENT_H
#define LINKDEPLOYMENT_H

#include <QObject>
#include <QString>
#include <atomic>
#include <filemapping.h>
#include <memory>
#include <mutex>

#include <Windows.h>

class QWinEventNotifier;

// Runs a program without the VFS: the files the VFS would show are hard links made in
// the real folders before it starts, removed when it ends. Heavy tools (DynDOLOD,
// xLODGen, Synthesis) then read the disk directly. It needs the mods and the game on
// the same drive; small single files on another drive (profile files) are copied.
//
// What is there before is noted in a journal in the instance folder before anything
// is changed: the files and folders already in the game folders, and the files moved
// aside because a mod replaces them. When the program ends, or at the next start of
// Mod Organizer after a crash, the journal tells what to undo:
//  - a hard link still shared with its mod file is removed (a file changed in place
//    changed the mod file, as through the VFS),
//  - any other new file was written by the program and goes to overwrite (or the
//    custom overwrite of the program), as through the VFS,
//  - a copy that changed is copied back to its source,
//  - the files moved aside come back and the folders made for the links go.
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

  // Removes the links, as told above, on any thread. Returns false when the journal
  // could not be read; it is then kept.
  bool undeploy();

  // At start: undoes a deployment left by a Mod Organizer that ended while its program
  // ran or crashed. When that program still runs, waits for it to end.
  void recover();

signals:
  // the links of an attached program were removed after it ended
  void undeployed();

private:
  QString m_Journal;
  mutable std::mutex m_Mutex;
  std::atomic<int> m_Phase{0};
  std::atomic<size_t> m_Done{0};
  std::atomic<size_t> m_Total{0};
  HANDLE m_Process              = nullptr;
  QWinEventNotifier* m_Notifier = nullptr;

  void watch(HANDLE process);
  void onProgramEnded();
  // undeploy() with m_Mutex held
  bool undeployLocked();
};

#endif  // LINKDEPLOYMENT_H
