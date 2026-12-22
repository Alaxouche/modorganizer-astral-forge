#ifndef CONFLICTMAPDIALOG_H
#define CONFLICTMAPDIALOG_H

#include "shared/fileregisterfwd.h"

#include <QAbstractTableModel>
#include <QDialog>
#include <QHash>
#include <QString>
#include <optional>
#include <vector>

class OrganizerCore;
class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QTreeView;
class QTreeWidget;
class QTreeWidgetItem;

// The files several mods provide: which mod wins each, over which others, and which
// were hidden. Read once from the directory structure; the names are shared by the
// rows, for a large list has more than 100,000 of them.
class ConflictMapModel : public QAbstractTableModel
{
  Q_OBJECT

public:
  enum Columns
  {
    ColFile = 0,
    ColFolder,
    ColWinner,
    ColLosers,
    ColCount
  };

  struct Provider
  {
    MOShared::OriginID origin = -1;
    bool archive              = false;
    bool hidden               = false;
  };

  struct Row
  {
    int folder = 0;
    QString name;
    // the one the game sees first, then the others by descending priority; the hidden
    // ones at the end
    std::vector<Provider> providers;

    bool hasHidden() const { return !providers.empty() && providers.back().hidden; }
    int visibleCount() const;
  };

  // what the rows shown must match; -1 and empty for anything
  struct Filter
  {
    QString text;
    QString extensions;  // separated by |
    int winner      = -1;
    int loser       = -1;
    bool hiddenOnly = false;
  };

  explicit ConflictMapModel(OrganizerCore& core, QObject* parent = nullptr);

  void load();
  void setFilter(const Filter& filter);

  int rowCount(const QModelIndex& parent = {}) const override;
  int columnCount(const QModelIndex& parent = {}) const override;
  QVariant data(const QModelIndex& index, int role) const override;
  QVariant headerData(int section, Qt::Orientation orientation,
                      int role) const override;
  void sort(int column, Qt::SortOrder order) override;

  const std::vector<Row>& all() const { return m_Rows; }
  const Row& at(int shownRow) const { return m_Rows[m_Shown[shownRow]]; }
  QString pathOf(const Row& row) const;
  QString originName(MOShared::OriginID id) const { return m_Origins.value(id).name; }
  QString originPath(MOShared::OriginID id) const { return m_Origins.value(id).path; }
  // whether files can be hidden in it: a mod, not the game nor overwrite
  bool isMod(MOShared::OriginID id) const { return m_Origins.value(id).isMod; }

  // the position in row.providers of those that keep one of them from winning
  std::vector<size_t> above(const Row& row, size_t provider) const;

private:
  struct Origin
  {
    QString name;
    QString path;
    int priority = 0;
    bool isMod   = false;
  };

  OrganizerCore& m_Core;
  std::vector<Row> m_Rows;
  std::vector<QString> m_Folders;
  std::vector<int> m_Shown;
  QHash<MOShared::OriginID, Origin> m_Origins;
  Filter m_Filter;
  int m_SortColumn          = ColFolder;
  Qt::SortOrder m_SortOrder = Qt::AscendingOrder;

  bool matches(const Row& row) const;
  void rebuildShown();
  QString losersText(const Row& row) const;
};

// The conflict map: the mods and those they overwrite on the left, the files on the
// right. The winner of a file is chosen there: the file is hidden (.mohidden) in the
// mods that would win over the chosen one, and can be shown again.
class ConflictMapDialog : public QDialog
{
  Q_OBJECT

public:
  ConflictMapDialog(OrganizerCore& core, QWidget* parent = nullptr);

signals:
  // files of a mod were hidden or shown again
  void originModified(int originID);
  // the user wants to see a mod in the list
  void goToMod(const QString& name);

private:
  OrganizerCore& m_Core;
  ConflictMapModel* m_Model;
  QTreeWidget* m_Pairs;
  QLineEdit* m_PairsFilter;
  QTreeView* m_Files;
  QLineEdit* m_Text;
  QComboBox* m_Type;
  QCheckBox* m_HiddenOnly;
  QLabel* m_Count;
  QTreeWidget* m_Providers;
  QPushButton* m_MakeWin;
  QPushButton* m_Restore;

  void reload();
  void fillPairs();
  void applyFilter();
  void showProviders();
  void updateButtons();
  void filesMenu(const QPoint& pos);
  void pairsMenu(const QPoint& pos);
  std::vector<ConflictMapModel::Row> selectedRows() const;
  // the position of a mod in the ones with the file, if it can be made to win
  std::optional<size_t> canWin(const ConflictMapModel::Row& row,
                               MOShared::OriginID origin) const;
  void makeWin(MOShared::OriginID origin);
  void restoreHidden();
  void finishChange(const std::vector<MOShared::OriginID>& changed);
  void exportCsv();
};

#endif  // CONFLICTMAPDIALOG_H
