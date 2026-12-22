#ifndef MODLISBYPRIORITYPROXY_H
#define MODLISBYPRIORITYPROXY_H

#include <functional>
#include <optional>
#include <set>
#include <vector>

#include <QAbstractProxyModel>
#include <QIcon>
#include <QModelIndex>
#include <QMultiHash>
#include <QSet>
#include <QStringList>
#include <memory>

#include "modinfo.h"
#include "modlistview.h"

class ModList;
class ModListDropInfo;
class Profile;

class ModListByPriorityProxy : public QAbstractProxyModel
{
  Q_OBJECT

public:
  explicit ModListByPriorityProxy(Profile* profile, OrganizerCore& core,
                                  QObject* parent = nullptr);
  ~ModListByPriorityProxy();

  void setProfile(Profile* profile);

  // set the sort order but does not refresh the proxy
  //
  void setSortOrder(Qt::SortOrder order);

  void setSourceModel(QAbstractItemModel* sourceModel) override;

  int rowCount(const QModelIndex& parent = QModelIndex()) const override;
  QModelIndex parent(const QModelIndex& child) const override;
  QModelIndex index(int row, int column,
                    const QModelIndex& parent = QModelIndex()) const override;
  int columnCount(const QModelIndex& index) const override;
  bool hasChildren(const QModelIndex& parent) const override;

  bool canDropMimeData(const QMimeData* data, Qt::DropAction action, int row,
                       int column, const QModelIndex& parent) const override;
  bool dropMimeData(const QMimeData* data, Qt::DropAction action, int row, int column,
                    const QModelIndex& parent) override;

  // Separators can be nested: each holds the mods after it, and the separators after it
  // of a deeper level (ModInfo::separatorLevel). Mods and separators are given by mod
  // index below.

  // tells whether the view shows a separator collapsed
  //
  void setCollapsedCheck(std::function<bool(unsigned int)> isCollapsed);

  // everything inside a separator, nested separators and what they hold included, in
  // the order of the list
  //
  std::vector<unsigned int> descendants(unsigned int separator) const;

  // the names of the separators a separator is in and its own, the outermost first
  //
  QStringList separatorPath(unsigned int separator) const;

  // the mods with what moves along with them: a separator takes its content when the
  // view shows it collapsed, or when it holds other separators
  //
  std::vector<int> withContent(const std::vector<int>& mods) const;

  // moves mods at the end of the ones directly in a separator, or separators, with
  // their content, at the end of it, nested in it
  //
  void moveInto(const std::vector<int>& mods, unsigned int separator);

  // puts a separator inside the one before it at the same depth, if there is one, or
  // takes it out of the one it is in, along with the separators after it there; the
  // order of the list does not change
  //
  bool canNest(unsigned int separator) const;
  void nest(unsigned int separator);
  bool canUnnest(unsigned int separator) const;
  void unnest(unsigned int separator);

  // to call before separators are removed: the separators inside them, which are not,
  // go up by as many levels
  //
  void beforeRemoval(const std::vector<int>& mods);

  QModelIndex mapFromSource(const QModelIndex& sourceIndex) const override;
  QModelIndex mapToSource(const QModelIndex& proxyIndex) const override;

public slots:

  void onDropEnter(const QMimeData* data, bool dropExpanded,
                   ModListView::DropPosition dropPosition);

protected slots:

  void onModelRowsRemoved(const QModelIndex& parent, int first, int last);
  void
  onModelLayoutChanged(const QList<QPersistentModelIndex>& parents = {},
                       LayoutChangeHint hint = LayoutChangeHint::NoLayoutChangeHint);
  void onModelReset();
  void onModelDataChanged(const QModelIndex& topLeft, const QModelIndex& bottomRight,
                          const QVector<int>& roles = QVector<int>());

private:
  // fill the mapping from index to item (required by buildTree), should
  // only be used for full model reset because it destroys existing references
  // to tree items
  //
  void buildMapping();

  // create the actual tree by creating parent/child associations, requires
  // the mapping to be created (by a previous buildMapping call)
  //
  void buildTree();

  struct TreeItem
  {
    ModInfo::Ptr mod;
    unsigned int index;
    std::vector<TreeItem*> children;
    TreeItem* parent;
    // the position in the children of the parent, set with them by buildTree()
    int row = -1;

    TreeItem() : TreeItem(nullptr, -1) {}
    TreeItem(ModInfo::Ptr mod, unsigned int index, TreeItem* parent = nullptr)
        : mod(mod), index(index), parent(parent)
    {}
  };

  TreeItem m_Root;
  std::vector<std::unique_ptr<TreeItem>> m_IndexToItem;

  TreeItem* itemAt(unsigned int modIndex) const
  {
    return modIndex < m_IndexToItem.size() ? m_IndexToItem[modIndex].get() : nullptr;
  }

  // the number of separators an item is in
  static int depth(const TreeItem* item);

  // the first separator directly in an item, or null
  static const TreeItem* firstSeparator(const TreeItem* item);

  // the item shown last inside an item (itself when it is empty), and the one shown
  // after all of it, or null
  static const TreeItem* lastInside(const TreeItem* item);
  const TreeItem* nextAfter(const TreeItem* item) const;

  // the item whose place a move to the end of a separator takes, or null
  const TreeItem* endOf(const TreeItem* separator, bool separators) const;

  // The levels of meta.ini can skip some, after a separator is removed by hand or in a
  // profile with another order. These put each at the depth the tree shows, so that a
  // change starts from what is seen; none in general.
  std::vector<std::pair<int, int>> shownLevels() const;

  // moves items, already with their content, to the place of an item; the separators
  // that are not inside another moved one get this depth
  void moveTo(const std::vector<int>& mods, const TreeItem* place, int newDepth);

private:
  std::function<bool(unsigned int)> m_isCollapsed;
  OrganizerCore& m_core;
  Profile* m_profile;

  Qt::SortOrder m_sortOrder                = Qt::AscendingOrder;
  bool m_dropExpanded                      = false;
  ModListView::DropPosition m_dropPosition = ModListView::DropPosition::OnItem;
};

#endif  // GROUPINGPROXY_H
