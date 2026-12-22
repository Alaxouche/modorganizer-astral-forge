#ifndef MODORGANIZER_COLLECTIONDOWNLOADER_INCLUDED
#define MODORGANIZER_COLLECTIONDOWNLOADER_INCLUDED

#include "nexuscollections.h"

#include <QAbstractListModel>
#include <QAbstractTableModel>
#include <QElapsedTimer>
#include <QHash>
#include <QSortFilterProxyModel>
#include <QTimer>
#include <QWidget>
#include <set>
#include <vector>

class OrganizerCore;
class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QListView;
class QListWidget;
class QProgressBar;
class QPushButton;
class QStackedWidget;
class QTableView;
class QTextBrowser;

// the collections the search found, shown as cards
class CollectionCardModel : public QAbstractListModel
{
  Q_OBJECT

public:
  enum Roles
  {
    SummaryRole = Qt::UserRole + 1
  };

  explicit CollectionCardModel(NexusCollections& client, QObject* parent = nullptr);

  int rowCount(const QModelIndex& parent = {}) const override;
  QVariant data(const QModelIndex& index, int role) const override;

  void clear();
  void append(const std::vector<CollectionSummary>& list);
  const CollectionSummary& at(int row) const { return m_List[row]; }
  NexusCollections& client() const { return m_Client; }

private:
  NexusCollections& m_Client;
  std::vector<CollectionSummary> m_List;

  void imageReady(const QString& url);
};

// the files of the opened revision with what MO2 did of each
class CollectionFileModel : public QAbstractTableModel
{
  Q_OBJECT

public:
  enum Columns
  {
    ColMod = 0,
    ColFile,
    ColVersion,
    ColSize,
    ColStatus,
    ColCount
  };

  enum class Status
  {
    Skipped,
    Missing,
    Queued,
    Requesting,
    Browser,
    Downloading,
    Paused,
    Failed,
    Downloaded,
    Installing,
    Installed
  };

  struct Row
  {
    CollectionFile file;
    bool selected = true;
    Status status = Status::Missing;
    int percent   = 0;
    int download  = -1;  // index in the download manager
    QString detail;      // speed of a download, reason of a failure
  };

  enum Roles
  {
    StatusRole = Qt::UserRole + 1,
    PercentRole,
    SortRole
  };

  using QAbstractTableModel::QAbstractTableModel;

  int rowCount(const QModelIndex& parent = {}) const override;
  int columnCount(const QModelIndex& parent = {}) const override;
  QVariant data(const QModelIndex& index, int role) const override;
  QVariant headerData(int section, Qt::Orientation orientation,
                      int role) const override;
  Qt::ItemFlags flags(const QModelIndex& index) const override;
  bool setData(const QModelIndex& index, const QVariant& value, int role) override;

  void reset(std::vector<Row> rows);
  std::vector<Row>& rows() { return m_Rows; }
  const std::vector<Row>& rows() const { return m_Rows; }
  void rowsChanged();
  void rowChanged(int row);

  static QString statusText(Status status);

private:
  std::vector<Row> m_Rows;
};

// the status filter and the text filter of the file table
class CollectionFileFilter : public QSortFilterProxyModel
{
  Q_OBJECT

public:
  enum class Show
  {
    All,
    Missing,
    Active,
    Done,
    Failed
  };

  using QSortFilterProxyModel::QSortFilterProxyModel;

  void setShow(Show show);
  void setText(const QString& text);

protected:
  bool filterAcceptsRow(int row, const QModelIndex& parent) const override;

private:
  Show m_Show = Show::All;
  QString m_Text;
};

// A window that lists the Nexus collections of the managed game, and downloads and
// installs the files of one of them through the download manager, like Vortex does.
class CollectionDownloader : public QWidget
{
  Q_OBJECT

public:
  CollectionDownloader(OrganizerCore& core, QWidget* parent);

  // opens the files of a collection, as an nxm collection link asks; revision 0 is the
  // latest one
  void openCollection(const QString& slug, int revision);

  // opens a collection file: one from "Export the list as a collection", or the archive
  // of a collection
  void openFile(const QString& path);

protected:
  void closeEvent(QCloseEvent* event) override;

private:
  OrganizerCore& m_Core;
  NexusCollections m_Client;

  QStackedWidget* m_Pages;

  // browse page
  QLabel* m_BrowseTitle;
  QLineEdit* m_Search;
  QComboBox* m_Sort;
  QCheckBox* m_Adult;
  QLabel* m_BrowseStatus;
  QListView* m_Cards;
  CollectionCardModel* m_CardModel;
  QTimer m_SearchDelay;
  int m_Total    = 0;
  bool m_Loading = false;

  // detail page
  QLabel* m_Picture;
  QLabel* m_Name;
  QLabel* m_Byline;
  QTextBrowser* m_Summary;
  QLabel* m_Account;
  QPushButton* m_Download;
  QPushButton* m_Install;
  QPushButton* m_OpenNext;
  QPushButton* m_Skip;
  QCheckBox* m_AutoInstall;
  QCheckBox* m_Optional;
  QProgressBar* m_Overall;
  QLabel* m_Totals;
  QComboBox* m_Show;
  QLineEdit* m_FileSearch;
  QTableView* m_Files;
  CollectionFileModel* m_FileModel;
  CollectionFileFilter* m_FileFilter;
  QLabel* m_ExternalsTitle;
  QListWidget* m_Externals;

  CollectionRevision m_Revision;
  QTimer m_Poll;

  // rows waiting for their download to be asked, in order
  std::vector<int> m_Queue;
  bool m_Running = false;
  // when each row was asked to the download manager
  QHash<int, qint64> m_AskedAt;
  // the row whose Nexus page is open in the browser, for an account without premium
  int m_BrowserRow = -1;
  QElapsedTimer m_Clock;

  bool m_Installing  = false;
  bool m_StopInstall = false;
  // rows whose install was canceled, not offered again in this pass
  std::set<int> m_InstallSkipped;
  // changes each time the rows are replaced
  int m_Generation = 0;
  std::set<std::pair<int, int>> m_InstalledFiles;
  qint64 m_InstalledScan = -1;

  qint64 m_LastBytes = -1;
  qint64 m_LastTime  = 0;
  double m_Speed     = 0;

  QWidget* createBrowsePage();
  QWidget* createDetailPage();
  QString domain() const;
  QString gameName() const;

  void startSearch();
  void loadMore();
  void onSearchDone(int offset, int total, const std::vector<CollectionSummary>& list);
  void onRevisionDone(const CollectionRevision& revision);
  void showRevision();
  // empties the detail page for another collection
  void clearRevision();
  void updatePicture();

  void poll();
  void updateTotals();
  void updateAccount();
  bool premium() const;
  bool loggedIn() const;

  void toggleDownload();
  void fillQueue();
  void advanceQueue();
  void openNextPage();
  void skipCurrent();

  void installDownloaded();
  void startInstalls();
  void installNext();
};

#endif  // MODORGANIZER_COLLECTIONDOWNLOADER_INCLUDED
