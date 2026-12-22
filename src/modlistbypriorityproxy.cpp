#include "modlistbypriorityproxy.h"

#include "log.h"
#include "modinfo.h"
#include "modinfoseparator.h"
#include "modlist.h"
#include "modlistdropinfo.h"
#include "organizercore.h"
#include "profile.h"

#include <algorithm>
#include <set>

ModListByPriorityProxy::ModListByPriorityProxy(Profile* profile, OrganizerCore& core,
                                               QObject* parent)
    : QAbstractProxyModel(parent), m_core(core), m_profile(profile)
{}

ModListByPriorityProxy::~ModListByPriorityProxy() {}

void ModListByPriorityProxy::setSourceModel(QAbstractItemModel* model)
{
  if (sourceModel()) {
    disconnect(sourceModel(), nullptr, this, nullptr);
  }

  QAbstractProxyModel::setSourceModel(model);

  if (sourceModel()) {
    connect(sourceModel(), &QAbstractItemModel::layoutChanged, this,
            &ModListByPriorityProxy::onModelLayoutChanged, Qt::UniqueConnection);
    connect(sourceModel(), &QAbstractItemModel::rowsRemoved, this,
            &ModListByPriorityProxy::onModelRowsRemoved, Qt::UniqueConnection);
    connect(sourceModel(), &QAbstractItemModel::modelReset, this,
            &ModListByPriorityProxy::onModelReset, Qt::UniqueConnection);
    connect(sourceModel(), &QAbstractItemModel::dataChanged, this,
            &ModListByPriorityProxy::onModelDataChanged, Qt::UniqueConnection);

    onModelReset();
  }
}

void ModListByPriorityProxy::setProfile(Profile* profile)
{
  m_profile = profile;
}

void ModListByPriorityProxy::setSortOrder(Qt::SortOrder order)
{
  if (m_sortOrder != order) {
    m_sortOrder = order;
    onModelLayoutChanged();
  }
}

void ModListByPriorityProxy::buildMapping()
{
  m_IndexToItem.clear();
  m_IndexToItem.reserve(ModInfo::getNumMods());
  for (unsigned int index = 0; index < ModInfo::getNumMods(); ++index) {
    m_IndexToItem.push_back(
        std::make_unique<TreeItem>(ModInfo::getByIndex(index), index));
  }
}

void ModListByPriorityProxy::buildTree()
{
  if (!sourceModel())
    return;

  // reset the root
  m_Root = {};

  // clear all children
  for (auto& item : m_IndexToItem) {
    item->children.clear();
  }

  TreeItem* overwrite = nullptr;
  std::vector<TreeItem*> backups;

  // the separators the current position is in, the innermost last, with their levels
  std::vector<std::pair<TreeItem*, int>> open;

  auto fn = [&](const auto& p) {
    auto& [priority, index] = p;
    ModInfo::Ptr modInfo    = ModInfo::getByIndex(index);
    TreeItem* item          = itemAt(index);
    if (item == nullptr) {
      return;
    }

    if (modInfo->isSeparator()) {
      const int level = modInfo->separatorLevel();
      while (!open.empty() && open.back().second >= level) {
        open.pop_back();
      }
      item->parent = open.empty() ? &m_Root : open.back().first;
      item->parent->children.push_back(item);
      open.emplace_back(item, level);
    } else if (modInfo->isOverwrite()) {
      // do not push here, because the overwrite is usually not at the right position
      item->parent = &m_Root;
      overwrite    = item;
    } else if (modInfo->isBackup()) {
      // do not push here, because backups are usually not at the right position
      item->parent = &m_Root;
      backups.push_back(item);
    } else {
      item->parent = open.empty() ? &m_Root : open.back().first;
      item->parent->children.push_back(item);
    }
  };

  auto& ibp = m_profile->getAllIndexesByPriority();
  if (m_sortOrder == Qt::AscendingOrder) {
    std::for_each(ibp.begin(), ibp.end(), fn);
    m_Root.children.insert(m_Root.children.begin(), backups.begin(), backups.end());
    if (overwrite != nullptr) {
      m_Root.children.push_back(overwrite);
    }
  } else {
    std::for_each(ibp.rbegin(), ibp.rend(), fn);
    if (overwrite != nullptr) {
      m_Root.children.insert(m_Root.children.begin(), overwrite);
    }
    m_Root.children.insert(m_Root.children.end(), backups.begin(), backups.end());
  }

  const auto number = [](TreeItem& parent) {
    for (std::size_t i = 0; i < parent.children.size(); ++i) {
      parent.children[i]->row = static_cast<int>(i);
    }
  };
  number(m_Root);
  for (auto& item : m_IndexToItem) {
    number(*item);
  }
}

int ModListByPriorityProxy::depth(const TreeItem* item)
{
  int result = 0;
  for (const TreeItem* p = item->parent; p != nullptr && p->mod; p = p->parent) {
    ++result;
  }
  return result;
}

const ModListByPriorityProxy::TreeItem*
ModListByPriorityProxy::firstSeparator(const TreeItem* item)
{
  for (const TreeItem* child : item->children) {
    if (child->mod->isSeparator()) {
      return child;
    }
  }
  return nullptr;
}

const ModListByPriorityProxy::TreeItem*
ModListByPriorityProxy::lastInside(const TreeItem* item)
{
  while (!item->children.empty()) {
    item = item->children.back();
  }
  return item;
}

const ModListByPriorityProxy::TreeItem*
ModListByPriorityProxy::nextAfter(const TreeItem* item) const
{
  for (; item != nullptr && item->parent != nullptr; item = item->parent) {
    const auto& siblings = item->parent->children;
    if (static_cast<std::size_t>(item->row + 1) < siblings.size()) {
      return siblings[item->row + 1];
    }
  }
  return nullptr;
}

const ModListByPriorityProxy::TreeItem*
ModListByPriorityProxy::endOf(const TreeItem* separator, bool separators) const
{
  const TreeItem* nested = separators ? nullptr : firstSeparator(separator);

  // a move to an item puts what moves above it in ascending priority, below it in
  // descending priority
  if (m_sortOrder == Qt::AscendingOrder) {
    return nested != nullptr ? nested : nextAfter(separator);
  }
  if (nested == nullptr) {
    return lastInside(separator);
  }
  return nested->row > 0 ? separator->children[nested->row - 1] : separator;
}

void ModListByPriorityProxy::setCollapsedCheck(
    std::function<bool(unsigned int)> isCollapsed)
{
  m_isCollapsed = std::move(isCollapsed);
}

std::vector<unsigned int>
ModListByPriorityProxy::descendants(unsigned int separator) const
{
  std::vector<unsigned int> result;
  const auto add = [&result](const TreeItem* item, const auto& self) -> void {
    for (const TreeItem* child : item->children) {
      result.push_back(child->index);
      self(child, self);
    }
  };
  if (const TreeItem* item = itemAt(separator)) {
    add(item, add);
  }
  return result;
}

QStringList ModListByPriorityProxy::separatorPath(unsigned int separator) const
{
  QStringList result;
  for (const TreeItem* item = itemAt(separator); item != nullptr && item->mod;
       item                 = item->parent) {
    // without "_separator"
    result.prepend(item->mod->name().chopped(10));
  }
  return result;
}

std::vector<int> ModListByPriorityProxy::withContent(const std::vector<int>& mods) const
{
  std::vector<int> result;
  std::set<int> seen;
  const auto add = [&](int index) {
    if (seen.insert(index).second) {
      result.push_back(index);
    }
  };
  for (const int index : mods) {
    add(index);
    const TreeItem* item = itemAt(index);
    if (item != nullptr && item->mod->isSeparator() && !item->children.empty() &&
        (firstSeparator(item) != nullptr || (m_isCollapsed && m_isCollapsed(index)))) {
      for (const unsigned int inside : descendants(index)) {
        add(static_cast<int>(inside));
      }
    }
  }
  return result;
}

std::vector<std::pair<int, int>> ModListByPriorityProxy::shownLevels() const
{
  std::vector<std::pair<int, int>> levels;
  for (const auto& item : m_IndexToItem) {
    if (item->mod->isSeparator() && item->mod->separatorLevel() != depth(item.get())) {
      levels.emplace_back(item->index, depth(item.get()));
    }
  }
  return levels;
}

void ModListByPriorityProxy::moveTo(const std::vector<int>& mods, const TreeItem* place,
                                    int newDepth)
{
  if (place == nullptr) {
    return;
  }

  const std::set<int> moved(mods.begin(), mods.end());
  ModList::SeparatorLevels levels = shownLevels();
  for (const int index : mods) {
    const TreeItem* item = itemAt(index);
    if (item == nullptr || !item->mod->isSeparator()) {
      continue;
    }
    // below the outermost separator that moves with this one
    int below = 0;
    int up    = 0;
    for (const TreeItem* p = item->parent; p != nullptr && p->mod; p = p->parent) {
      ++up;
      if (moved.contains(static_cast<int>(p->index))) {
        below = up;
      }
    }
    levels.emplace_back(index, newDepth + below);
  }

  m_core.modList()->changeModPriority(mods, m_profile->getModPriority(place->index),
                                      levels);
}

void ModListByPriorityProxy::moveInto(const std::vector<int>& mods,
                                      unsigned int separator)
{
  const TreeItem* target = itemAt(separator);
  if (target == nullptr || !target->mod->isSeparator()) {
    return;
  }

  const std::vector<int> all = withContent(mods);
  for (const TreeItem* p = target; p != nullptr && p->mod; p = p->parent) {
    if (std::find(all.begin(), all.end(), static_cast<int>(p->index)) != all.end()) {
      // not into itself
      return;
    }
  }

  const bool separators = std::any_of(mods.begin(), mods.end(), [this](int index) {
    const TreeItem* item = itemAt(index);
    return item != nullptr && item->mod->isSeparator();
  });
  moveTo(all, endOf(target, separators), depth(target) + 1);
}

bool ModListByPriorityProxy::canNest(unsigned int separator) const
{
  const TreeItem* item = itemAt(separator);
  return item != nullptr && item->parent != nullptr && item->mod->isSeparator() &&
         item->row > 0 && item->parent->children[item->row - 1]->mod->isSeparator() &&
         depth(item) < ModInfoSeparator::MaxLevel;
}

void ModListByPriorityProxy::nest(unsigned int separator)
{
  if (!canNest(separator)) {
    return;
  }
  const TreeItem* item = itemAt(separator);

  ModList::SeparatorLevels levels = shownLevels();
  levels.emplace_back(separator, depth(item) + 1);
  for (const unsigned int inside : descendants(separator)) {
    if (itemAt(inside)->mod->isSeparator()) {
      levels.emplace_back(inside, depth(itemAt(inside)) + 1);
    }
  }
  m_core.modList()->setSeparatorLevels(levels);
}

bool ModListByPriorityProxy::canUnnest(unsigned int separator) const
{
  const TreeItem* item = itemAt(separator);
  return item != nullptr && item->mod->isSeparator() && depth(item) > 0;
}

void ModListByPriorityProxy::unnest(unsigned int separator)
{
  if (!canUnnest(separator)) {
    return;
  }
  const TreeItem* item = itemAt(separator);

  ModList::SeparatorLevels levels = shownLevels();
  for (std::size_t i = item->row; i < item->parent->children.size(); ++i) {
    const TreeItem* sibling = item->parent->children[i];
    if (!sibling->mod->isSeparator()) {
      continue;
    }
    levels.emplace_back(sibling->index, depth(sibling) - 1);
    for (const unsigned int inside : descendants(sibling->index)) {
      if (itemAt(inside)->mod->isSeparator()) {
        levels.emplace_back(inside, depth(itemAt(inside)) - 1);
      }
    }
  }
  m_core.modList()->setSeparatorLevels(levels);
}

void ModListByPriorityProxy::beforeRemoval(const std::vector<int>& mods)
{
  const std::set<int> removed(mods.begin(), mods.end());
  ModList::SeparatorLevels levels;
  for (const auto& item : m_IndexToItem) {
    if (!item->mod->isSeparator() || removed.contains(static_cast<int>(item->index))) {
      continue;
    }
    int up = 0;
    for (const TreeItem* p = item->parent; p != nullptr && p->mod; p = p->parent) {
      if (removed.contains(static_cast<int>(p->index))) {
        ++up;
      }
    }
    if (up > 0) {
      levels.emplace_back(item->index, depth(item.get()) - up);
    }
  }
  if (!levels.empty()) {
    const ModList::SeparatorLevels shown = shownLevels();
    levels.insert(levels.begin(), shown.begin(), shown.end());
    m_core.modList()->setSeparatorLevels(levels, false);
  }
}

void ModListByPriorityProxy::onModelRowsRemoved(const QModelIndex& parent, int first,
                                                int last)
{
  onModelReset();
}

void ModListByPriorityProxy::onModelLayoutChanged(const QList<QPersistentModelIndex>&,
                                                  LayoutChangeHint hint)
{
  emit layoutAboutToBeChanged();
  auto persistent = persistentIndexList();
  buildTree();

  QModelIndexList toPersistent;
  for (auto& idx : persistent) {
    // we can still access the TreeItem* because we did not destroy them
    auto* item = static_cast<TreeItem*>(idx.internalPointer());
    toPersistent.append(createIndex(item->row, idx.column(), item));
  }
  changePersistentIndexList(persistent, toPersistent);

  emit layoutChanged({}, hint);
}

void ModListByPriorityProxy::onModelReset()
{
  beginResetModel();
  buildMapping();
  buildTree();
  endResetModel();
}

void ModListByPriorityProxy::onModelDataChanged(const QModelIndex& topLeft,
                                                const QModelIndex& bottomRight,
                                                const QVector<int>& roles)
{
  QModelIndex proxyTopLeft = mapFromSource(topLeft);
  if (!proxyTopLeft.isValid()) {
    return;
  }

  if (topLeft == bottomRight) {
    emit dataChanged(proxyTopLeft, proxyTopLeft);
  } else {
    QModelIndex proxyBottomRight = mapFromSource(bottomRight);
    emit dataChanged(proxyTopLeft, proxyBottomRight);
  }
}

QModelIndex ModListByPriorityProxy::mapFromSource(const QModelIndex& sourceIndex) const
{
  if (!sourceIndex.isValid()) {
    return QModelIndex();
  }

  auto* item = itemAt(sourceIndex.row());
  if (item == nullptr) {
    return QModelIndex();
  }
  return createIndex(item->row, sourceIndex.column(), item);
}

QModelIndex ModListByPriorityProxy::mapToSource(const QModelIndex& proxyIndex) const
{
  if (!proxyIndex.isValid()) {
    return QModelIndex();
  }
  auto* item = static_cast<TreeItem*>(proxyIndex.internalPointer());

  return sourceModel()->index(item->index, proxyIndex.column());
}

int ModListByPriorityProxy::rowCount(const QModelIndex& parent) const
{
  if (!parent.isValid()) {
    return m_Root.children.size();
  }

  auto* item = static_cast<TreeItem*>(parent.internalPointer());

  if (item->mod->isSeparator()) {
    return item->children.size();
  }

  return 0;
}

int ModListByPriorityProxy::columnCount(const QModelIndex& index) const
{
  return sourceModel()->columnCount(mapToSource(index));
}

QModelIndex ModListByPriorityProxy::parent(const QModelIndex& child) const
{
  if (!child.isValid()) {
    return QModelIndex();
  }

  auto* item = static_cast<TreeItem*>(child.internalPointer());

  if (!item->parent || item->parent == &m_Root) {
    return QModelIndex();
  }

  return createIndex(item->parent->row, 0, item->parent);
}

bool ModListByPriorityProxy::hasChildren(const QModelIndex& parent) const
{
  if (!parent.isValid()) {
    return m_Root.children.size() > 0;
  }
  auto* item = static_cast<TreeItem*>(parent.internalPointer());
  return item->children.size() > 0;
}

bool ModListByPriorityProxy::canDropMimeData(const QMimeData* data,
                                             Qt::DropAction action, int row, int column,
                                             const QModelIndex& parent) const
{
  ModListDropInfo dropInfo(data, m_core);

  if (!dropInfo.isValid() || dropInfo.isLocalFileDrop()) {
    return QAbstractProxyModel::canDropMimeData(data, action, row, column, parent);
  }

  if (dropInfo.isModDrop()) {
    bool hasSeparator          = false;
    unsigned int firstRowIndex = -1;

    int firstRowPriority = Profile::MaximumPriority;
    for (auto sourceRow : dropInfo.rows()) {
      hasSeparator = hasSeparator || ModInfo::getByIndex(sourceRow)->isSeparator();
      if (m_sortOrder == Qt::AscendingOrder &&
              m_profile->getModPriority(sourceRow) < firstRowPriority ||
          m_sortOrder == Qt::DescendingOrder &&
              m_profile->getModPriority(sourceRow) > firstRowPriority) {
        firstRowIndex    = sourceRow;
        firstRowPriority = m_profile->getModPriority(sourceRow);
      }
    }

    bool firstRowSeparator =
        firstRowIndex != -1 && ModInfo::getByIndex(firstRowIndex)->isSeparator();

    // a separator that moves with its content cannot go into itself
    if (hasSeparator && parent.isValid()) {
      const std::vector<int> moved = withContent(dropInfo.rows());
      for (auto* p                   = static_cast<TreeItem*>(parent.internalPointer());
           p != nullptr && p->mod; p = p->parent) {
        const bool moves = std::find(moved.begin(), moved.end(),
                                     static_cast<int>(p->index)) != moved.end();
        // one that moves alone can go down among its own mods
        if (moves && (row == -1 || moved.size() > dropInfo.rows().size())) {
          return false;
        }
      }
    }

    // row = -1 and valid parent means we're dropping onto an item, we don't want to
    // drop items into their own separator
    if (row == -1 && parent.isValid()) {
      auto* parentItem = static_cast<TreeItem*>(parent.internalPointer());
      for (auto row : dropInfo.rows()) {
        const auto* item = itemAt(row);
        if (item != nullptr && item->parent == parentItem) {
          return false;
        }
      }
    }

    // first row is a separator, we can drop it anywhere
    if (firstRowSeparator) {
      return QAbstractProxyModel::canDropMimeData(data, action, row, column, parent);
    }
  }

  // the row may be outside of the children list if we insert at the end
  if (!parent.isValid() && row >= m_Root.children.size()) {
    return false;
  }

  return QAbstractProxyModel::canDropMimeData(data, action, row, column, parent);
}

bool ModListByPriorityProxy::dropMimeData(const QMimeData* data, Qt::DropAction action,
                                          int row, int column,
                                          const QModelIndex& parent)
{
  // we need to fix the source model row if we are dropping at a
  // given priority (not a local file)
  const ModListDropInfo dropInfo(data, m_core);
  auto* target =
      parent.isValid() ? static_cast<TreeItem*>(parent.internalPointer()) : nullptr;

  if (dropInfo.isLocalFileDrop()) {
    return sourceModel()->dropMimeData(data, action, target ? target->index : -1,
                                       column, QModelIndex());
  }

  const bool ascending = m_sortOrder == Qt::AscendingOrder;
  const bool hasSeparator =
      dropInfo.isModDrop() &&
      std::any_of(dropInfo.rows().begin(), dropInfo.rows().end(), [](int row) {
        return ModInfo::getByIndex(row)->isSeparator();
      });

  // the item whose priority the drop takes, and the separator it goes in (null for
  // none)
  const TreeItem* place = nullptr;
  const TreeItem* into  = target;

  if (row >= 0) {
    const auto& siblings  = target ? target->children : m_Root.children;
    const TreeItem* above = row > 0 && static_cast<std::size_t>(row) <= siblings.size()
                                ? siblings[row - 1]
                                : nullptr;
    const bool aboveIsGroup =
        above != nullptr && above->mod->isSeparator() && !above->children.empty();

    // dropping just below an expanded separator
    //
    // by default, Qt consider it's a drop at the end of that separator
    // but we want to make it a drop at the beginning
    const bool justInside = aboveIsGroup && m_dropExpanded &&
                            m_dropPosition == ModListView::DropPosition::BelowItem;
    if (justInside) {
      into = above;
    }

    if (ascending) {
      if (justInside) {
        place = above->children.front();
      } else if (static_cast<std::size_t>(row) < siblings.size()) {
        place = siblings[row];
      } else if (target != nullptr) {
        place = nextAfter(target);
      }
    } else if (row == 0) {
      // above the first item of a separator: just after the separator itself
      place = target;
    } else if (aboveIsGroup && !justInside) {
      // drop below a collapsed separator or at the end of an expanded separator, above
      // the next item
      place = lastInside(above);
    } else {
      place = above;
    }
  }

  // row < 0 and valid parent means we are dropping into an item, which can only be a
  // separator since dropping into non-separators is disabled
  //
  // mods go at the end of the ones directly in it, separators at the end of it
  else if (target != nullptr) {
    place = endOf(target, hasSeparator);
  }

  if (!hasSeparator) {
    return sourceModel()->dropMimeData(data, action, place ? place->index : -1, column,
                                       QModelIndex());
  }

  // a separator dropped onto another goes in it; dropped between the mods of one, it
  // splits it, unless that one holds separators already
  const std::vector<int> moved = withContent(dropInfo.rows());
  while (into != nullptr && std::find(moved.begin(), moved.end(),
                                      static_cast<int>(into->index)) != moved.end()) {
    // a separator going down among its own mods stays where it is nested
    into = into->parent != nullptr && into->parent->mod ? into->parent : nullptr;
  }
  int newDepth = 0;
  if (into != nullptr) {
    const bool nests = row < 0 || firstSeparator(into) != nullptr;
    newDepth         = depth(into) + (nests ? 1 : 0);
  }
  moveTo(moved, place, newDepth);
  return false;
}

QModelIndex ModListByPriorityProxy::index(int row, int column,
                                          const QModelIndex& parent) const
{
  if (!hasIndex(row, column, parent)) {
    return QModelIndex();
  }

  const TreeItem* parentItem;
  if (!parent.isValid()) {
    parentItem = &m_Root;
  } else {
    parentItem = static_cast<TreeItem*>(parent.internalPointer());
  }

  return createIndex(row, column, parentItem->children[row]);
}

void ModListByPriorityProxy::onDropEnter(const QMimeData*, bool dropExpanded,
                                         ModListView::DropPosition dropPosition)
{
  m_dropExpanded = dropExpanded;
  m_dropPosition = dropPosition;
}
