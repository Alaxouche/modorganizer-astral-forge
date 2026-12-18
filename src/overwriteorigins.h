#ifndef OVERWRITEORIGINS_H
#define OVERWRITEORIGINS_H

#include <QDialog>
#include <QHash>
#include <QLabel>
#include <QPushButton>
#include <QString>
#include <QTreeWidget>
#include <mutex>

class OrganizerCore;

// Which program wrote each file of the overwrite folder. The folder is listed before a
// program starts and again when it ends: what is new or changed was written by it.
// That is kept in overwrite-origins.json in the instance folder, not in overwrite, so
// that it never ends up in a mod. Files written by no program Mod Organizer started,
// or before this was kept, are told by their path when it is a known tool's.
class OverwriteOrigins
{
public:
  // a file's size and write time
  struct Stamp
  {
    qint64 size;
    qint64 time;
    bool operator==(const Stamp&) const = default;
  };
  using Snapshot = QHash<QString, Stamp>;  // lower case relative path

  OverwriteOrigins(QString overwritePath, QString journalPath);

  // lists the overwrite folder, on any thread
  Snapshot snapshot() const;

  // notes as written by the program the files that are new or changed since `before`;
  // on any thread
  void record(const Snapshot& before, const QString& program);

  // the program that wrote a file of overwrite (relative path): the one noted, else
  // the tool its path belongs to, else empty
  QString programOf(const QString& relativePath) const;

  // forgets the files that are no longer in overwrite
  void prune();

  const QString& overwritePath() const { return m_Overwrite; }

private:
  QString m_Overwrite;
  QString m_Journal;
  mutable std::mutex m_Mutex;
  QHash<QString, QString> m_Programs;  // lower case relative path, program
  bool m_Loaded = false;

  void loadLocked();
  void saveLocked() const;
};

// Lists the files of overwrite by the program that wrote them and moves the checked
// groups each to a mod of their own, "<program> Output" by default.
class OverwriteSortDialog : public QDialog
{
  Q_OBJECT

public:
  OverwriteSortDialog(OrganizerCore& core, OverwriteOrigins& origins,
                      QWidget* parent = nullptr);

private:
  OrganizerCore& m_core;
  OverwriteOrigins& m_origins;
  QLabel* m_summary;
  QTreeWidget* m_list;
  QPushButton* m_move;

  void fill();
  void moveChecked();
};

#endif  // OVERWRITEORIGINS_H
