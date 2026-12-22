#ifndef MODORGANIZER_HOMETAB_INCLUDED
#define MODORGANIZER_HOMETAB_INCLUDED

// Tab of the right pane that sums the instance up in cards: the mods and plugins with
// what is left of the plugin limits, the mods behind their Nexus version, the
// notifications, the last crashes of the game and the space on the disks. Nothing is
// read while the tab is not shown, and the disks are read on a pool thread.

#include "skselogstab.h"
#include <QFutureWatcher>
#include <QList>
#include <QWidget>
#include <vector>

class OrganizerCore;
class QGridLayout;
class QLabel;
class QPushButton;

class HomeTab : public QWidget
{
  Q_OBJECT

public:
  HomeTab(OrganizerCore& core, QWidget* parent = nullptr);

  // the tab was selected: the cards are filled again
  void activated();

  // how many notifications there are
  void setNotifications(std::size_t count);

signals:
  void showPlugins();
  void showUpdates();
  void showNotifications();
  void showCrashes();
  void showConflicts();
  void showDownloads();
  void exportCollection();

protected:
  void resizeEvent(QResizeEvent* e) override;

private:
  struct Card
  {
    QWidget* frame;
    QLabel* value;
    QLabel* detail;
    QPushButton* button;
  };

  struct Drive
  {
    QString root;
    qint64 total = 0;
    qint64 free  = 0;
  };

  // what is read on the pool thread
  struct DiskFacts
  {
    std::vector<Drive> drives;
    qint64 downloadBytes = 0;
    int downloadFiles    = 0;
    int overwriteFiles   = 0;
    std::vector<SkseLogsTab::Crash> crashes;
  };

  OrganizerCore& m_core;
  QGridLayout* m_grid;
  std::vector<Card> m_cards;
  int m_columns = 0;
  Card m_mods, m_plugins, m_updates, m_problems, m_crashes, m_disk;
  std::size_t m_notifications = 0;
  qint64 m_modBytes           = 0;
  QFutureWatcher<DiskFacts> m_reading;

  Card addCard(const QString& title, const QString& button);
  void placeCards();
  void fillList();
  void fillNotifications();
  void readDisks();
  void showDiskFacts();
};

#endif  // MODORGANIZER_HOMETAB_INCLUDED
