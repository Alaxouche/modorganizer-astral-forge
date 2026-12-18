#ifndef VFSACTIVITYDIALOG_H
#define VFSACTIVITYDIALOG_H

#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QLabel>
#include <QTreeWidget>

class OrganizerCore;

// What the programs running in the VFS ask of it, read from the counters usvfs writes
// when the file usvfs_stats.enable is next to its DLL: per hook, per path and per mod
// the paths belong to. The counters slow the hooks down a little and the file must not
// be left in a list that is compiled for Wabbajack, so they are off by default and the
// dialog turns them on and off.
class VfsActivityDialog : public QDialog
{
  Q_OBJECT

public:
  VfsActivityDialog(OrganizerCore& core, QWidget* parent = nullptr);

private:
  OrganizerCore& m_core;
  QCheckBox* m_enable;
  QComboBox* m_files;
  QLabel* m_summary;
  QTreeWidget* m_hooks;
  QTreeWidget* m_paths;
  QTreeWidget* m_mods;

  static QString enableFile();
  static QString statsFolder();

  void listFiles();
  void load();
  void loadHooks(const QString& csvPath);
  void loadPaths(const QString& tsvPath);
  void clearFiles();

  // the mod a path the program asked for comes from, as the directory structure has it
  QString originOf(QString path) const;
};

#endif  // VFSACTIVITYDIALOG_H
