#include "modlistview.h"
#include <QMessageBox>
#include <QMimeData>
#include <QProgressDialog>
#include <QProxyStyle>
#include <QThread>
#include <QUrl>
#include <QtConcurrent/QtConcurrentRun>

#include <widgetutility.h>

#include "downloadmanager.h"
#include "filesystemutilities.h"
#include "profile.h"
#include <report.h>
#include <utility.h>

#include "ui_mainwindow.h"

#include "copyeventfilter.h"
#include "filterlist.h"
#include "genericicondelegate.h"
#include "log.h"
#include "mainwindow.h"
#include "modconflicticondelegate.h"
#include "modcontenticondelegate.h"
#include "modelutils.h"
#include "modflagicondelegate.h"
#include "modlist.h"
#include "modlistbypriorityproxy.h"
#include "modlistcontextmenu.h"
#include "modlistdropinfo.h"
#include "modlistsortproxy.h"
#include "modlistversiondelegate.h"
#include "modlistviewactions.h"
#include "organizercore.h"
#include "shared/directoryentry.h"
#include "shared/fileentry.h"
#include "shared/filesorigin.h"

using namespace MOBase;
using namespace MOShared;

// delegate to remove indentation for mods when using collapsible
// separator
//
// the delegate works by removing the indentation of the child items
// before drawing, but unfortunately this normally breaks event
// handling (e.g. checkbox, edit, etc.), so we also need to override
// the visualRect() function from the mod list view.
//
class ModListStyledItemDelegate : public QStyledItemDelegate
{
  ModListView* m_view;

public:
  ModListStyledItemDelegate(ModListView* view) : QStyledItemDelegate(view), m_view(view)
  {}

  void initStyleOption(QStyleOptionViewItem* option,
                       const QModelIndex& index) const override
  {
    // the parent version always overwrite the background brush, so
    // we need to save it and restore it
    auto backgroundColor = option->backgroundBrush.color();
    QStyledItemDelegate::initStyleOption(option, index);

    if (backgroundColor.isValid()) {
      option->backgroundBrush = backgroundColor;
    }
  }

  void paint(QPainter* painter, const QStyleOptionViewItem& option,
             const QModelIndex& index) const override
  {
    QStyleOptionViewItem opt(option);

    // remove items indentaiton when using collapsible separators
    if (index.column() == 0 && m_view->isUnindented(index)) {
      opt.rect.adjust(-m_view->indentation(), 0, 0, 0);
    }

    // compute required color from children, otherwise fallback to the
    // color from the model, and draw the background here
    auto color = m_view->markerColor(index);
    if (!color.isValid()) {
      color = index.data(Qt::BackgroundRole).value<QColor>();
    }
    opt.backgroundBrush = color;

    // we need to find the background color to compute the ideal text color
    // but the mod list view uses alternate color so we need to find the
    // right color
    auto bg = opt.palette.base().color();
    if (opt.features & QStyleOptionViewItem::Alternate) {
      bg = opt.palette.alternateBase().color();
    }

    // compute ideal foreground color for some rows
    if (color.isValid()) {
      if (((index.column() == ModList::COL_NAME ||
            index.column() == ModList::COL_PRIORITY) &&
           ModInfo::getByIndex(index.data(ModList::IndexRole).toInt())
               ->isSeparator()) ||
          index.column() == ModList::COL_NOTES) {

        // combine the color with the background and then find the "ideal" text color
        const auto a = color.alpha() / 255.;
        int r        = (1 - a) * bg.red() + a * color.red(),
            g        = (1 - a) * bg.green() + a * color.green(),
            b        = (1 - a) * bg.blue() + a * color.blue();
        opt.palette.setBrush(QPalette::Text,
                             ColorSettings::idealTextColor(QColor(r, g, b)));
      }
    }

    QStyledItemDelegate::paint(painter, opt, index);
  }
};

class ModListViewMarkingScrollBar : public ViewMarkingScrollBar
{
  ModListView* m_view;

public:
  ModListViewMarkingScrollBar(ModListView* view)
      : ViewMarkingScrollBar(view, ModList::ScrollMarkRole), m_view(view)
  {}

  QColor color(const QModelIndex& index) const override
  {
    auto color = m_view->markerColor(index);
    if (!color.isValid()) {
      color = ViewMarkingScrollBar::color(index);
    }
    return color;
  }
};

ModListView::ModListView(QWidget* parent)
    : QTreeView(parent), m_core(nullptr), m_sortProxy(nullptr),
      m_byPriorityProxy(nullptr), m_byCategoryProxy(nullptr), m_byNexusIdProxy(nullptr),
      m_markers{{}, {}, {}, {}, {}, {}},
      m_scrollbar(new ModListViewMarkingScrollBar(this))
{
  setVerticalScrollBar(m_scrollbar);
  MOBase::setCustomizableColumns(this);
  setAutoExpandDelay(750);

  setItemDelegate(new ModListStyledItemDelegate(this));

  connect(this, &ModListView::doubleClicked, this, &ModListView::onDoubleClicked);
  connect(this, &ModListView::customContextMenuRequested, this,
          &ModListView::onCustomContextMenuRequested);

  // the timeout is pretty small because its main purpose is to avoid
  // refreshing multiple times when calling expandAll() or collapseAll()
  // which emit a lots of expanded/collapsed signals in a very small
  // time window
  m_refreshMarkersTimer.setInterval(50);
  m_refreshMarkersTimer.setSingleShot(true);
  connect(&m_refreshMarkersTimer, &QTimer::timeout, [=] {
    refreshMarkersAndPlugins();
  });

  installEventFilter(new CopyEventFilter(this, [=](auto& index) {
    QVariant mIndex = index.data(ModList::IndexRole);
    QString name    = index.data(Qt::DisplayRole).toString();
    if (mIndex.isValid() && hasCollapsibleSeparators()) {
      ModInfo::Ptr info = ModInfo::getByIndex(mIndex.toInt());
      if (info->isSeparator()) {
        name = "[" + name + "]";
      }
    } else if (model()->hasChildren(index)) {
      name = "[" + name + "]";
    }
    return name;
  }));
}

void ModListView::refresh()
{
  m_markerCache.clear();
  m_scrollbar->invalidateMarks();
  updateGroupByProxy();
}

void ModListView::onProfileChanged(Profile* oldProfile, Profile* newProfile)
{
  const auto perProfileSeparators =
      m_core->settings().interface().collapsibleSeparatorsPerProfile();

  // save expanded/collapsed state of separators
  if (oldProfile && perProfileSeparators) {
    auto& collapsed = m_collapsed[m_byPriorityProxy];
    oldProfile->storeSetting("UserInterface", "collapsed_separators",
                             QStringList(collapsed.begin(), collapsed.end()));
  }

  m_sortProxy->setProfile(newProfile);
  m_byPriorityProxy->setProfile(newProfile);

  if (newProfile && perProfileSeparators) {
    auto collapsed =
        newProfile->setting("UserInterface", "collapsed_separators", QStringList())
            .toStringList();
    m_collapsed[m_byPriorityProxy] = {collapsed.begin(), collapsed.end()};
  }
}

bool ModListView::hasCollapsibleSeparators() const
{
  return groupByMode() == GroupByMode::SEPARATOR;
}

int ModListView::sortColumn() const
{
  return m_sortProxy ? m_sortProxy->sortColumn() : -1;
}

Qt::SortOrder ModListView::sortOrder() const
{
  return m_sortProxy ? m_sortProxy->sortOrder() : Qt::AscendingOrder;
}

bool ModListView::isFilterActive() const
{
  return m_sortProxy && m_sortProxy->isFilterActive();
}

ModListView::GroupByMode ModListView::groupByMode() const
{
  if (m_sortProxy == nullptr) {
    return GroupByMode::NONE;
  } else if (m_sortProxy->sourceModel() == m_byPriorityProxy) {
    return GroupByMode::SEPARATOR;
  } else if (m_sortProxy->sourceModel() == m_byCategoryProxy) {
    return GroupByMode::CATEGORY;
  } else if (m_sortProxy->sourceModel() == m_byNexusIdProxy) {
    return GroupByMode::NEXUS_ID;
  } else {
    return GroupByMode::NONE;
  }
}

ModListViewActions& ModListView::actions() const
{
  return *m_actions;
}

std::optional<unsigned int> ModListView::nextMod(unsigned int modIndex) const
{
  const QModelIndex start = indexModelToView(m_core->modList()->index(modIndex, 0));

  auto index = start;

  for (;;) {
    index = nextIndex(index);

    if (index == start || !index.isValid()) {
      // wrapped around, give up
      break;
    }

    modIndex = index.data(ModList::IndexRole).toInt();

    ModInfo::Ptr mod = ModInfo::getByIndex(modIndex);

    // skip overwrite, backups and separators
    if (mod->isOverwrite() || mod->isBackup() || mod->isSeparator()) {
      continue;
    }

    return modIndex;
  }

  return {};
}

std::optional<unsigned int> ModListView::prevMod(unsigned int modIndex) const
{
  const QModelIndex start = indexModelToView(m_core->modList()->index(modIndex, 0));

  auto index = start;

  for (;;) {
    index = prevIndex(index);

    if (index == start || !index.isValid()) {
      // wrapped around, give up
      break;
    }

    modIndex = index.data(ModList::IndexRole).toInt();

    // skip overwrite, backups and separators
    ModInfo::Ptr mod = ModInfo::getByIndex(modIndex);
    if (mod->isOverwrite() || mod->isBackup() || mod->isSeparator()) {
      continue;
    }

    return modIndex;
  }

  return {};
}

void ModListView::invalidateFilter()
{
  m_sortProxy->invalidate();
}

void ModListView::setFilterText(const QString& text, bool showAuthors)
{
  if (showAuthors && header()->isSectionHidden(ModList::COL_AUTHOR)) {
    header()->setSectionHidden(ModList::COL_AUTHOR, false);
    m_sortProxy->setColumnVisible(ModList::COL_AUTHOR, true);
  }
  ui.filter->setText(text);
}

void ModListView::setFilterCriteria(
    const std::vector<ModListSortProxy::Criteria>& criteria)
{
  m_sortProxy->setCriteria(criteria);
}

void ModListView::setFilterOptions(ModListSortProxy::FilterMode mode,
                                   ModListSortProxy::SeparatorsMode sep)
{
  m_sortProxy->setOptions(mode, sep);
}

bool ModListView::isModVisible(unsigned int index) const
{
  return m_sortProxy->filterMatchesMod(ModInfo::getByIndex(index),
                                       m_core->currentProfile()->modEnabled(index));
}

bool ModListView::isModVisible(ModInfo::Ptr mod) const
{
  return m_sortProxy->filterMatchesMod(
      mod, m_core->currentProfile()->modEnabled(ModInfo::getIndex(mod->name())));
}

QModelIndex ModListView::indexModelToView(const QModelIndex& index) const
{
  return ::indexModelToView(index, this);
}

QModelIndexList ModListView::indexModelToView(const QModelIndexList& index) const
{
  return ::indexModelToView(index, this);
}

QModelIndex ModListView::indexViewToModel(const QModelIndex& index) const
{
  return ::indexViewToModel(index, m_core->modList());
}

QModelIndexList ModListView::indexViewToModel(const QModelIndexList& index) const
{
  return ::indexViewToModel(index, m_core->modList());
}

QModelIndex ModListView::nextIndex(const QModelIndex& index) const
{
  auto* model = index.model();
  if (!model) {
    return {};
  }

  if (model->rowCount(index) > 0) {
    return model->index(0, index.column(), index);
  }

  // the one after it, or after the closest separator around it that is not the last
  for (auto current = index; current.isValid(); current = current.parent()) {
    const auto parent = current.parent();
    if (current.row() + 1 < model->rowCount(parent)) {
      return model->index(current.row() + 1, index.column(), parent);
    }
  }

  return model->index(0, index.column());
}

QModelIndex ModListView::prevIndex(const QModelIndex& index) const
{
  if (index.row() == 0 && index.parent().isValid()) {
    return index.parent();
  }

  auto* model = index.model();
  if (!model) {
    return {};
  }

  const int count = model->rowCount(index.parent());
  auto prev =
      model->index((index.row() + count - 1) % count, index.column(), index.parent());

  while (model->rowCount(prev) > 0) {
    prev = model->index(model->rowCount(prev) - 1, index.column(), prev);
  }

  return prev;
}

QModelIndexList ModListView::indexesInside(const QModelIndex& index) const
{
  // the children are those of the first column
  return flatIndex(model(), index.column(), index.sibling(index.row(), 0));
}

bool ModListView::isUnindented(const QModelIndex& index) const
{
  if (!hasCollapsibleSeparators() || !index.isValid() || !index.parent().isValid()) {
    return false;
  }
  const auto modIndex = index.data(ModList::IndexRole);
  return !modIndex.isValid() || !ModInfo::getByIndex(modIndex.toInt())->isSeparator();
}

std::pair<QModelIndex, QModelIndexList> ModListView::selected() const
{
  return {indexViewToModel(currentIndex()),
          indexViewToModel(selectionModel()->selectedRows())};
}

void ModListView::setSelected(const QModelIndex& current,
                              const QModelIndexList& selected)
{
  setCurrentIndex(indexModelToView(current));
  for (auto idx : selected) {
    selectionModel()->select(indexModelToView(idx),
                             QItemSelectionModel::Select | QItemSelectionModel::Rows);
  }
}

void ModListView::scrollToAndSelect(const QModelIndex& index)
{
  scrollToAndSelect(QModelIndexList{index});
}

void ModListView::scrollToAndSelect(const QModelIndexList& indexes,
                                    const QModelIndex& current)
{
  // focus, scroll to and select
  if (!current.isValid() && indexes.isEmpty()) {
    return;
  }
  scrollTo(current.isValid() ? current : indexes.first());
  setCurrentIndex(current.isValid() ? current : indexes.first());
  QItemSelection selection;
  for (auto& idx : indexes) {
    selection.select(idx, idx);
  }
  selectionModel()->select(selection,
                           QItemSelectionModel::Select | QItemSelectionModel::Rows);
  QTimer::singleShot(50, [=] {
    setFocus();
  });
}

void ModListView::refreshExpandedItems()
{
  // expanding a row lays the view out again and sizes the columns to their
  // contents over every row; with a layout pending, expand only records the row
  // and the view is laid out once
  scheduleDelayedItemsLayout();

  auto* model           = m_sortProxy->sourceModel();
  const auto& collapsed = m_collapsed[model];
  const auto expand     = [&](const QModelIndex& parent, const auto& self) -> void {
    const int rows = model->rowCount(parent);
    for (int i = 0; i < rows; ++i) {
      const auto idx = model->index(i, 0, parent);
      if (parent.isValid() && model->rowCount(idx) == 0) {
        // the mods, most of the rows
        continue;
      }
      if (!collapsed.contains(idx.data(Qt::DisplayRole).toString())) {
        setExpanded(m_sortProxy->mapFromSource(idx), true);
      }
      self(idx, self);
    }
  };
  expand(QModelIndex(), expand);
}

void ModListView::onModPrioritiesChanged(const QModelIndexList& indices)
{
  // expand separator whose priority has changed and parents
  for (auto index : indices) {
    auto idx = indexModelToView(index);
    if (hasCollapsibleSeparators() && model()->hasChildren(idx)) {
      setExpanded(idx, true);
    }
    for (auto parent = idx.parent(); parent.isValid(); parent = parent.parent()) {
      setExpanded(parent, true);
    }
  }

  setOverwriteMarkers(selectionModel()->selectedRows());
}

void ModListView::onModInstalled(const QString& modName)
{
  unsigned int index = ModInfo::getIndex(modName);

  if (index == UINT_MAX) {
    return;
  }

  QModelIndex qIndex = indexModelToView(m_core->modList()->index(index, 0));

  if (hasCollapsibleSeparators()) {
    for (auto parent = qIndex.parent(); parent.isValid(); parent = parent.parent()) {
      setExpanded(parent, true);
    }
  }

  scrollToAndSelect(qIndex);
}

void ModListView::onModFilterActive(bool filterActive)
{
  ui.clearFilters->setVisible(filterActive);
  if (filterActive) {
    setStyleSheet("QTreeView { border: 2px ridge #f00; }");
    ui.counter->setStyleSheet("QLCDNumber { border: 2px ridge #f00; }");
  } else if (ui.groupBy->currentIndex() != GroupBy::NONE) {
    setStyleSheet("QTreeView { border: 2px ridge #337733; }");
    ui.counter->setStyleSheet("");
  } else {
    setStyleSheet("");
    ui.counter->setStyleSheet("");
  }
}

ModListView::ModCounters ModListView::counters() const
{
  ModCounters c;

  // the flags of each mod were asked here and never used; asking them runs the
  // conflict check of every mod after each refresh
  for (unsigned int index = 0; index < ModInfo::getNumMods(); ++index) {
    auto info = ModInfo::getByIndex(index);

    const bool enabled = m_core->currentProfile()->modEnabled(index);
    const bool visible = m_sortProxy->filterMatchesMod(info, enabled);

    if (info->isBackup()) {
      c.backup++;
      if (visible)
        c.visible.backup++;
    } else if (info->isForeign()) {
      c.foreign++;
      if (visible)
        c.visible.foreign++;
    } else if (info->isSeparator()) {
      c.separator++;
      if (visible)
        c.visible.separator++;
    } else if (!info->isOverwrite()) {
      c.regular++;
      if (visible)
        c.visible.regular++;
      if (enabled) {
        c.active++;
        if (visible)
          c.visible.active++;
      }
    }
  }

  return c;
}

void ModListView::updateModCount()
{
  const auto c = counters();

  ui.counter->display(c.visible.active);
  ui.counter->setToolTip(tr("<table cellspacing=\"5\">"
                            "<tr><th>Type</th><th>All</th><th>Visible</th>"
                            "<tr><td>Enabled mods:&emsp;</td><td align=right>%1 / "
                            "%2</td><td align=right>%3 / %4</td></tr>"
                            "<tr><td>Unmanaged/DLCs:&emsp;</td><td "
                            "align=right>%5</td><td align=right>%6</td></tr>"
                            "<tr><td>Mod backups:&emsp;</td><td align=right>%7</td><td "
                            "align=right>%8</td></tr>"
                            "<tr><td>Separators:&emsp;</td><td align=right>%9</td><td "
                            "align=right>%10</td></tr>"
                            "</table>")
                             .arg(c.active)
                             .arg(c.regular)
                             .arg(c.visible.active)
                             .arg(c.visible.regular)
                             .arg(c.foreign)
                             .arg(c.visible.foreign)
                             .arg(c.backup)
                             .arg(c.visible.backup)
                             .arg(c.separator)
                             .arg(c.visible.separator));
}

void ModListView::refreshFilters()
{
  auto [current, sourceRows] = selected();

  setCurrentIndex(QModelIndex());
  m_filters->refresh();

  setSelected(current, sourceRows);
}

void ModListView::onExternalFolderDropped(const QUrl& url, int priority)
{
  setWindowState(Qt::WindowActive);

  QFileInfo fileInfo(url.toLocalFile());

  GuessedValue<QString> name;
  name.setFilter(&fixDirectoryName);
  name.update(fileInfo.fileName(), GUESS_PRESET);

  do {
    bool ok;
    name.update(
        QInputDialog::getText(this, tr("Copy Folder..."),
                              tr("This will copy the content of %1 to a new mod.\n"
                                 "Please enter the name:")
                                  .arg(fileInfo.fileName()),
                              QLineEdit::Normal, name, &ok),
        GUESS_USER);
    if (!ok) {
      return;
    }
  } while (name->isEmpty());

  if (m_core->modList()->getMod(name) != nullptr) {
    reportError(tr("A mod with this name already exists."));
    return;
  }

  IModInterface* newMod = m_core->createMod(name);
  if (!newMod) {
    return;
  }

  // TODO: this is currently a silent copy, which can take some time, but there is
  // no clean method to do this in uibase
  if (!copyDir(fileInfo.absoluteFilePath(), newMod->absolutePath(), true)) {
    return;
  }

  m_core->refresh();

  const auto index = ModInfo::getIndex(name);
  if (priority != -1) {
    m_core->modList()->changeModPriority(index, priority);
  }

  scrollToAndSelect(indexModelToView(m_core->modList()->index(index, 0)));
}

void ModListView::onForeignItemsDropped(const QByteArray& data, int priority)
{
  QMimeData mime;
  mime.setData(ModListDropInfo::ItemsMime, data);
  bool mods = false;
  std::vector<ModListDropInfo::Item> items;
  if (!ModListDropInfo::foreignItems(&mime, mods, items)) {
    return;
  }

  activateWindow();
  QStringList missing;

  if (!mods) {
    // downloads of the other window: installed here, in their order
    int next = priority;
    for (const auto& item : items) {
      if (!QFileInfo(item.path).isFile()) {
        missing.append(item.name);
        continue;
      }
      log::info("installing {} dropped from another Mod Organizer window", item.path);
      m_core->installArchive(item.path, next, false, nullptr);
      if (next != -1) {
        ++next;
      }
    }
    if (!missing.isEmpty()) {
      QMessageBox::warning(this, tr("Install"),
                           tr("These archives no longer exist:") + "\n\n" +
                               missing.join("\n"));
    }
    return;
  }

  // mods of the other window: their folders are copied here, meta.ini included, in
  // their order and with their enabled state
  const QDir modsDir(m_core->settings().paths().mods());
  QStringList skipped;
  std::vector<const ModListDropInfo::Item*> todo;
  for (const auto& item : items) {
    // the name comes from another program: a folder of the mods folder, nothing else
    QString checkedName = item.name;
    if (!fixDirectoryName(checkedName) || checkedName != item.name) {
      log::warn("dropped mod '{}' ignored, not a mod name", item.name);
      missing.append(item.name);
      continue;
    }
    if (!QFileInfo(item.path).isDir()) {
      missing.append(item.name);
    } else if (m_core->modList()->getMod(item.name) != nullptr ||
               modsDir.exists(item.name)) {
      skipped.append(item.name);
    } else {
      todo.push_back(&item);
    }
  }

  std::vector<const ModListDropInfo::Item*> copied;
  if (!todo.empty()) {
    QProgressDialog progress(this);
    progress.setWindowTitle(tr("Copy mods"));
    progress.setRange(0, static_cast<int>(todo.size()));
    progress.setMinimumDuration(300);
    progress.setWindowModality(Qt::WindowModal);

    DownloadManager::startDisableDirWatcher();
    for (std::size_t i = 0; i < todo.size(); ++i) {
      if (progress.wasCanceled()) {
        break;
      }
      const auto* item = todo[i];
      progress.setLabelText(
          tr("Copying %1 (%2 of %3)").arg(item->name).arg(i + 1).arg(todo.size()));
      progress.setValue(static_cast<int>(i));

      // the copy runs on a pool thread so the window keeps painting
      const QString source = item->path;
      const QString target = modsDir.filePath(item->name);
      QFuture<bool> copy   = QtConcurrent::run([source, target] {
        return copyDir(source, target, false);
      });
      while (!copy.isFinished()) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        QThread::msleep(15);
      }
      if (copy.result()) {
        copied.push_back(item);
      } else {
        // the folder did not exist before: a partial copy would look like a mod
        log::error("cannot copy '{}' to '{}'", source, target);
        QDir(target).removeRecursively();
        missing.append(item->name);
      }
    }
    progress.setValue(static_cast<int>(todo.size()));
    DownloadManager::endDisableDirWatcher();
  }

  if (!copied.empty()) {
    log::info("copied {} mod(s) dropped from another Mod Organizer window",
              copied.size());
    m_core->refresh();

    int next = priority;
    QList<unsigned int> enable;
    for (const auto* item : copied) {
      const unsigned int index = ModInfo::getIndex(item->name);
      if (index == UINT_MAX) {
        continue;
      }
      if (next != -1) {
        m_core->modList()->changeModPriority(index, next++);
      }
      if (item->enabled) {
        enable.append(index);
      }
    }
    if (!enable.isEmpty() && m_core->currentProfile() != nullptr) {
      m_core->currentProfile()->setModsEnabled(enable, {});
    }
    const unsigned int last = ModInfo::getIndex(copied.back()->name);
    if (last != UINT_MAX) {
      scrollToAndSelect(indexModelToView(m_core->modList()->index(last, 0)));
    }
  }

  QStringList report;
  if (!skipped.isEmpty()) {
    report.append(tr("Already in this list, not copied:") + "\n" + skipped.join("\n"));
  }
  if (!missing.isEmpty()) {
    report.append(tr("Not copied (missing or failed):") + "\n" + missing.join("\n"));
  }
  if (!report.isEmpty()) {
    QMessageBox::warning(this, tr("Copy mods"), report.join("\n\n"));
  }
}

bool ModListView::moveSelection(int key)
{
  auto rows = selectionModel()->selectedRows();
  const QPersistentModelIndex current(key == Qt::Key_Up ? rows.first() : rows.last());

  int offset = key == Qt::Key_Up ? -1 : 1;
  if (m_sortProxy->sortOrder() == Qt::DescendingOrder) {
    offset = -offset;
  }

  m_core->modList()->shiftModsPriority(indexViewToModel(rows), offset);
  selectionModel()->setCurrentIndex(current, QItemSelectionModel::NoUpdate);
  scrollTo(current);

  return true;
}

bool ModListView::removeSelection()
{
  m_actions->removeMods(indexViewToModel(selectionModel()->selectedRows()));
  return true;
}

bool ModListView::toggleSelectionState()
{
  if (!selectionModel()->hasSelection()) {
    return true;
  }
  return m_core->modList()->toggleState(
      indexViewToModel(selectionModel()->selectedRows()));
}

void ModListView::updateGroupByProxy()
{
  int groupIndex      = ui.groupBy->currentIndex();
  auto* previousModel = m_sortProxy->sourceModel();

  QAbstractItemModel* nextModel = m_core->modList();
  if (groupIndex == GroupBy::CATEGORY) {
    nextModel = m_byCategoryProxy;
  } else if (groupIndex == GroupBy::NEXUS_ID) {
    nextModel = m_byNexusIdProxy;
  } else if (m_core->settings().interface().collapsibleSeparators(
                 m_sortProxy->sortOrder()) &&
             m_sortProxy->sortColumn() == ModList::COL_PRIORITY) {
    m_byPriorityProxy->setSortOrder(m_sortProxy->sortOrder());
    nextModel = m_byPriorityProxy;
  }

  if (nextModel != previousModel) {

    if (auto* proxy = dynamic_cast<QAbstractProxyModel*>(nextModel)) {
      proxy->setSourceModel(m_core->modList());
    }
    m_sortProxy->setSourceModel(nextModel);

    // reset the source model of the old proxy because we do not want to
    // react to signals
    //
    if (auto* proxy = qobject_cast<QAbstractProxyModel*>(previousModel)) {
      proxy->setSourceModel(nullptr);
    }

    // expand items previously expanded
    refreshExpandedItems();

    if (hasCollapsibleSeparators()) {
      ui.filterSeparators->setCurrentIndex(ModListSortProxy::SeparatorFilter);
      ui.filterSeparators->setEnabled(false);
    } else {
      ui.filterSeparators->setEnabled(true);
    }
  }
}

void ModListView::setup(OrganizerCore& core, CategoryFactory& factory, MainWindow* mw,
                        Ui::MainWindow* mwui)
{
  // attributes
  m_core = &core;
  m_filters.reset(new FilterList(mwui, core, factory));
  m_categories = &factory;
  m_actions =
      new ModListViewActions(core, *m_filters, factory, this, mwui->espList, mw);
  ui = {mwui->groupCombo,
        mwui->activeModsCounter,
        mwui->modFilterEdit,
        mwui->currentCategoryLabel,
        mwui->clearFiltersButton,
        mwui->filtersSeparators,
        mwui->espList};

  connect(m_core, &OrganizerCore::modInstalled, [=](auto&& name) {
    onModInstalled(name);
  });
  connect(m_core, &OrganizerCore::profileChanged, this, &ModListView::onProfileChanged);
  connect(core.modList(), &ModList::modPrioritiesChanged, [=](auto&& indices) {
    onModPrioritiesChanged(indices);
  });
  connect(core.modList(), &ModList::clearOverwrite, [=] {
    m_actions->clearOverwrite();
  });
  connect(core.modList(), &ModList::modStatesChanged, [=] {
    updateModCount();
    setOverwriteMarkers(selectionModel()->selectedRows());
  });
  connect(core.modList(), &ModList::modelReset, [=] {
    clearOverwriteMarkers();
  });

  // proxy for various group by
  m_byPriorityProxy = new ModListByPriorityProxy(core.currentProfile(), core, this);
  m_byPriorityProxy->setCollapsedCheck([this](unsigned int modIndex) {
    const auto idx =
        indexModelToView(m_core->modList()->index(static_cast<int>(modIndex), 0));
    return idx.isValid() && model()->hasChildren(idx) && !isExpanded(idx);
  });
  m_byCategoryProxy = new QtGroupingProxy(QModelIndex(), ModList::COL_CATEGORY,
                                          ModList::GroupingRole, 0, ModList::AggrRole);
  m_byNexusIdProxy  = new QtGroupingProxy(
      QModelIndex(), ModList::COL_MODID, ModList::GroupingRole,
      QtGroupingProxy::FLAG_NOGROUPNAME | QtGroupingProxy::FLAG_NOSINGLE,
      ModList::AggrRole);

  // we need to store the expanded/collapsed state of all items and restore them 1) when
  // switching proxies, 2) when filtering and 3) when reseting the mod list.
  connect(this, &QTreeView::expanded, [=](const QModelIndex& index) {
    auto it = m_collapsed[m_sortProxy->sourceModel()].find(
        index.data(Qt::DisplayRole).toString());
    if (it != m_collapsed[m_sortProxy->sourceModel()].end()) {
      m_collapsed[m_sortProxy->sourceModel()].erase(it);
    }
  });
  connect(this, &QTreeView::collapsed, [=](const QModelIndex& index) {
    m_collapsed[m_sortProxy->sourceModel()].insert(
        index.data(Qt::DisplayRole).toString());
  });

  // the top-level proxy
  m_sortProxy = new ModListSortProxy(core.currentProfile(), &core);
  setModel(m_sortProxy);
  connect(m_sortProxy, &ModList::modelReset, [=] {
    refreshExpandedItems();
  });

  // update the proxy when changing the sort column/direction and the group
  connect(m_sortProxy, &QAbstractItemModel::layoutAboutToBeChanged,
          [this](auto&& parents, auto&& hint) {
            if (hint == QAbstractItemModel::VerticalSortHint) {
              updateGroupByProxy();
            }
          });
  connect(ui.groupBy, QOverload<int>::of(&QComboBox::currentIndexChanged),
          [=](int index) {
            updateGroupByProxy();
            onModFilterActive(m_sortProxy->isFilterActive());
          });
  sortByColumn(ModList::COL_PRIORITY, Qt::AscendingOrder);

  // inform the mod list about the type of item being dropped at the beginning of a drag
  // and the position of the drop indicator at the end (only for by-priority)
  connect(this, &ModListView::dragEntered, core.modList(), &ModList::onDragEnter);
  connect(this, &ModListView::dropEntered, m_byPriorityProxy,
          &ModListByPriorityProxy::onDropEnter);

  connect(m_sortProxy, &ModListSortProxy::filterInvalidated, this,
          &ModListView::updateModCount);

  // the cached marker colors follow the rows
  {
    auto clear = [this] {
      m_markerCache.clear();
    };
    connect(m_sortProxy, &QAbstractItemModel::dataChanged, this, clear);
    connect(m_sortProxy, &QAbstractItemModel::layoutChanged, this, clear);
    connect(m_sortProxy, &QAbstractItemModel::modelReset, this, clear);
    connect(m_sortProxy, &QAbstractItemModel::rowsInserted, this, clear);
    connect(m_sortProxy, &QAbstractItemModel::rowsRemoved, this, clear);
    connect(m_sortProxy, &QAbstractItemModel::rowsMoved, this, clear);
    connect(this, &QTreeView::expanded, this, clear);
    connect(this, &QTreeView::collapsed, this, clear);
  }

  connect(header(), &QHeaderView::sortIndicatorChanged, [=](int, Qt::SortOrder) {
    verticalScrollBar()->repaint();
  });
  connect(header(), &QHeaderView::sectionResized,
          [=](int logicalIndex, int oldSize, int newSize) {
            m_sortProxy->setColumnVisible(logicalIndex, newSize != 0);
          });

  setItemDelegateForColumn(ModList::COL_FLAGS,
                           new ModFlagIconDelegate(this, ModList::COL_FLAGS, 120));
  setItemDelegateForColumn(
      ModList::COL_CONFLICTFLAGS,
      new ModConflictIconDelegate(this, ModList::COL_CONFLICTFLAGS, 80));
  setItemDelegateForColumn(ModList::COL_CONTENT,
                           new ModContentIconDelegate(this, ModList::COL_CONTENT, 150));
  setItemDelegateForColumn(ModList::COL_VERSION,
                           new ModListVersionDelegate(this, core.settings()));

  if (m_core->settings().geometry().restoreState(header())) {
    // hack: force the resize-signal to be triggered because restoreState doesn't seem
    // to do that
    for (int column = 0; column <= ModList::COL_LASTCOLUMN; ++column) {
      int sectionSize = header()->sectionSize(column);
      header()->resizeSection(column, sectionSize + 1);
      header()->resizeSection(column, sectionSize);
    }
  } else {
    // hide these columns by default
    header()->setSectionHidden(ModList::COL_CONTENT, true);
    header()->setSectionHidden(ModList::COL_MODID, true);
    header()->setSectionHidden(ModList::COL_GAME, true);
    header()->setSectionHidden(ModList::COL_INSTALLTIME, true);
    header()->setSectionHidden(ModList::COL_NOTES, true);

    // resize mod list to fit content
    for (int i = 0; i < header()->count(); ++i) {
      header()->setSectionResizeMode(i, QHeaderView::ResizeToContents);
    }

    header()->setSectionResizeMode(ModList::COL_NAME, QHeaderView::Stretch);
  }

  // prevent the name-column from being hidden
  header()->setSectionHidden(ModList::COL_NAME, false);

  // we need QueuedConnection for the download/archive dropped otherwise the
  // installation starts within the drop-event and it's not possible to drag&drop
  // in the manual installer
  connect(
      m_core->modList(), &ModList::downloadArchiveDropped, this,
      [=](int row, int priority) {
        m_core->installDownload(row, priority);
      },
      Qt::QueuedConnection);
  connect(
      m_core->modList(), &ModList::externalArchiveDropped, this,
      [=](const QUrl& url, int priority) {
        setWindowState(Qt::WindowActive);
        m_core->installArchive(url.toLocalFile(), priority, false, nullptr);
      },
      Qt::QueuedConnection);
  connect(m_core->modList(), &ModList::externalFolderDropped, this,
          &ModListView::onExternalFolderDropped);
  // queued: the installations and copies must not run inside the drop event
  connect(m_core->modList(), &ModList::foreignItemsDropped, this,
          &ModListView::onForeignItemsDropped, Qt::QueuedConnection);

  connect(selectionModel(), &QItemSelectionModel::selectionChanged, [=] {
    m_refreshMarkersTimer.start();
  });
  connect(this, &QTreeView::collapsed, [=] {
    m_refreshMarkersTimer.start();
  });
  connect(this, &QTreeView::expanded, [=] {
    m_refreshMarkersTimer.start();
  });

  // filters
  connect(m_sortProxy, &ModListSortProxy::filterActive, this,
          &ModListView::onModFilterActive);
  connect(m_filters.get(), &FilterList::criteriaChanged, [=](auto&& v) {
    onFiltersCriteria(v);
  });
  connect(m_filters.get(), &FilterList::optionsChanged, [=](auto&& mode, auto&& sep) {
    setFilterOptions(mode, sep);
  });
  connect(ui.filter, &QLineEdit::textChanged, m_sortProxy,
          &ModListSortProxy::updateFilter);
  connect(ui.clearFilters, &QPushButton::clicked, [=]() {
    ui.filter->clear();
    m_filters->clearSelection();
  });
  connect(m_sortProxy, &ModListSortProxy::filterInvalidated, [=]() {
    if (hasCollapsibleSeparators()) {
      refreshExpandedItems();
    }
  });
}

// Size and Files came after header states saved without them, which Qt restores with
// them hidden: shown once, sized to their content, and the section stretched to the end
// before them sized to its content too
void ModListView::introduceColumns()
{
  auto& geometry = m_core->settings().geometry();
  if (geometry.columnsIntroduced("mod_list_size")) {
    return;
  }
  int last = -1;
  for (int visual = header()->count() - 1; visual >= 0; --visual) {
    const int logical = header()->logicalIndex(visual);
    if (!header()->isSectionHidden(logical) && logical != ModList::COL_SIZE &&
        logical != ModList::COL_FILES) {
      last = logical;
      break;
    }
  }
  for (int column : {ModList::COL_SIZE, ModList::COL_FILES}) {
    header()->setSectionHidden(column, false);
    header()->resizeSection(column, std::max(header()->sectionSizeHint(column), 60));
    m_sortProxy->setColumnVisible(column, true);
  }
  if (last != ModList::COL_NAME) {
    m_introducedLast = last;
  }
  geometry.setColumnsIntroduced("mod_list_size");
}

void ModListView::narrowIntroducedColumn()
{
  if (m_introducedLast < 0) {
    return;
  }
  // Qt can keep stretching the section that was last in the restored state: switching
  // the stretch off and on makes it pick the last visible one again
  if (header()->stretchLastSection()) {
    header()->setStretchLastSection(false);
    header()->setStretchLastSection(true);
  }
  header()->resizeSection(m_introducedLast,
                          std::max(header()->sectionSizeHint(m_introducedLast), 60));
  m_introducedLast = -1;
}

void ModListView::restoreState(const Settings& s)
{
  s.geometry().restoreState(header());
  introduceColumns();

  s.widgets().restoreIndex(ui.groupBy);

  // as restoreTreeExpandState(), but laid out once instead of once per
  // separator (7 s with 133 separators and 3,900 rows)
  if (auto expanded = s.widgets().treeExpandState(this)) {
    collapseAll();
    scheduleDelayedItemsLayout();
    for (const auto& index : flatIndex(model())) {
      if (expanded->contains(index.data(Qt::DisplayRole))) {
        expand(index);
      }
    }
  }

  m_filters->restoreState(s);
}

void ModListView::saveState(Settings& s) const
{
  s.geometry().saveState(header());

  s.widgets().saveIndex(ui.groupBy);
  s.widgets().saveTreeExpandState(this);

  m_filters->saveState(s);
}

QRect ModListView::visualRect(const QModelIndex& index) const
{
  // this shift the visualRect() from QTreeView to match the new actual
  // zone after removing indentation (see the ModListStyledItemDelegate)
  QRect rect = QTreeView::visualRect(index);
  if (index.column() == 0 && isUnindented(index)) {
    rect.adjust(-indentation(), 0, 0, 0);
  }
  return rect;
}

void ModListView::drawBranches(QPainter* painter, const QRect& rect,
                               const QModelIndex& index) const
{
  // the branches are the small indicator left to the row (there are none in the default
  // style, and the VS dark style only has background for these)
  //
  // the branches are not shifted left with the visualRect() change and since MO2 uses
  // stylesheet, it is not possible to shift those in the proxy style so we have to
  // shift it here.
  //
  QRect r(rect);
  if (isUnindented(index)) {
    r.adjust(-indentation(), 0, 0 - indentation(), 0);
  }
  QTreeView::drawBranches(painter, r, index);
}

void ModListView::commitData(QWidget* editor)
{
  // maintain the selection when changing priority
  if (currentIndex().column() == ModList::COL_PRIORITY) {
    auto [current, selected] = this->selected();
    QTreeView::commitData(editor);
    setSelected(current, selected);
  } else {
    QTreeView::commitData(editor);
  }
}

QModelIndexList ModListView::selectedIndexes() const
{
  // during drag&drop events, we fake the return value of selectedIndexes()
  // to allow drag&drop of a parent into its children
  //
  // this is only "active" during the actual dragXXXEvent and dropEvent method,
  // not during the whole drag&drop event
  //
  // selectedIndexes() is a protected method from QTreeView which is little
  // used so this should not break anything
  //
  return m_inDragMoveEvent ? QModelIndexList() : QTreeView::selectedIndexes();
}

void ModListView::onCustomContextMenuRequested(const QPoint& pos)
{
  try {
    QModelIndex contextIdx = indexViewToModel(indexAt(pos));

    if (!contextIdx.isValid()) {
      // no selection
      ModListGlobalContextMenu(*m_core, this).exec(viewport()->mapToGlobal(pos));
    } else {
      ModListContextMenu(contextIdx, *m_core, m_categories, this)
          .exec(viewport()->mapToGlobal(pos));
    }
  } catch (const std::exception& e) {
    reportError(tr("Exception: ").arg(e.what()));
  } catch (...) {
    reportError(tr("Unknown exception"));
  }
}

void ModListView::onDoubleClicked(const QModelIndex& index)
{
  if (!index.isValid()) {
    return;
  }

  if (m_core->modList()->timeElapsedSinceLastChecked() <=
      QApplication::doubleClickInterval()) {
    // don't interpret double click if we only just checked a mod
    return;
  }

  bool indexOk = false;
  int modIndex = index.data(ModList::IndexRole).toInt(&indexOk);

  if (!indexOk || modIndex < 0 || modIndex >= ModInfo::getNumMods()) {
    return;
  }

  ModInfo::Ptr modInfo = ModInfo::getByIndex(modIndex);

  const auto modifiers = QApplication::queryKeyboardModifiers();
  if (modifiers.testFlag(Qt::ControlModifier)) {
    try {
      shell::Explore(modInfo->absolutePath());
    } catch (const std::exception& e) {
      reportError(e.what());
    }
  } else if (modifiers.testFlag(Qt::ShiftModifier)) {
    try {
      actions().visitNexusOrWebPage({indexViewToModel(index)});
    } catch (const std::exception& e) {
      reportError(e.what());
    }
  } else if (hasCollapsibleSeparators() && modInfo->isSeparator()) {
    setExpanded(index, !isExpanded(index));
  } else if (index.column() == ModList::COL_BUGS && modInfo->nexusId() > 0) {
    // the bug reports themselves
    actions().visitBugsOnNexus({indexViewToModel(index)});
  } else {
    try {
      auto tab = ModInfoTabIDs::None;

      switch (index.column()) {
      case ModList::COL_NOTES:
        tab = ModInfoTabIDs::Notes;
        break;
      case ModList::COL_VERSION:
        tab = ModInfoTabIDs::Nexus;
        break;
      case ModList::COL_MODID:
        tab = ModInfoTabIDs::Nexus;
        break;
      case ModList::COL_GAME:
        tab = ModInfoTabIDs::Nexus;
        break;
      case ModList::COL_CATEGORY:
        tab = ModInfoTabIDs::Categories;
        break;
      case ModList::COL_CONFLICTFLAGS:
        tab = ModInfoTabIDs::Conflicts;
        break;
      }

      actions().displayModInformation(modIndex, tab);
    } catch (const std::exception& e) {
      reportError(e.what());
    }
  }

  // workaround to cancel the editor that might have opened because of
  // selection-click
  closePersistentEditor(index);
}

void ModListView::clearOverwriteMarkers()
{
  m_markers.overwrite.clear();
  m_markers.overwritten.clear();
  m_markers.archiveOverwrite.clear();
  m_markers.archiveOverwritten.clear();
  m_markers.archiveLooseOverwrite.clear();
  m_markers.archiveLooseOverwritten.clear();
}

void ModListView::setOverwriteMarkers(const QModelIndexList& indexes)
{
  const auto insert = [](auto& dest, const auto& from) {
    dest.insert(from.begin(), from.end());
  };
  clearOverwriteMarkers();
  for (auto& idx : indexes) {
    auto mIndex = idx.data(ModList::IndexRole);
    if (mIndex.isValid()) {
      auto info = ModInfo::getByIndex(mIndex.toInt());
      insert(m_markers.overwrite, info->getModOverwrite());
      insert(m_markers.overwritten, info->getModOverwritten());
      insert(m_markers.archiveOverwrite, info->getModArchiveOverwrite());
      insert(m_markers.archiveOverwritten, info->getModArchiveOverwritten());
      insert(m_markers.archiveLooseOverwrite, info->getModArchiveLooseOverwrite());
      insert(m_markers.archiveLooseOverwritten, info->getModArchiveLooseOverwritten());
    }
  }
  m_markerCache.clear();
  dataChanged(model()->index(0, 0),
              model()->index(model()->rowCount(), model()->columnCount()));
  m_scrollbar->invalidateMarks();
  verticalScrollBar()->repaint();
}

void ModListView::refreshMarkersAndPlugins()
{
  QModelIndexList indexes = selectionModel()->selectedRows();

  if (m_core->settings().interface().collapsibleSeparatorsHighlightFrom()) {
    for (auto& idx : selectionModel()->selectedRows()) {
      if (hasCollapsibleSeparators() && model()->hasChildren(idx) && !isExpanded(idx)) {
        indexes.append(indexesInside(idx));
      }
    }
  }

  setOverwriteMarkers(indexes);

  // highligth plugins
  std::vector<unsigned int> modIndices;
  for (auto& idx : indexes) {
    modIndices.push_back(idx.data(ModList::IndexRole).toInt());
  }
  m_core->pluginList()->highlightPlugins(modIndices, *m_core->directoryStructure());
  if (auto* bar =
          dynamic_cast<ViewMarkingScrollBar*>(ui.pluginList->verticalScrollBar())) {
    bar->invalidateMarks();
  }
  ui.pluginList->verticalScrollBar()->repaint();
}

void ModListView::setHighlightedMods(const std::vector<unsigned int>& pluginIndices)
{
  m_markers.highlight.clear();
  auto& directoryEntry = *m_core->directoryStructure();
  for (auto idx : pluginIndices) {
    QString pluginName = m_core->pluginList()->getName(idx);

    const MOShared::FileEntryPtr fileEntry =
        directoryEntry.findFile(pluginName.toStdWString());
    if (fileEntry.get() != nullptr) {
      QString originName = QString::fromStdWString(
          directoryEntry.getOriginByID(fileEntry->getOrigin()).getName());
      const auto index = ModInfo::getIndex(originName);
      if (index != UINT_MAX) {
        m_markers.highlight.insert(index);
      }
    }
  }
  m_markerCache.clear();
  dataChanged(model()->index(0, 0),
              model()->index(model()->rowCount(), model()->columnCount()));
  m_scrollbar->invalidateMarks();
  verticalScrollBar()->repaint();
}

QColor ModListView::markerColor(const QModelIndex& index) const
{
  unsigned int modIndex = index.data(ModList::IndexRole).toInt();

  // the same for every column; a collapsed separator averages all its mods, and the
  // delegate asks for each of its cells
  if (const auto it = m_markerCache.constFind(modIndex);
      it != m_markerCache.constEnd()) {
    return *it;
  }
  const QColor color = computeMarkerColor(index, modIndex);
  m_markerCache.insert(modIndex, color);
  return color;
}

QColor ModListView::computeMarkerColor(const QModelIndex& index,
                                       unsigned int modIndex) const
{
  bool highligth = m_markers.highlight.find(modIndex) != m_markers.highlight.end();
  bool overwrite = m_markers.overwrite.find(modIndex) != m_markers.overwrite.end();
  bool archiveOverwrite =
      m_markers.archiveOverwrite.find(modIndex) != m_markers.archiveOverwrite.end();
  bool archiveLooseOverwrite = m_markers.archiveLooseOverwrite.find(modIndex) !=
                               m_markers.archiveLooseOverwrite.end();
  bool overwritten =
      m_markers.overwritten.find(modIndex) != m_markers.overwritten.end();
  bool archiveOverwritten =
      m_markers.archiveOverwritten.find(modIndex) != m_markers.archiveOverwritten.end();
  bool archiveLooseOverwritten = m_markers.archiveLooseOverwritten.find(modIndex) !=
                                 m_markers.archiveLooseOverwritten.end();

  if (highligth) {
    return Settings::instance().colors().modlistContainsPlugin();
  } else if (overwritten || archiveLooseOverwritten) {
    return Settings::instance().colors().modlistOverwritingLoose();
  } else if (overwrite || archiveLooseOverwrite) {
    return Settings::instance().colors().modlistOverwrittenLoose();
  } else if (archiveOverwritten) {
    return Settings::instance().colors().modlistOverwritingArchive();
  } else if (archiveOverwrite) {
    return Settings::instance().colors().modlistOverwrittenArchive();
  }

  // collapsed separator
  auto rowIndex = index.sibling(index.row(), 0);
  if (hasCollapsibleSeparators() &&
      m_core->settings().interface().collapsibleSeparatorsHighlightTo() &&
      model()->hasChildren(rowIndex) && !isExpanded(rowIndex)) {

    std::vector<QColor> colors;
    for (const auto& inside : indexesInside(rowIndex)) {
      if (model()->hasChildren(inside)) {
        // what it holds is in the list as well
        continue;
      }
      auto childColor = markerColor(inside);
      if (childColor.isValid()) {
        colors.push_back(childColor);
      }
    }

    if (colors.empty()) {
      return QColor();
    }

    int r = 0, g = 0, b = 0, a = 0;
    for (auto& color : colors) {
      r += color.red();
      g += color.green();
      b += color.blue();
      a += color.alpha();
    }

    return QColor(r / colors.size(), g / colors.size(), b / colors.size(),
                  a / colors.size());
  }

  return QColor();
}

std::vector<ModInfo::EFlag> ModListView::modFlags(const QModelIndex& index,
                                                  bool* forceCompact) const
{
  ModInfo::Ptr info = ModInfo::getByIndex(index.data(ModList::IndexRole).toInt());

  auto flags   = info->getFlags();
  bool compact = false;
  if (info->isSeparator() && hasCollapsibleSeparators() &&
      m_core->settings().interface().collapsibleSeparatorsIcons(ModList::COL_FLAGS) &&
      !isExpanded(index.sibling(index.row(), 0))) {

    // combine the child conflicts
    std::set eFlags(flags.begin(), flags.end());
    for (const auto& inside : indexesInside(index)) {
      auto cIndex = inside.data(ModList::IndexRole).toInt();
      auto cFlags = ModInfo::getByIndex(cIndex)->getFlags();
      eFlags.insert(cFlags.begin(), cFlags.end());
    }
    flags = {eFlags.begin(), eFlags.end()};

    // force compact because there can be a lots of flags here
    compact = true;
  }

  if (forceCompact) {
    *forceCompact = true;
  }

  return flags;
}

std::vector<ModInfo::EConflictFlag> ModListView::conflictFlags(const QModelIndex& index,
                                                               bool* forceCompact) const
{
  ModInfo::Ptr info = ModInfo::getByIndex(index.data(ModList::IndexRole).toInt());

  auto flags   = info->getConflictFlags();
  bool compact = false;
  if (info->isSeparator() && hasCollapsibleSeparators() &&
      m_core->settings().interface().collapsibleSeparatorsIcons(
          ModList::COL_CONFLICTFLAGS) &&
      !isExpanded(index.sibling(index.row(), 0))) {

    // combine the child conflicts
    std::set<ModInfo::EConflictFlag> eFlags(flags.begin(), flags.end());
    for (const auto& inside : indexesInside(index)) {
      auto cIndex = inside.data(ModList::IndexRole).toInt();
      auto cFlags = ModInfo::getByIndex(cIndex)->getConflictFlags();
      eFlags.insert(cFlags.begin(), cFlags.end());
    }
    flags = {eFlags.begin(), eFlags.end()};

    // force compact because there can be a lots of flags here
    compact = true;
  }

  if (forceCompact) {
    *forceCompact = true;
  }

  return flags;
}

std::set<int> ModListView::contents(const QModelIndex& index,
                                    bool* includeChildren) const
{
  auto modIndex = index.data(ModList::IndexRole);
  if (!modIndex.isValid()) {
    return {};
  }
  ModInfo::Ptr info = ModInfo::getByIndex(index.data(ModList::IndexRole).toInt());
  auto contents     = info->getContents();
  bool children     = false;

  if (info->isSeparator() && hasCollapsibleSeparators() &&
      m_core->settings().interface().collapsibleSeparatorsIcons(ModList::COL_CONTENT) &&
      !isExpanded(index.sibling(index.row(), 0))) {

    // combine the child contents
    std::set eContents(contents.begin(), contents.end());
    for (const auto& inside : indexesInside(index)) {
      auto cIndex    = inside.data(ModList::IndexRole).toInt();
      auto cContents = ModInfo::getByIndex(cIndex)->getContents();
      eContents.insert(cContents.begin(), cContents.end());
    }
    contents = {eContents.begin(), eContents.end()};
    children = true;
  }

  if (includeChildren) {
    *includeChildren = children;
  }

  return contents;
}

QList<QString> ModListView::contentsIcons(const QModelIndex& index,
                                          bool* forceCompact) const
{
  auto contents = this->contents(index, forceCompact);
  QList<QString> result;
  m_core->modDataContents().forEachContentInOrOut(
      contents,
      [&result](auto const& content) {
        result.append(content.icon());
      },
      [&result](auto const&) {
        result.append(QString());
      });
  return result;
}

QString ModListView::contentsTooltip(const QModelIndex& index) const
{
  auto contents = this->contents(index, nullptr);
  if (contents.empty()) {
    return {};
  }
  QString result("<table cellspacing=7>");
  m_core->modDataContents().forEachContentIn(contents, [&result](auto const& content) {
    result.append(QString("<tr><td><img src=\"%1\" width=32/></td>"
                          "<td valign=\"middle\">%2</td></tr>")
                      .arg(content.icon())
                      .arg(content.name()));
  });
  result.append("</table>");
  return result;
}

void ModListView::onFiltersCriteria(
    const std::vector<ModListSortProxy::Criteria>& criteria)
{
  setFilterCriteria(criteria);

  QString label = "?";

  if (criteria.empty()) {
    label = "";
  } else if (criteria.size() == 1) {
    const auto& c = criteria[0];

    if (c.type == ModListSortProxy::TypeContent) {
      const auto* content = m_core->modDataContents().findById(c.id);
      label               = content ? content->name() : QString();
    } else {
      label = m_categories->getCategoryNameByID(c.id);
    }

    if (label.isEmpty()) {
      log::error("category {}:{} not found", c.type, c.id);
    }
  } else {
    label = tr("<Multiple>");
  }

  ui.currentCategory->setText(label);
}

// rows of a drag started in another process (an official Mod Organizer, which sends
// no paths) are refused: they are rows of the other list
static bool isForeignRowsDrag(const QDropEvent* event)
{
  const QMimeData* mime = event->mimeData();
  return event->source() == nullptr && !mime->hasFormat(ModListDropInfo::ItemsMime) &&
         mime->hasFormat("application/x-qabstractitemmodeldatalist");
}

void ModListView::dragEnterEvent(QDragEnterEvent* event)
{
  if (isForeignRowsDrag(event)) {
    event->ignore();
    return;
  }
  // this event is used by the modlist to check if we are draggin
  // to a mod (local files) or to a priority (mods, downloads, external
  // files)
  emit dragEntered(event->mimeData());
  QTreeView::dragEnterEvent(event);

  // there is no drop event for invalid data since canDropMimeData
  // returns false, so we notify user on drag enter
  ModListDropInfo dropInfo(event->mimeData(), *m_core);

  if (dropInfo.isValid() && !dropInfo.isLocalFileDrop() &&
      sortColumn() != ModList::COL_PRIORITY) {
    log::warn("Drag&Drop is only supported when sorting by priority.");
  }
}

void ModListView::dragMoveEvent(QDragMoveEvent* event)
{
  if (isForeignRowsDrag(event)) {
    event->ignore();
    return;
  }
  // this replace the openTimer from QTreeView to prevent
  // auto-collapse of items
  if (autoExpandDelay() >= 0) {
    m_openTimer.start(autoExpandDelay(), this);
  }

  // see selectedIndexes()
  m_inDragMoveEvent = true;
  QAbstractItemView::dragMoveEvent(event);
  m_inDragMoveEvent = false;
}

void ModListView::dropEvent(QDropEvent* event)
{
  if (isForeignRowsDrag(event)) {
    event->ignore();
    return;
  }
  // from Qt source
  QModelIndex index;
  if (viewport()->rect().contains(event->pos())) {
    index = indexAt(event->pos());
    if (!index.isValid() || !visualRect(index).contains(event->pos()))
      index = QModelIndex();
  }

  // this event is used by the byPriorityProxy to know if allow
  // dropping mod between a separator and its first mod (there
  // is no way to deduce this except using dropIndicatorPosition())
  emit dropEntered(event->mimeData(), isExpanded(index),
                   static_cast<DropPosition>(dropIndicatorPosition()));

  // see selectedIndexes()
  m_inDragMoveEvent = true;
  QTreeView::dropEvent(event);
  m_inDragMoveEvent = false;
}

void ModListView::timerEvent(QTimerEvent* event)
{
  // prevent auto-collapse, see dragMoveEvent()
  if (event->timerId() == m_openTimer.timerId()) {
    QPoint pos = viewport()->mapFromGlobal(QCursor::pos());
    if (state() == QAbstractItemView::DraggingState &&
        viewport()->rect().contains(pos)) {
      QModelIndex index = indexAt(pos);
      setExpanded(index, !m_core->settings().interface().autoCollapseOnHover() ||
                             !isExpanded(index));
    }
    m_openTimer.stop();
  } else {
    QTreeView::timerEvent(event);
  }
}

void ModListView::selectInside(const QModelIndex& index)
{
  const auto flag = selectionModel()->isSelected(index) ? QItemSelectionModel::Select
                                                        : QItemSelectionModel::Deselect;
  QItemSelection selection;
  const auto add = [&](const QModelIndex& parent, const auto& self) -> void {
    const int rows = model()->rowCount(parent);
    if (rows == 0) {
      return;
    }
    selection.select(model()->index(0, 0, parent), model()->index(rows - 1, 0, parent));
    for (int i = 0; i < rows; ++i) {
      self(model()->index(i, 0, parent), self);
    }
  };
  add(index.sibling(index.row(), 0), add);
  selectionModel()->select(selection, flag | QItemSelectionModel::Rows);
}

void ModListView::mousePressEvent(QMouseEvent* event)
{
  // allow alt+click to select all mods inside a separator
  // when using collapsible separators
  //
  // similar code is also present in mouseReleaseEvent to
  // avoid missing events

  // disable edit if Alt is pressed
  auto triggers = editTriggers();
  if (event->modifiers() & Qt::AltModifier) {
    setEditTriggers(NoEditTriggers);
  }

  // we call the parent class first so that we can use the actual
  // selection state of the item after
  QTreeView::mousePressEvent(event);

  // restore triggers
  setEditTriggers(triggers);

  const auto index = indexAt(event->pos());

  if (event->isAccepted() && hasCollapsibleSeparators() && index.isValid() &&
      model()->hasChildren(indexAt(event->pos())) &&
      (event->modifiers() & Qt::AltModifier)) {

    selectInside(index);
  }
}

void ModListView::mouseReleaseEvent(QMouseEvent* event)
{
  // this is a duplicate of mousePressEvent because for some reason
  // the selection is not always triggered in mousePressEvent and only
  // doing it here create a small lag between the selection of the
  // separator and the children

  // disable edit if Alt is pressed
  auto triggers = editTriggers();
  if (event->modifiers() & Qt::AltModifier) {
    setEditTriggers(NoEditTriggers);
  }

  // we call the parent class first so that we can use the actual
  // selection state of the item after
  QTreeView::mouseReleaseEvent(event);

  const auto index = indexAt(event->pos());

  // restore triggers
  setEditTriggers(triggers);

  if (event->isAccepted() && hasCollapsibleSeparators() && index.isValid() &&
      model()->hasChildren(indexAt(event->pos())) &&
      (event->modifiers() & Qt::AltModifier)) {

    selectInside(index);
  }
}

bool ModListView::event(QEvent* event)
{
  // ctrl+z: undo the last move, with or without a selection
  if (event->type() == QEvent::KeyPress && m_core->currentProfile()) {
    const QKeyEvent* keyEvent = static_cast<QKeyEvent*>(event);
    if (keyEvent->modifiers() == Qt::ControlModifier && keyEvent->key() == Qt::Key_Z) {
      m_core->modList()->undoMove();
      return true;
    }
  }

  if (event->type() == QEvent::KeyPress && m_core->currentProfile() &&
      selectionModel()->hasSelection()) {
    QKeyEvent* keyEvent = static_cast<QKeyEvent*>(event);

    auto index = selectionModel()->currentIndex();

    if (keyEvent->modifiers() == Qt::ControlModifier) {
      // ctrl+enter open explorer
      if (keyEvent->key() == Qt::Key_Return || keyEvent->key() == Qt::Key_Enter) {
        if (selectionModel()->selectedRows().count() == 1) {
          m_actions->openExplorer({indexViewToModel(index)});
          return true;
        }
      }
      // ctrl+right/left: the separator goes into the one above, or out of the one it is
      // in
      else if (hasCollapsibleSeparators() &&
               (keyEvent->key() == Qt::Key_Right || keyEvent->key() == Qt::Key_Left) &&
               selectionModel()->selectedRows().count() == 1 &&
               ModInfo::getByIndex(index.data(ModList::IndexRole).toInt())
                   ->isSeparator()) {
        if (keyEvent->key() == Qt::Key_Right) {
          m_actions->nestSeparator(indexViewToModel(index));
        } else {
          m_actions->unnestSeparator(indexViewToModel(index));
        }
        return true;
      }
      // ctrl+up/down move selection
      else if (sortColumn() == ModList::COL_PRIORITY &&
               (keyEvent->key() == Qt::Key_Up || keyEvent->key() == Qt::Key_Down)) {
        return moveSelection(keyEvent->key());
      }
    } else if (keyEvent->modifiers() == Qt::ShiftModifier) {
      // shift+delete: delete permanently (removeMods reads Shift)
      if (keyEvent->key() == Qt::Key_Delete) {
        return removeSelection();
      }
      // shift+enter expand
      if ((keyEvent->key() == Qt::Key_Return || keyEvent->key() == Qt::Key_Enter) &&
          selectionModel()->selectedRows().count() == 1) {
        if (model()->hasChildren(index)) {
          setExpanded(index, !isExpanded(index));
        } else if (index.parent().isValid()) {
          setExpanded(index.parent(), false);
          selectionModel()->select(index.parent(), QItemSelectionModel::SelectCurrent |
                                                       QItemSelectionModel::Rows);
          setCurrentIndex(index.parent());
        }
      }
    } else {
      if (keyEvent->key() == Qt::Key_Delete) {
        return removeSelection();
      } else if (keyEvent->key() == Qt::Key_Space) {
        return toggleSelectionState();
      }
    }
    return QTreeView::event(event);
  }
  return QTreeView::event(event);
}
