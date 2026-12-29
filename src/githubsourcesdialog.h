#ifndef GITHUBSOURCESDIALOG_H
#define GITHUBSOURCESDIALOG_H

#include "githubsources.h"

#include <QDialog>

#include <atomic>
#include <deque>
#include <memory>
#include <vector>

class OrganizerCore;
class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QTreeWidget;
class QTreeWidgetItem;

// Lists where each archive of the downloads folder comes from, finds the GitHub release
// behind those whose .meta file has no source, and writes it. Such a source is what
// Wabbajack needs to download the file for the users of a list. Nothing is written
// before the button is used.
class GitHubSourcesDialog : public QDialog
{
  Q_OBJECT

public:
  // with names, only shows these downloads at first
  GitHubSourcesDialog(OrganizerCore& core, const QStringList& names = {},
                      QWidget* parent = nullptr);
  ~GitHubSourcesDialog();

private:
  struct Row
  {
    githubsources::Download download;
    // the mod installed from it, and the repository its web page names
    QString mod;
    QString modRepo;
    // the repository to look in, empty when there is none to try
    QString key;
    QByteArray sha256;
    githubsources::Match match;
    // what goes on or went wrong
    QString note;
    bool busy             = false;
    QTreeWidgetItem* item = nullptr;
  };

  // a file waiting for its hash, to compare with the releases of a repository
  struct Hashing
  {
    int row;
    GitHubReleases::Repo repo;
    std::function<void(const githubsources::Match&)> done;
  };

  // the search of the repository of a file by its name
  struct Search
  {
    int row;
    QStringList repos;
  };

  OrganizerCore& m_core;
  GitHubReleases& m_releases;
  std::shared_ptr<std::atomic<bool>> m_stop;
  std::vector<Row> m_rows;
  QStringList m_only;
  std::deque<Hashing> m_hashing;
  bool m_hashRunning = false;
  std::deque<Search> m_searches;
  bool m_searchRunning = false;
  // answers of a scan before the last one are dropped
  int m_generation = 0;

  QLabel* m_summary;
  QComboBox* m_show;
  QLineEdit* m_filter;
  QTreeWidget* m_list;
  QLabel* m_limit;
  QCheckBox* m_auto;
  QCheckBox* m_webPages;
  QPushButton* m_write;
  QPushButton* m_search;
  QPushButton* m_setRepo;
  QPushButton* m_check;

  void startScan();
  void showRows(std::vector<githubsources::Download> downloads);
  void updateRow(int row);
  void updateFilter();
  void updateSummary();
  void updateButtons();
  void updateLimit();
  bool isShown(const Row& row) const;
  std::vector<int> selectedRows() const;
  std::vector<int> checkedRows() const;

  // looks for the file in the releases of the repository of the row
  void lookUp(int row);
  void compare(int row, GitHubReleases::Repo repo,
               std::function<void(const githubsources::Match&)> done);
  void hashNext();

  void searchSelected();
  void searchNext();
  void tryNextRepo();

  void setRepoOfSelected();
  void checkSelected();
  void writeChecked();
};

// Lists the files of the releases of a repository and downloads the ones chosen.
class GitHubFilesDialog : public QDialog
{
  Q_OBJECT

public:
  GitHubFilesDialog(OrganizerCore& core, const GitHubLink& link,
                    QWidget* parent = nullptr);

  // Asks for a link when none is given. The file of a direct link is downloaded, the
  // files of a repository or of a release are listed.
  static void downloadFrom(OrganizerCore& core, QWidget* parent, QString link = {});

private:
  OrganizerCore& m_core;
  GitHubLink m_link;
  QLabel* m_status;
  QTreeWidget* m_list;
  QPushButton* m_download;

  void showRepo(GitHubReleases::Repo repo);
  void downloadSelected();
};

#endif  // GITHUBSOURCESDIALOG_H
