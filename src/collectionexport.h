#ifndef MODORGANIZER_COLLECTIONEXPORT_INCLUDED
#define MODORGANIZER_COLLECTIONEXPORT_INCLUDED

// Writes the mods of the current profile as a collection file: the collection.json
// Vortex reads, in a zip. A collection holds no mod, only which file of Nexus each is,
// so what does not come from Nexus is left out, or listed with its address for the
// user to get. The order of the mods becomes conflict rules between the mods that have
// files in common, as Vortex has no list order, and the active plugins are listed in
// load order.
//
// The Collection Downloader opens such a file too, so that a list can be given to
// another user of Mod Organizer without Nexus having it.

#include "nexuscollections.h"
#include <QDialog>
#include <QString>
#include <optional>
#include <vector>

class OrganizerCore;
class QCheckBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QTreeWidget;

class CollectionExportDialog : public QDialog
{
  Q_OBJECT

public:
  CollectionExportDialog(OrganizerCore& core, QWidget* parent = nullptr);

private:
  // a Nexus file of a mod, or a mod from elsewhere
  struct Entry
  {
    QString mod;  // name in the list
    int modId  = 0;
    int fileId = 0;
    QString version;
    QString fileName;     // display name on Nexus, when a download knows it
    QString archive;      // name of the archive
    QString archivePath;  // the archive on the disk, if it is still there
    QString url;          // outside Nexus
    QString author;
    QString domain;
    qint64 size = 0;
    QString tag;
    bool external = false;
    QString md5;
  };

  OrganizerCore& m_core;
  std::vector<Entry> m_entries;
  // the mods that cannot be in a collection
  QStringList m_left;

  QLineEdit* m_name;
  QLineEdit* m_author;
  QPlainTextEdit* m_description;
  QCheckBox* m_rules;
  QCheckBox* m_plugins;
  QCheckBox* m_md5;
  QTreeWidget* m_mods;
  QLabel* m_count;
  QPushButton* m_export;

  void listMods();
  void updateCount();
  void save();
  bool hashArchives(std::vector<Entry>& entries);
  QJsonArray conflictRules(const std::vector<Entry>& entries) const;
};

// a collection.json, from a collection archive or as it is; what is wrong with the file
// in error when nothing is returned
std::optional<CollectionRevision> readCollectionFile(const QString& path,
                                                     QString& error);

#endif  // MODORGANIZER_COLLECTIONEXPORT_INCLUDED
