#include "conflictmapdialog.h"
#include "filerenamer.h"
#include "modinfo.h"
#include "modinfodialogfwd.h"
#include "organizercore.h"
#include "shared/directoryentry.h"
#include "shared/fileentry.h"
#include "shared/fileregister.h"
#include "shared/filesorigin.h"
#include <log.h>
#include <report.h>
#include <utility.h>

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QPushButton>
#include <QScrollBar>
#include <QSplitter>
#include <QTextStream>
#include <QTimer>
#include <QTreeView>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <algorithm>
#include <map>
#include <set>
#include <unordered_map>

using namespace MOBase;
using namespace MOShared;

namespace
{

constexpr int OriginRole = Qt::UserRole + 1;
constexpr int LoserRole  = Qt::UserRole + 2;

QString withoutHiddenExtension(const QString& name)
{
  return name.left(name.size() - ModInfo::s_HiddenExt.size());
}

QTreeWidget* makeList(const QStringList& headers)
{
  auto* list = new QTreeWidget;
  list->setHeaderLabels(headers);
  list->setUniformRowHeights(true);
  list->setAlternatingRowColors(true);
  return list;
}

}  // namespace

int ConflictMapModel::Row::visibleCount() const
{
  return static_cast<int>(
      std::count_if(providers.begin(), providers.end(), [](const Provider& p) {
        return !p.hidden;
      }));
}

ConflictMapModel::ConflictMapModel(OrganizerCore& core, QObject* parent)
    : QAbstractTableModel(parent), m_Core(core)
{}

void ConflictMapModel::load()
{
  TimeThis tt("ConflictMapModel::load()");

  beginResetModel();
  m_Rows.clear();
  m_Folders.clear();
  m_Shown.clear();
  m_Origins.clear();

  DirectoryEntry* root = m_Core.directoryStructure();
  std::unordered_map<const DirectoryEntry*, int> folders;

  const auto noteOrigin = [&](OriginID id) {
    if (m_Origins.contains(id)) {
      return;
    }
    const FilesOrigin& o = root->getOriginByID(id);
    Origin origin;
    origin.name     = QString::fromStdWString(o.getName());
    origin.path     = QDir::fromNativeSeparators(QString::fromStdWString(o.getPath()));
    origin.priority = o.getPriority();
    const unsigned int index = ModInfo::getIndex(origin.name);
    origin.isMod = index != UINT_MAX && ModInfo::getByIndex(index)->isRegular();
    m_Origins.insert(id, origin);
  };

  // the hidden copies of a file are files of their own, with one more extension
  struct Hidden
  {
    std::vector<OriginID> origins;
  };
  std::unordered_map<std::wstring, Hidden> hidden;
  const std::wstring hiddenExt = ModInfo::s_HiddenExt.toStdWString();
  const auto hiddenKey = [](const DirectoryEntry* parent, const std::wstring& name) {
    std::wstring key =
        std::to_wstring(reinterpret_cast<uintptr_t>(parent)) + L"|" + name;
    CharLowerBuffW(key.data(), static_cast<DWORD>(key.size()));
    return key;
  };

  const auto isHiddenCopy = [&](const FileEntryPtr& file) {
    const std::wstring& name = file->getName();
    return name.size() > hiddenExt.size() &&
           _wcsicmp(name.c_str() + name.size() - hiddenExt.size(), hiddenExt.c_str()) ==
               0;
  };

  const auto files   = root->getFileRegister();
  const size_t count = files->highestCount();
  for (size_t i = 0; i < count; ++i) {
    const FileEntryPtr file = files->getFile(static_cast<FileIndex>(i));
    if (file == nullptr || !isHiddenCopy(file)) {
      continue;
    }
    Hidden& h = hidden[hiddenKey(
        file->getParent(),
        file->getName().substr(0, file->getName().size() - hiddenExt.size()))];
    h.origins.push_back(file->getOrigin());
    for (const FileAlternative& a : file->getAlternatives()) {
      h.origins.push_back(a.originID());
    }
  }

  for (size_t i = 0; i < count; ++i) {
    const FileEntryPtr file = files->getFile(static_cast<FileIndex>(i));
    if (file == nullptr || isHiddenCopy(file)) {
      // a hidden copy is listed with the file it is a copy of
      continue;
    }

    const auto& alternatives = file->getAlternatives();
    Hidden* h                = nullptr;
    if (!hidden.empty()) {
      const auto it = hidden.find(hiddenKey(file->getParent(), file->getName()));
      if (it != hidden.end()) {
        h = &it->second;
      }
    }
    if (alternatives.empty() && h == nullptr) {
      continue;
    }

    Row row;
    row.name              = QString::fromStdWString(file->getName());
    bool archive          = false;
    const OriginID winner = file->getOrigin(archive);
    row.providers.push_back({winner, archive, false});
    // the alternatives go by ascending priority
    for (auto a = alternatives.rbegin(); a != alternatives.rend(); ++a) {
      row.providers.push_back({a->originID(), a->isFromArchive(), false});
    }
    if (row.providers.size() > 2) {
      // the refresh sorts them; a file shown again was only added at the end since
      const auto priority = [&](const Provider& p) {
        const int value = root->getOriginByID(p.origin).getPriority();
        return value < 0 ? INT_MAX : value;
      };
      std::stable_sort(row.providers.begin() + 1, row.providers.end(),
                       [&](const Provider& l, const Provider& r) {
                         if (l.archive || r.archive) {
                           return !l.archive && r.archive;
                         }
                         return priority(l) > priority(r);
                       });
    }
    if (h != nullptr) {
      for (const OriginID id : h->origins) {
        row.providers.push_back({id, false, true});
      }
    }
    for (const Provider& p : row.providers) {
      noteOrigin(p.origin);
    }

    const auto [folder, isNew] =
        folders.try_emplace(file->getParent(), static_cast<int>(m_Folders.size()));
    if (isNew) {
      const QString path =
          QDir::fromNativeSeparators(QString::fromStdWString(file->getRelativePath()));
      QString parent = path.left(std::max<qsizetype>(0, path.size() - row.name.size()));
      while (parent.startsWith('/')) {
        parent.remove(0, 1);
      }
      while (parent.endsWith('/')) {
        parent.chop(1);
      }
      m_Folders.push_back(parent);
    }
    row.folder = folder->second;
    m_Rows.push_back(std::move(row));
  }

  rebuildShown();
  endResetModel();
}

std::vector<size_t> ConflictMapModel::above(const Row& row, size_t provider) const
{
  std::vector<size_t> r;
  const Provider& p = row.providers[provider];
  for (size_t i = 0; i < row.providers.size(); ++i) {
    const Provider& other = row.providers[i];
    if (other.hidden || other.origin == p.origin) {
      continue;
    }
    // shown again, a hidden file is a loose one: only the loose files of the mods after
    // its own win over it
    if (p.hidden ? !other.archive && m_Origins.value(other.origin).priority >
                                         m_Origins.value(p.origin).priority
                 : i < provider) {
      r.push_back(i);
    }
  }
  return r;
}

QString ConflictMapModel::pathOf(const Row& row) const
{
  const QString& folder = m_Folders[row.folder];
  return folder.isEmpty() ? row.name : folder + "/" + row.name;
}

bool ConflictMapModel::matches(const Row& row) const
{
  if (m_Filter.hiddenOnly && !row.hasHidden()) {
    return false;
  }
  if (m_Filter.winner >= 0 && row.providers.front().origin != m_Filter.winner) {
    return false;
  }
  if (m_Filter.loser >= 0 &&
      std::none_of(row.providers.begin() + 1, row.providers.end(),
                   [this](const Provider& p) {
                     return !p.hidden && p.origin == m_Filter.loser;
                   })) {
    return false;
  }
  if (!m_Filter.extensions.isEmpty()) {
    const QString extension = row.name.section('.', -1).toLower();
    if (!m_Filter.extensions.split('|').contains(extension)) {
      return false;
    }
  }
  return m_Filter.text.isEmpty() ||
         row.name.contains(m_Filter.text, Qt::CaseInsensitive) ||
         pathOf(row).contains(m_Filter.text, Qt::CaseInsensitive);
}

void ConflictMapModel::rebuildShown()
{
  m_Shown.clear();
  for (size_t i = 0; i < m_Rows.size(); ++i) {
    if (matches(m_Rows[i])) {
      m_Shown.push_back(static_cast<int>(i));
    }
  }

  const auto compareNames = [](const QString& a, const QString& b) {
    return a.compare(b, Qt::CaseInsensitive);
  };
  std::sort(m_Shown.begin(), m_Shown.end(), [&](int l, int r) {
    const Row& a = m_Rows[l];
    const Row& b = m_Rows[r];
    int c        = 0;
    switch (m_SortColumn) {
    case ColWinner:
      c = compareNames(m_Origins[a.providers.front().origin].name,
                       m_Origins[b.providers.front().origin].name);
      break;
    case ColLosers:
      c = static_cast<int>(a.providers.size()) - static_cast<int>(b.providers.size());
      break;
    case ColFile:
      c = compareNames(a.name, b.name);
      break;
    default:
      break;
    }
    if (c == 0 && a.folder != b.folder) {
      c = compareNames(m_Folders[a.folder], m_Folders[b.folder]);
    }
    if (c == 0) {
      c = compareNames(a.name, b.name);
    }
    return m_SortOrder == Qt::AscendingOrder ? c < 0 : c > 0;
  });
}

void ConflictMapModel::setFilter(const Filter& filter)
{
  beginResetModel();
  m_Filter = filter;
  rebuildShown();
  endResetModel();
}

void ConflictMapModel::sort(int column, Qt::SortOrder order)
{
  beginResetModel();
  m_SortColumn = column;
  m_SortOrder  = order;
  rebuildShown();
  endResetModel();
}

int ConflictMapModel::rowCount(const QModelIndex& parent) const
{
  return parent.isValid() ? 0 : static_cast<int>(m_Shown.size());
}

int ConflictMapModel::columnCount(const QModelIndex& parent) const
{
  return parent.isValid() ? 0 : ColCount;
}

QString ConflictMapModel::losersText(const Row& row) const
{
  QStringList names;
  for (size_t i = 1; i < row.providers.size(); ++i) {
    const Provider& p = row.providers[i];
    names.append(p.hidden ? tr("%1 (hidden)").arg(originName(p.origin))
                          : originName(p.origin));
  }
  return names.join(", ");
}

QVariant ConflictMapModel::data(const QModelIndex& index, int role) const
{
  if (!index.isValid() || (role != Qt::DisplayRole && role != Qt::ToolTipRole)) {
    return {};
  }
  const Row& row = at(index.row());
  if (role == Qt::ToolTipRole) {
    return index.column() == ColLosers ? losersText(row) : pathOf(row);
  }
  switch (index.column()) {
  case ColFile:
    return row.name;
  case ColFolder:
    return m_Folders[row.folder];
  case ColWinner:
    return originName(row.providers.front().origin);
  case ColLosers:
    return losersText(row);
  }
  return {};
}

QVariant ConflictMapModel::headerData(int section, Qt::Orientation orientation,
                                      int role) const
{
  if (orientation != Qt::Horizontal || role != Qt::DisplayRole) {
    return {};
  }
  switch (section) {
  case ColFile:
    return tr("File");
  case ColFolder:
    return tr("Folder");
  case ColWinner:
    return tr("Winner");
  case ColLosers:
    return tr("Overwritten");
  }
  return {};
}

ConflictMapDialog::ConflictMapDialog(OrganizerCore& core, QWidget* parent)
    : QDialog(parent), m_Core(core)
{
  setWindowTitle(tr("Conflict map"));
  setWindowFlag(Qt::WindowMaximizeButtonHint);
  resize(1250, 720);

  auto* layout   = new QVBoxLayout(this);
  auto* splitter = new QSplitter(Qt::Horizontal);
  layout->addWidget(splitter, 1);

  // who overwrites whom
  auto* left       = new QWidget;
  auto* leftLayout = new QVBoxLayout(left);
  leftLayout->setContentsMargins(0, 0, 0, 0);
  m_PairsFilter = new QLineEdit;
  m_PairsFilter->setPlaceholderText(tr("Filter the mods"));
  m_PairsFilter->setClearButtonEnabled(true);
  leftLayout->addWidget(m_PairsFilter);
  m_Pairs = makeList({tr("Mod, and the mods it overwrites"), tr("Files")});
  m_Pairs->setSortingEnabled(true);
  m_Pairs->sortByColumn(1, Qt::DescendingOrder);
  m_Pairs->header()->setStretchLastSection(false);
  m_Pairs->header()->setSectionResizeMode(0, QHeaderView::Stretch);
  m_Pairs->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
  m_Pairs->setContextMenuPolicy(Qt::CustomContextMenu);
  leftLayout->addWidget(m_Pairs, 1);
  splitter->addWidget(left);

  // the files
  auto* right       = new QWidget;
  auto* rightLayout = new QVBoxLayout(right);
  rightLayout->setContentsMargins(0, 0, 0, 0);
  auto* filters = new QHBoxLayout;
  m_Text        = new QLineEdit;
  m_Text->setPlaceholderText(tr("Filter the files by name or folder"));
  m_Text->setClearButtonEnabled(true);
  filters->addWidget(m_Text, 1);
  m_Type = new QComboBox;
  m_Type->addItem(tr("All files"), "");
  m_Type->addItem(tr("Meshes"), "nif|bto|btr|btt|tri|egt|egm|ssf|bgsm|bgem");
  m_Type->addItem(tr("Textures"), "dds|png|tga");
  m_Type->addItem(tr("Animations"), "hkx|hkb|hct");
  m_Type->addItem(tr("Scripts"), "pex|psc");
  m_Type->addItem(tr("Plugins"), "esp|esm|esl");
  m_Type->addItem(tr("Sounds"), "wav|xwm|fuz|lip|ogg");
  m_Type->addItem(tr("Interface"), "swf|gfx|txt|fomod|otf|ttf");
  m_Type->addItem(tr("Settings"), "ini|json|toml|yaml|yml|xml|cfg");
  m_Type->addItem(tr("DLL"), "dll");
  filters->addWidget(m_Type);
  m_HiddenOnly = new QCheckBox(tr("With a hidden copy"));
  m_HiddenOnly->setToolTip(tr("Only the files one mod or more has hidden"));
  filters->addWidget(m_HiddenOnly);
  rightLayout->addLayout(filters);

  auto* vertical = new QSplitter(Qt::Vertical);
  m_Model        = new ConflictMapModel(core, this);
  m_Files        = new QTreeView;
  m_Files->setModel(m_Model);
  m_Files->setRootIsDecorated(false);
  m_Files->setUniformRowHeights(true);
  m_Files->setAlternatingRowColors(true);
  m_Files->setSelectionMode(QAbstractItemView::ExtendedSelection);
  m_Files->setContextMenuPolicy(Qt::CustomContextMenu);
  m_Files->header()->setSortIndicator(ConflictMapModel::ColFolder, Qt::AscendingOrder);
  m_Files->setSortingEnabled(true);
  m_Files->setColumnWidth(ConflictMapModel::ColFile, 220);
  m_Files->setColumnWidth(ConflictMapModel::ColFolder, 260);
  m_Files->setColumnWidth(ConflictMapModel::ColWinner, 200);
  vertical->addWidget(m_Files);

  auto* bottom       = new QWidget;
  auto* bottomLayout = new QVBoxLayout(bottom);
  bottomLayout->setContentsMargins(0, 0, 0, 0);
  m_Providers =
      makeList({tr("Mods with this file, the winner first"), tr("Size"), tr("State")});
  m_Providers->setRootIsDecorated(false);
  m_Providers->header()->setStretchLastSection(false);
  m_Providers->header()->setSectionResizeMode(0, QHeaderView::Stretch);
  bottomLayout->addWidget(m_Providers, 1);
  auto* actions = new QHBoxLayout;
  m_MakeWin     = new QPushButton(tr("Make this mod win"));
  m_MakeWin->setToolTip(
      tr("Hides the selected files in the mods that win over it. The order of the mods "
         "does not change, and the files can be shown again."));
  m_Restore = new QPushButton(tr("Show the hidden files again"));
  actions->addWidget(m_MakeWin);
  actions->addWidget(m_Restore);
  actions->addStretch(1);
  bottomLayout->addLayout(actions);
  vertical->addWidget(bottom);
  vertical->setStretchFactor(0, 3);
  vertical->setStretchFactor(1, 1);
  rightLayout->addWidget(vertical, 1);
  splitter->addWidget(right);
  splitter->setStretchFactor(0, 1);
  splitter->setStretchFactor(1, 3);

  auto* last = new QHBoxLayout;
  m_Count    = new QLabel;
  last->addWidget(m_Count, 1);
  auto* csv = new QPushButton(tr("Export to CSV..."));
  csv->setAutoDefault(false);
  last->addWidget(csv);
  auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close);
  last->addWidget(buttons);
  layout->addLayout(last);
  connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
  connect(csv, &QPushButton::clicked, this, [this] {
    exportCsv();
  });

  // typing filters once it pauses
  auto* delay = new QTimer(this);
  delay->setSingleShot(true);
  delay->setInterval(200);
  connect(delay, &QTimer::timeout, this, [this] {
    applyFilter();
  });
  connect(m_Text, &QLineEdit::textChanged, delay, [delay] {
    delay->start();
  });
  connect(m_Type, &QComboBox::currentIndexChanged, this, [this] {
    applyFilter();
  });
  connect(m_HiddenOnly, &QCheckBox::toggled, this, [this] {
    applyFilter();
  });
  connect(m_PairsFilter, &QLineEdit::textChanged, this, [this](const QString& text) {
    for (int i = 0; i < m_Pairs->topLevelItemCount(); ++i) {
      QTreeWidgetItem* mod = m_Pairs->topLevelItem(i);
      bool any             = mod->text(0).contains(text, Qt::CaseInsensitive);
      for (int j = 0; j < mod->childCount() && !any; ++j) {
        any = mod->child(j)->text(0).contains(text, Qt::CaseInsensitive);
      }
      mod->setHidden(!any);
    }
  });
  connect(m_Pairs, &QTreeWidget::itemSelectionChanged, this, [this] {
    applyFilter();
  });
  connect(m_Pairs, &QTreeWidget::customContextMenuRequested, this,
          [this](const QPoint& pos) {
            pairsMenu(pos);
          });
  connect(m_Files, &QTreeView::customContextMenuRequested, this,
          [this](const QPoint& pos) {
            filesMenu(pos);
          });
  connect(m_Files->selectionModel(), &QItemSelectionModel::selectionChanged, this,
          [this] {
            showProviders();
          });
  connect(m_Model, &QAbstractItemModel::modelReset, this, [this] {
    showProviders();
  });
  connect(m_Providers, &QTreeWidget::itemSelectionChanged, this, [this] {
    updateButtons();
  });
  connect(m_MakeWin, &QPushButton::clicked, this, [this] {
    if (const auto* item = m_Providers->currentItem()) {
      makeWin(item->data(0, OriginRole).toInt());
    }
  });
  connect(m_Restore, &QPushButton::clicked, this, [this] {
    restoreHidden();
  });

  reload();
}

void ConflictMapDialog::reload()
{
  QApplication::setOverrideCursor(Qt::WaitCursor);
  m_Model->load();
  fillPairs();
  applyFilter();
  QApplication::restoreOverrideCursor();
}

void ConflictMapDialog::fillPairs()
{
  struct Winner
  {
    int files = 0;
    std::map<OriginID, int> losers;
  };
  std::map<OriginID, Winner> winners;
  for (const auto& row : m_Model->all()) {
    if (row.visibleCount() < 2) {
      continue;
    }
    Winner& w = winners[row.providers.front().origin];
    ++w.files;
    // a mod has a file once, loose or in one of its archives
    OriginID last = row.providers.front().origin;
    for (size_t i = 1; i < row.providers.size() && !row.providers[i].hidden; ++i) {
      if (row.providers[i].origin != last) {
        last = row.providers[i].origin;
        ++w.losers[last];
      }
    }
  }

  const QSignalBlocker blocker(m_Pairs);
  m_Pairs->setSortingEnabled(false);
  m_Pairs->clear();
  QList<QTreeWidgetItem*> items;
  for (const auto& [origin, winner] : winners) {
    auto* item = new QTreeWidgetItem({m_Model->originName(origin)});
    item->setData(0, OriginRole, origin);
    item->setData(1, Qt::DisplayRole, winner.files);
    for (const auto& [loser, files] : winner.losers) {
      auto* child = new QTreeWidgetItem(item, {m_Model->originName(loser)});
      child->setData(0, OriginRole, origin);
      child->setData(0, LoserRole, loser);
      child->setData(1, Qt::DisplayRole, files);
    }
    items.append(item);
  }
  m_Pairs->addTopLevelItems(items);
  m_Pairs->setSortingEnabled(true);
  emit m_PairsFilter->textChanged(m_PairsFilter->text());
}

void ConflictMapDialog::applyFilter()
{
  ConflictMapModel::Filter filter;
  filter.text       = QDir::fromNativeSeparators(m_Text->text().trimmed());
  filter.extensions = m_Type->currentData().toString();
  filter.hiddenOnly = m_HiddenOnly->isChecked();
  const auto pairs  = m_Pairs->selectedItems();
  if (!pairs.isEmpty()) {
    filter.winner        = pairs.front()->data(0, OriginRole).toInt();
    const QVariant loser = pairs.front()->data(0, LoserRole);
    if (loser.isValid()) {
      filter.loser = loser.toInt();
    }
  }
  m_Model->setFilter(filter);
  const QLocale locale;
  m_Count->setText(tr("%1 of %2 files in conflict")
                       .arg(locale.toString(m_Model->rowCount()))
                       .arg(locale.toString(qulonglong(m_Model->all().size()))));
}

std::vector<ConflictMapModel::Row> ConflictMapDialog::selectedRows() const
{
  std::vector<ConflictMapModel::Row> rows;
  for (const QModelIndex& index : m_Files->selectionModel()->selectedRows()) {
    rows.push_back(m_Model->at(index.row()));
  }
  return rows;
}

void ConflictMapDialog::showProviders()
{
  {
    const QSignalBlocker blocker(m_Providers);
    m_Providers->clear();

    // the mods all the selected files have in common
    const auto rows = selectedRows();
    if (!rows.empty() && rows.size() <= 5000) {
      for (const auto& p : rows.front().providers) {
        const bool everywhere = std::all_of(
            rows.begin(), rows.end(), [&](const ConflictMapModel::Row& row) {
              return std::any_of(row.providers.begin(), row.providers.end(),
                                 [&](const ConflictMapModel::Provider& other) {
                                   return other.origin == p.origin;
                                 });
            });
        if (!everywhere) {
          continue;
        }
        auto* item = new QTreeWidgetItem({m_Model->originName(p.origin)});
        item->setData(0, OriginRole, p.origin);
        if (rows.size() == 1) {
          if (!p.archive) {
            const QFileInfo file(m_Model->originPath(p.origin) + "/" +
                                 m_Model->pathOf(rows.front()) +
                                 (p.hidden ? ModInfo::s_HiddenExt : QString()));
            item->setText(1, file.exists() ? localizedByteSize(file.size()) : "");
          }
          item->setText(2, p.hidden                                ? tr("hidden")
                           : p.archive                             ? tr("in an archive")
                           : m_Providers->topLevelItemCount() == 0 ? tr("wins")
                                                                   : tr("overwritten"));
        }
        m_Providers->addTopLevelItem(item);
      }
      m_Providers->resizeColumnToContents(1);
      m_Providers->resizeColumnToContents(2);
    }
  }
  updateButtons();
}

std::optional<size_t> ConflictMapDialog::canWin(const ConflictMapModel::Row& row,
                                                OriginID origin) const
{
  if (row.providers.front().origin == origin) {
    return {};
  }
  for (size_t i = 0; i < row.providers.size(); ++i) {
    const auto& p = row.providers[i];
    if (p.origin != origin || (p.hidden && !m_Model->isMod(origin))) {
      continue;
    }
    // only the loose files of the mods can be hidden
    const auto above = m_Model->above(row, i);
    if (std::all_of(above.begin(), above.end(), [&](size_t a) {
          return !row.providers[a].archive && m_Model->isMod(row.providers[a].origin);
        })) {
      return i;
    }
  }
  return {};
}

void ConflictMapDialog::updateButtons()
{
  const auto rows  = selectedRows();
  const auto* item = m_Providers->selectedItems().isEmpty()
                         ? nullptr
                         : m_Providers->selectedItems().front();
  bool win         = false;
  if (item != nullptr) {
    const OriginID origin = item->data(0, OriginRole).toInt();
    win                   = std::any_of(rows.begin(), rows.end(), [&](const auto& row) {
      return canWin(row, origin).has_value();
    });
  }
  m_MakeWin->setEnabled(win);
  m_Restore->setEnabled(std::any_of(rows.begin(), rows.end(), [](const auto& row) {
    return row.hasHidden();
  }));
}

void ConflictMapDialog::makeWin(OriginID origin)
{
  const auto rows = selectedRows();
  std::vector<OriginID> changed;
  FileRenamer hider(this, QFlags(FileRenamer::HIDE) | FileRenamer::MULTIPLE);
  FileRenamer shower(this, QFlags(FileRenamer::UNHIDE) | FileRenamer::MULTIPLE);

  int files = 0;
  bool stop = false;
  for (const auto& row : rows) {
    const auto chosen = canWin(row, origin);
    if (!chosen) {
      continue;
    }
    const QString path = m_Model->pathOf(row);
    if (row.providers[*chosen].hidden) {
      const auto result = unhideFile(shower, m_Model->originPath(origin) + "/" + path +
                                                 ModInfo::s_HiddenExt);
      stop              = result == FileRenamer::RESULT_CANCEL;
      if (result == FileRenamer::RESULT_OK) {
        changed.push_back(origin);
      }
    }
    for (const size_t a : m_Model->above(row, *chosen)) {
      if (stop) {
        break;
      }
      const OriginID other = row.providers[a].origin;
      const auto result    = hideFile(hider, m_Model->originPath(other) + "/" + path);
      stop                 = result == FileRenamer::RESULT_CANCEL;
      if (result == FileRenamer::RESULT_OK) {
        changed.push_back(other);
      }
    }
    if (stop) {
      break;
    }
    ++files;
  }
  log::info("conflict map: {} chosen as the winner of {} file(s)",
            m_Model->originName(origin), files);
  finishChange(changed);
}

void ConflictMapDialog::restoreHidden()
{
  const auto rows = selectedRows();
  std::vector<OriginID> changed;
  FileRenamer shower(this, QFlags(FileRenamer::UNHIDE) | FileRenamer::MULTIPLE);
  bool stop = false;
  for (const auto& row : rows) {
    for (const auto& p : row.providers) {
      if (stop || !p.hidden || !m_Model->isMod(p.origin)) {
        continue;
      }
      const auto result =
          unhideFile(shower, m_Model->originPath(p.origin) + "/" +
                                 m_Model->pathOf(row) + ModInfo::s_HiddenExt);
      if (result == FileRenamer::RESULT_OK) {
        changed.push_back(p.origin);
      }
      stop = result == FileRenamer::RESULT_CANCEL;
    }
  }
  finishChange(changed);
}

void ConflictMapDialog::finishChange(const std::vector<OriginID>& changed)
{
  if (changed.empty()) {
    return;
  }
  for (const OriginID id : std::set<OriginID>(changed.begin(), changed.end())) {
    emit originModified(id);
  }

  const int scroll = m_Files->verticalScrollBar()->value();
  reload();
  m_Files->verticalScrollBar()->setValue(scroll);
}

void ConflictMapDialog::filesMenu(const QPoint& pos)
{
  const auto rows = selectedRows();
  if (rows.empty()) {
    return;
  }
  QMenu menu;
  if (rows.size() == 1) {
    QMenu* winner = menu.addMenu(tr("Winner"));
    std::set<OriginID> seen;
    for (const auto& p : rows.front().providers) {
      if (!seen.insert(p.origin).second) {
        continue;
      }
      const OriginID id = p.origin;
      QAction* action   = winner->addAction(m_Model->originName(id), this, [this, id] {
        makeWin(id);
      });
      action->setCheckable(true);
      action->setChecked(id == rows.front().providers.front().origin);
      action->setEnabled(action->isChecked() || canWin(rows.front(), id).has_value());
    }
    const auto& first = rows.front().providers.front();
    if (!first.archive) {
      menu.addAction(tr("Open in Explorer"), this,
                     [this, file = m_Model->originPath(first.origin) + "/" +
                                   m_Model->pathOf(rows.front())] {
                       shell::Explore(file);
                     });
    }
    menu.addAction(tr("Show the winner in the mod list"), this,
                   [this, name = m_Model->originName(first.origin)] {
                     emit goToMod(name);
                   });
  }
  QAction* restore = menu.addAction(tr("Show the hidden files again"), this, [this] {
    restoreHidden();
  });
  restore->setEnabled(m_Restore->isEnabled());
  menu.exec(m_Files->viewport()->mapToGlobal(pos));
}

void ConflictMapDialog::pairsMenu(const QPoint& pos)
{
  const QTreeWidgetItem* item = m_Pairs->itemAt(pos);
  if (item == nullptr) {
    return;
  }
  QMenu menu;
  menu.addAction(tr("Show in the mod list"), this, [this, name = item->text(0)] {
    emit goToMod(name);
  });
  menu.addAction(tr("Show all the files"), m_Pairs, &QTreeWidget::clearSelection);
  menu.exec(m_Pairs->viewport()->mapToGlobal(pos));
}

void ConflictMapDialog::exportCsv()
{
  const QString path = QFileDialog::getSaveFileName(
      this, tr("Export to CSV"), "conflicts.csv", tr("CSV files (*.csv)"));
  if (path.isEmpty()) {
    return;
  }
  QFile file(path);
  if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
    reportError(tr("Cannot write %1: %2").arg(path, file.errorString()));
    return;
  }
  QTextStream out(&file);
  out.setGenerateByteOrderMark(true);
  const auto quoted = [](QString text) {
    return "\"" + text.replace("\"", "\"\"") + "\"";
  };
  out << "file,winner,overwritten\n";
  for (int i = 0; i < m_Model->rowCount(); ++i) {
    const auto& row = m_Model->at(i);
    out << quoted(m_Model->pathOf(row)) << ","
        << quoted(m_Model->originName(row.providers.front().origin)) << ","
        << quoted(m_Model->index(i, ConflictMapModel::ColLosers).data().toString())
        << "\n";
  }
}
