#ifndef DOWNLOADCLEANUPDIALOG_H
#define DOWNLOADCLEANUPDIALOG_H

#include <QDateTime>
#include <QDialog>
#include <QFutureWatcher>
#include <QHash>
#include <QLabel>
#include <QPushButton>
#include <QTreeWidget>
#include <vector>

class OrganizerCore;

// Finds in the downloads folder what can go: the older versions of a Nexus file (same
// game, mod and file name in their .meta, a newer file id kept) and files with the
// same content (same size, then same MD5). An archive a mod was installed from is
// listed unchecked. What is checked goes to the Recycle Bin with its .meta.
class DownloadCleanupDialog : public QDialog
{
  Q_OBJECT

public:
  DownloadCleanupDialog(OrganizerCore& core, QWidget* parent = nullptr);
  ~DownloadCleanupDialog();

  struct Archive
  {
    QString path;
    QString name;
    qint64 size = 0;
    QDateTime time;
    QString game;
    int modID  = 0;
    int fileID = 0;
    QString nexusName;
    QString version;
    // the mod installed from it, empty when none
    QString usedBy;
  };

  struct Group
  {
    QString title;
    Archive kept;
    std::vector<Archive> others;
  };

  // reads the folder; usedBy maps a lower case file name to the mod installed from it
  static std::vector<Group> scan(const QString& folder,
                                 const QHash<QString, QString>& usedBy);

private:
  OrganizerCore& m_core;
  QLabel* m_summary;
  QTreeWidget* m_list;
  QPushButton* m_remove;
  QFutureWatcher<std::vector<Group>> m_scan;

  void startScan();
  void showGroups(const std::vector<Group>& groups);
  void updateSummary();
  void removeChecked();
};

#endif  // DOWNLOADCLEANUPDIALOG_H
