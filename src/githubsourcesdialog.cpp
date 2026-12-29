#include "githubsourcesdialog.h"
#include "downloadmanager.h"
#include "installationmanager.h"
#include "modinfo.h"
#include "organizercore.h"
#include "settings.h"

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QRegularExpression>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <QtConcurrent/QtConcurrentRun>
#include <log.h>
#include <utility.h>

#include <algorithm>

using namespace MOBase;
using githubsources::Download;
using githubsources::Match;

namespace
{

enum Columns
{
  FileColumn,
  SizeColumn,
  SourceColumn,
  RepoColumn,
  ReleaseColumn,
  ResultColumn,
  ColumnCount
};

enum Show
{
  ShowNone,
  ShowGitHub,
  ShowOther,
  ShowNexus,
  ShowAll
};

constexpr int RowRole  = Qt::UserRole;
constexpr int SizeRole = Qt::UserRole + 1;
constexpr int UrlRole  = Qt::UserRole;

class SourceItem : public QTreeWidgetItem
{
public:
  using QTreeWidgetItem::QTreeWidgetItem;

  bool operator<(const QTreeWidgetItem& other) const override
  {
    const int column = treeWidget() != nullptr ? treeWidget()->sortColumn() : 0;
    if (column == SizeColumn) {
      return data(SizeColumn, SizeRole).toLongLong() <
             other.data(SizeColumn, SizeRole).toLongLong();
    }
    return QString::localeAwareCompare(text(column), other.text(column)) < 0;
  }
};

bool isWritable(const Download& download, const Match& match)
{
  return match.how != Match::NoMatch && match.asset.url != download.url;
}

// words to search a repository with: "CommunityShaders_AIO" is "Community Shaders AIO"
QString searchWords(const QString& fileName)
{
  static const QRegularExpression camel("(?<=[a-z])(?=[A-Z])");
  static const QRegularExpression other("[^A-Za-z0-9]+");
  return githubsources::titleOf(fileName)
      .replace(other, " ")
      .replace(camel, " ")
      .trimmed();
}

}  // namespace

GitHubSourcesDialog::GitHubSourcesDialog(OrganizerCore& core, const QStringList& names,
                                         QWidget* parent)
    : QDialog(parent), m_core(core), m_releases(core.downloadManager()->gitHub()),
      m_stop(std::make_shared<std::atomic<bool>>(false)), m_only(names)
{
  setObjectName("githubSourcesDialog");
  setWindowTitle(tr("Sources of the downloads"));
  setWindowFlag(Qt::WindowMaximizeButtonHint);
  resize(1150, 650);

  auto* layout = new QVBoxLayout(this);
  m_summary    = new QLabel;
  m_summary->setWordWrap(true);
  layout->addWidget(m_summary);

  auto* top = new QHBoxLayout;
  m_show    = new QComboBox;
  for (int i = ShowNone; i <= ShowAll; ++i) {
    m_show->addItem({});
  }
  m_show->setCurrentIndex(names.isEmpty() ? ShowNone : ShowAll);
  m_show->setSizeAdjustPolicy(QComboBox::AdjustToContents);
  m_filter = new QLineEdit;
  m_filter->setPlaceholderText(tr("Filter"));
  m_filter->setClearButtonEnabled(true);
  top->addWidget(m_show);
  top->addWidget(m_filter, 1);
  layout->addLayout(top);

  m_list = new QTreeWidget;
  m_list->setHeaderLabels({tr("File"), tr("Size"), tr("Source"), tr("Repository"),
                           tr("Release"), tr("Result")});
  m_list->setRootIsDecorated(false);
  m_list->setUniformRowHeights(true);
  m_list->setAlternatingRowColors(true);
  m_list->setSelectionMode(QAbstractItemView::ExtendedSelection);
  m_list->setSortingEnabled(true);
  m_list->sortByColumn(FileColumn, Qt::AscendingOrder);
  m_list->header()->setStretchLastSection(true);
  const int widths[] = {330, 80, 90, 230, 110, 240};
  for (int c = 0; c < ColumnCount; ++c) {
    m_list->setColumnWidth(c, widths[c]);
  }
  layout->addWidget(m_list, 1);

  auto* actions = new QHBoxLayout;
  m_search      = new QPushButton(tr("Search GitHub for selected"));
  m_search->setToolTip(
      tr("Searches repositories by the name of each selected file. Only accepted when "
         "a release file has the same SHA-256. Up to 6 requests per file."));
  m_setRepo = new QPushButton(tr("Set repository of selected..."));
  m_check   = new QPushButton(tr("Check selected"));
  m_check->setToolTip(tr("Compares the selected files with the releases again, those "
                         "that already have a GitHub link included"));
  m_limit = new QLabel;
  m_limit->setEnabled(false);
  actions->addWidget(m_search);
  actions->addWidget(m_setRepo);
  actions->addWidget(m_check);
  actions->addStretch(1);
  actions->addWidget(m_limit);
  layout->addLayout(actions);

  m_auto = new QCheckBox(tr("Write the source of new GitHub downloads by itself"));
  m_auto->setChecked(m_core.settings().network().gitHubSources());
  m_webPages = new QCheckBox(
      tr("Also set the web page of the mods installed from the checked files, when "
         "they have none"));
  layout->addWidget(m_auto);
  layout->addWidget(m_webPages);

  auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close);
  auto* again   = buttons->addButton(tr("Scan again"), QDialogButtonBox::ActionRole);
  m_write       = buttons->addButton(QString(), QDialogButtonBox::ActionRole);
  layout->addWidget(buttons);

  // Enter in the filter must not press one of them
  for (QPushButton* b : findChildren<QPushButton*>()) {
    b->setAutoDefault(false);
  }

  connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
  connect(again, &QPushButton::clicked, this, [this] {
    m_releases.clear();
    startScan();
  });
  connect(m_write, &QPushButton::clicked, this, &GitHubSourcesDialog::writeChecked);
  connect(m_search, &QPushButton::clicked, this, &GitHubSourcesDialog::searchSelected);
  connect(m_setRepo, &QPushButton::clicked, this,
          &GitHubSourcesDialog::setRepoOfSelected);
  connect(m_check, &QPushButton::clicked, this, &GitHubSourcesDialog::checkSelected);
  connect(m_show, &QComboBox::activated, this, [this] {
    m_only.clear();
    updateFilter();
  });
  connect(m_filter, &QLineEdit::textChanged, this, &GitHubSourcesDialog::updateFilter);
  connect(m_list, &QTreeWidget::itemSelectionChanged, this,
          &GitHubSourcesDialog::updateButtons);
  connect(m_list, &QTreeWidget::itemChanged, this, &GitHubSourcesDialog::updateButtons);
  connect(m_list, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem* item) {
    const Row& row  = m_rows[item->data(FileColumn, RowRole).toInt()];
    const auto link = GitHubLink::parse(
        row.match.how != Match::NoMatch ? row.match.asset.url : row.download.url);
    if (link && !link->pageUrl().isEmpty()) {
      shell::Open(QUrl(link->pageUrl()));
    }
  });
  connect(m_auto, &QCheckBox::toggled, this, [this](bool b) {
    m_core.settings().network().setGitHubSources(b);
  });
  connect(&m_releases, &GitHubReleases::limitChanged, this,
          &GitHubSourcesDialog::updateLimit);

  updateLimit();
  startScan();
}

GitHubSourcesDialog::~GitHubSourcesDialog()
{
  *m_stop = true;
}

void GitHubSourcesDialog::startScan()
{
  ++m_generation;
  m_hashing.clear();
  m_searches.clear();
  m_hashRunning   = false;
  m_searchRunning = false;
  m_rows.clear();
  m_list->clear();
  m_summary->setText(tr("Reading the downloads folder..."));
  updateButtons();

  const QString folder         = m_core.downloadManager()->getOutputDirectory();
  const QStringList extensions = m_core.installationManager()->getSupportedExtensions();
  QtConcurrent::run([folder, extensions] {
    return githubsources::scan(folder, extensions);
  }).then(this, [this, generation = m_generation](std::vector<Download> downloads) {
    if (generation == m_generation) {
      showRows(std::move(downloads));
    }
  });
}

void GitHubSourcesDialog::showRows(std::vector<Download> downloads)
{
  // the mods installed from the archives, and the GitHub pages they have
  struct Installed
  {
    QString mod;
    QString repo;
  };
  QHash<QString, Installed> installed;
  for (unsigned int i = 0; i < ModInfo::getNumMods(); ++i) {
    const ModInfo::Ptr mod = ModInfo::getByIndex(i);
    if (mod->isSeparator() || mod->isOverwrite() || mod->isForeign()) {
      continue;
    }
    const auto link = GitHubLink::parse(mod->url());
    for (const QString& file : mod->installationFiles()) {
      if (!file.isEmpty()) {
        installed.insert(QFileInfo(file).fileName().toLower(),
                         {mod->name(), link ? link->key() : QString()});
      }
    }
  }

  // the repositories known for a name, for the other versions of the same mod
  QHash<QString, QString> repoOfTitle;
  for (const Download& d : downloads) {
    if (d.link) {
      repoOfTitle.insert(githubsources::titleOf(d.name).toLower(), d.link->key());
    }
  }

  m_rows.reserve(downloads.size());
  QList<QTreeWidgetItem*> items;
  const QLocale locale;
  for (Download& d : downloads) {
    Row row;
    const Installed from = installed.value(d.name.toLower());
    row.mod              = from.mod;
    row.modRepo          = from.repo;
    if (d.source == Download::None || d.source == Download::GitHub) {
      row.key = d.link ? d.link->key()
                : !from.repo.isEmpty()
                    ? from.repo
                    : repoOfTitle.value(githubsources::titleOf(d.name).toLower());
    }

    row.item = new SourceItem;
    row.item->setText(FileColumn, d.name);
    row.item->setToolTip(
        FileColumn,
        row.mod.isEmpty()
            ? QDir::toNativeSeparators(d.path)
            : tr("%1\nMod: %2").arg(QDir::toNativeSeparators(d.path), row.mod));
    row.item->setData(FileColumn, RowRole, static_cast<int>(m_rows.size()));
    row.item->setText(SizeColumn, locale.formattedDataSize(d.size));
    row.item->setData(SizeColumn, SizeRole, d.size);
    row.item->setTextAlignment(SizeColumn, Qt::AlignRight | Qt::AlignVCenter);
    items.append(row.item);

    row.download = std::move(d);
    m_rows.push_back(std::move(row));
  }

  {
    const QSignalBlocker blocker(m_list);
    m_list->addTopLevelItems(items);
  }
  const int count = static_cast<int>(m_rows.size());
  for (int i = 0; i < count; ++i) {
    updateRow(i);
  }
  updateFilter();
  updateSummary();

  for (int i = 0; i < count; ++i) {
    if (m_rows[i].download.source == Download::None && !m_rows[i].key.isEmpty()) {
      lookUp(i);
    }
  }
}

void GitHubSourcesDialog::updateRow(int index)
{
  const Row& row = m_rows[index];
  const QSignalBlocker blocker(m_list);

  QString source;
  switch (row.download.source) {
  case Download::Nexus:
    source = tr("Nexus");
    break;
  case Download::GitHub:
    source = tr("GitHub");
    break;
  case Download::Other:
    source = QUrl(row.download.url).host();
    if (source.isEmpty()) {
      source = tr("Other");
    }
    break;
  case Download::None:
    source = tr("None");
    break;
  }
  row.item->setText(SourceColumn, source);
  row.item->setToolTip(SourceColumn, row.download.url);

  const bool found = row.match.how != Match::NoMatch;
  const auto& link = row.download.link;
  row.item->setText(RepoColumn, found                     ? row.match.repo
                                : row.key.startsWith('#') ? QString()
                                                          : row.key);
  row.item->setText(ReleaseColumn, found  ? row.match.asset.tag
                                   : link ? link->tag
                                          : QString());

  QString result = row.note;
  switch (row.match.how) {
  case Match::Sha256:
    result = tr("Same SHA-256");
    break;
  case Match::NameAndSize:
    result = tr("Same name and size, GitHub has no hash");
    break;
  case Match::SourceCode:
    result = tr("Source code of a tag, cannot be verified");
    break;
  case Match::NoMatch:
    break;
  }
  if (found && row.download.source == Download::GitHub) {
    result = isWritable(row.download, row.match) ? tr("%1, other link").arg(result)
                                                 : tr("%1, link right").arg(result);
  }
  row.item->setText(ResultColumn, result);
  row.item->setToolTip(ResultColumn, found ? row.match.asset.url : result);

  if (isWritable(row.download, row.match)) {
    if (!row.item->data(FileColumn, Qt::CheckStateRole).isValid()) {
      row.item->setCheckState(FileColumn, Qt::Checked);
    }
  } else {
    row.item->setData(FileColumn, Qt::CheckStateRole, QVariant());
  }
}

bool GitHubSourcesDialog::isShown(const Row& row) const
{
  if (!m_only.isEmpty() && !m_only.contains(row.download.name, Qt::CaseInsensitive)) {
    return false;
  }
  const QString text = m_filter->text().trimmed();
  if (!text.isEmpty() && !row.download.name.contains(text, Qt::CaseInsensitive) &&
      !row.mod.contains(text, Qt::CaseInsensitive) &&
      !row.item->text(RepoColumn).contains(text, Qt::CaseInsensitive)) {
    return false;
  }
  switch (m_show->currentIndex()) {
  case ShowNone:
    return row.download.source == Download::None;
  case ShowGitHub:
    return row.download.source == Download::GitHub;
  case ShowOther:
    return row.download.source == Download::Other;
  case ShowNexus:
    return row.download.source == Download::Nexus;
  default:
    return true;
  }
}

void GitHubSourcesDialog::updateFilter()
{
  m_list->setUpdatesEnabled(false);
  for (const Row& row : m_rows) {
    const bool hide = !isShown(row);
    if (row.item->isHidden() != hide) {
      row.item->setHidden(hide);
    }
    if (hide && row.item->isSelected()) {
      row.item->setSelected(false);
    }
  }
  m_list->setUpdatesEnabled(true);
  updateButtons();
}

void GitHubSourcesDialog::updateSummary()
{
  int counts[4] = {};
  qint64 lost   = 0;
  for (const Row& row : m_rows) {
    ++counts[row.download.source];
    if (row.download.source == Download::None) {
      lost += row.download.size;
    }
  }
  m_show->setItemText(ShowNone,
                      tr("Without a source (%1)").arg(counts[Download::None]));
  m_show->setItemText(ShowGitHub, tr("From GitHub (%1)").arg(counts[Download::GitHub]));
  m_show->setItemText(ShowOther,
                      tr("From other sites (%1)").arg(counts[Download::Other]));
  m_show->setItemText(ShowNexus, tr("From Nexus (%1)").arg(counts[Download::Nexus]));
  m_show->setItemText(ShowAll, tr("All (%1)").arg(m_rows.size()));

  m_summary->setText(
      counts[Download::None] == 0
          ? tr("Every download has a source.")
          : tr("%1 download(s), %2, have no source in their .meta file: Wabbajack "
               "cannot download them for the users of a list.")
                .arg(counts[Download::None])
                .arg(QLocale().formattedDataSize(lost)));
}

std::vector<int> GitHubSourcesDialog::selectedRows() const
{
  std::vector<int> rows;
  for (const QTreeWidgetItem* item : m_list->selectedItems()) {
    if (!item->isHidden()) {
      rows.push_back(item->data(FileColumn, RowRole).toInt());
    }
  }
  return rows;
}

std::vector<int> GitHubSourcesDialog::checkedRows() const
{
  std::vector<int> rows;
  for (size_t i = 0; i < m_rows.size(); ++i) {
    const Row& row = m_rows[i];
    if (isWritable(row.download, row.match) && !row.item->isHidden() &&
        row.item->checkState(FileColumn) == Qt::Checked) {
      rows.push_back(static_cast<int>(i));
    }
  }
  return rows;
}

void GitHubSourcesDialog::updateButtons()
{
  // left alone: what comes from Nexus or another site has its source
  bool noSource = false;
  bool withKey  = false;
  for (int i : selectedRows()) {
    const Download::Source source = m_rows[i].download.source;
    noSource                      = noSource || source == Download::None;
    withKey                       = withKey || !m_rows[i].key.isEmpty();
  }
  m_search->setEnabled(noSource);
  m_setRepo->setEnabled(noSource);
  m_check->setEnabled(withKey);

  const auto checked = checkedRows().size();
  m_write->setText(tr("Write %1 checked .meta file(s)").arg(checked));
  m_write->setEnabled(checked > 0);
}

void GitHubSourcesDialog::updateLimit()
{
  if (m_releases.left() < 0) {
    m_limit->setText(m_releases.hasToken() ? tr("GitHub token found")
                                           : tr("60 GitHub requests an hour"));
    m_limit->setToolTip(
        tr("5000 with a token in the environment variable GITHUB_TOKEN, "
           "only sent to api.github.com"));
    return;
  }
  m_limit->setText(
      tr("%1 of %2 GitHub requests left until %3")
          .arg(m_releases.left())
          .arg(m_releases.limit())
          .arg(QLocale::system().toString(m_releases.resetTime().toLocalTime().time(),
                                          QLocale::ShortFormat)));
}

void GitHubSourcesDialog::lookUp(int index)
{
  Row& row = m_rows[index];
  if (row.busy || row.key.isEmpty()) {
    return;
  }
  row.busy  = true;
  row.match = {};
  row.note  = tr("Asking GitHub...");
  updateRow(index);

  m_releases.get(row.key, this,
                 [this, index, generation = m_generation](GitHubReleases::Repo repo) {
                   if (generation != m_generation) {
                     return;
                   }
                   if (!repo->error.isEmpty()) {
                     m_rows[index].busy = false;
                     m_rows[index].note = repo->error;
                     updateRow(index);
                     return;
                   }
                   compare(index, repo, [this, index](const Match& match) {
                     Row& r  = m_rows[index];
                     r.busy  = false;
                     r.match = match;
                     r.note  = match.reason;
                     if (!match.repo.isEmpty()) {
                       r.key = match.repo;
                     }
                     updateRow(index);
                     updateButtons();
                   });
                 });
}

void GitHubSourcesDialog::compare(int index, GitHubReleases::Repo repo,
                                  std::function<void(const Match&)> done)
{
  Row& row = m_rows[index];
  if (!row.sha256.isEmpty() || !githubsources::needsHash(row.download, *repo)) {
    done(githubsources::match(row.download, row.sha256, *repo));
    return;
  }
  row.note = tr("Reading the file...");
  updateRow(index);
  m_hashing.push_back({index, std::move(repo), std::move(done)});
  hashNext();
}

void GitHubSourcesDialog::hashNext()
{
  // one at a time, the files are on the same disk
  if (m_hashRunning || m_hashing.empty()) {
    return;
  }
  m_hashRunning = true;
  Hashing next  = std::move(m_hashing.front());
  m_hashing.pop_front();

  QtConcurrent::run([path = m_rows[next.row].download.path, stop = m_stop] {
    return githubsources::sha256Of(path, *stop);
  })
      .then(this, [this, next = std::move(next),
                   generation = m_generation](const QByteArray& sha256) {
        if (generation != m_generation) {
          return;
        }
        m_hashRunning = false;
        Row& row      = m_rows[next.row];
        row.sha256    = sha256;
        next.done(githubsources::match(row.download, sha256, *next.repo));
        hashNext();
      });
}

void GitHubSourcesDialog::searchSelected()
{
  for (int i : selectedRows()) {
    Row& row = m_rows[i];
    if (row.download.source != Download::None || row.busy ||
        row.match.how != Match::NoMatch) {
      continue;
    }
    row.busy = true;
    row.note = tr("Waiting for the search...");
    updateRow(i);
    m_searches.push_back({i, {}});
  }
  searchNext();
}

void GitHubSourcesDialog::searchNext()
{
  // one after the other: GitHub takes 10 searches a minute without a token
  if (m_searchRunning || m_searches.empty()) {
    return;
  }
  m_searchRunning    = true;
  const int index    = m_searches.front().row;
  m_rows[index].note = tr("Searching GitHub...");
  updateRow(index);

  m_releases.search(searchWords(m_rows[index].download.name), this,
                    [this, index, generation = m_generation](QStringList repos,
                                                             const QString& error) {
                      if (generation != m_generation) {
                        return;
                      }
                      if (!error.isEmpty()) {
                        // the ones waiting would get the same answer
                        for (const Search& s : m_searches) {
                          m_rows[s.row].busy = false;
                          m_rows[s.row].note = error;
                          updateRow(s.row);
                        }
                        m_searches.clear();
                        m_searchRunning = false;
                        return;
                      }
                      m_searches.front().repos = std::move(repos);
                      tryNextRepo();
                    });
}

void GitHubSourcesDialog::tryNextRepo()
{
  const int index  = m_searches.front().row;
  const auto ended = [this, index](const QString& note) {
    m_rows[index].busy = false;
    m_rows[index].note = note;
    updateRow(index);
    updateButtons();
    m_searches.pop_front();
    m_searchRunning = false;
    searchNext();
  };

  QStringList& repos = m_searches.front().repos;
  if (repos.isEmpty()) {
    ended(tr("Nothing with this file found on GitHub"));
    return;
  }

  m_releases.get(repos.takeFirst(), this,
                 [=, this, generation = m_generation](GitHubReleases::Repo repo) {
                   if (generation != m_generation) {
                     return;
                   }
                   if (repo->limited) {
                     ended(repo->error);
                     return;
                   }
                   // a name alone proves nothing here
                   if (!githubsources::needsHash(m_rows[index].download, *repo)) {
                     tryNextRepo();
                     return;
                   }
                   compare(index, repo, [=, this](const Match& match) {
                     if (match.how != Match::Sha256) {
                       tryNextRepo();
                       return;
                     }
                     m_rows[index].match = match;
                     m_rows[index].key   = match.repo;
                     ended({});
                   });
                 });
}

void GitHubSourcesDialog::setRepoOfSelected()
{
  bool ok = false;
  const QString text =
      QInputDialog::getText(this, tr("Repository of the selected files"),
                            tr("Address of the repository, or owner/name:"),
                            QLineEdit::Normal, "https://github.com/", &ok)
          .trimmed();
  if (!ok || text.isEmpty()) {
    return;
  }

  static const QRegularExpression ownerName("^[\\w.-]+/[\\w.-]+$");
  const auto link = GitHubLink::parse(
      ownerName.match(text).hasMatch() ? "https://github.com/" + text : text);
  if (!link || link->name.isEmpty()) {
    QMessageBox::warning(
        this, tr("Repository of the selected files"),
        tr("\"%1\" is not the address of a GitHub repository.").arg(text));
    return;
  }

  for (int i : selectedRows()) {
    Row& row = m_rows[i];
    if (row.download.source == Download::None && !row.busy) {
      row.download.link = link;
      row.key           = link->key();
      lookUp(i);
    }
  }
}

void GitHubSourcesDialog::checkSelected()
{
  for (int i : selectedRows()) {
    lookUp(i);
  }
}

void GitHubSourcesDialog::writeChecked()
{
  DownloadManager* downloads = m_core.downloadManager();
  int written                = 0;
  int failed                 = 0;
  {
    ScopedDisableDirWatcher noRefresh(downloads);
    for (int i : checkedRows()) {
      Row& row = m_rows[i];
      if (!githubsources::writeMeta(row.download, row.match, row.mod)) {
        ++failed;
        row.note = tr("The .meta file could not be written");
        continue;
      }
      ++written;

      if (m_webPages->isChecked() && !row.mod.isEmpty()) {
        const unsigned int modIndex = ModInfo::getIndex(row.mod);
        if (modIndex != UINT_MAX) {
          const ModInfo::Ptr mod = ModInfo::getByIndex(modIndex);
          if (mod->nexusId() <= 0 && mod->url().isEmpty()) {
            mod->setUrl("https://github.com/" + row.match.repo);
            mod->saveMeta();
          }
        }
      }

      row.download.source = Download::GitHub;
      row.download.url    = row.match.asset.url;
      row.download.link   = GitHubLink::parse(row.download.url);
    }
  }
  downloads->refreshList();

  const int count = static_cast<int>(m_rows.size());
  for (int i = 0; i < count; ++i) {
    updateRow(i);
  }
  updateSummary();
  updateFilter();
  if (failed > 0) {
    QMessageBox::warning(this, windowTitle(),
                         tr("%1 .meta file(s) written, %2 could not be written, see "
                            "the log.")
                             .arg(written)
                             .arg(failed));
  } else {
    m_summary->setText(tr("%1 .meta file(s) written.").arg(written) + " " +
                       m_summary->text());
  }
}

// ---------------------------------------------------------------------------------

GitHubFilesDialog::GitHubFilesDialog(OrganizerCore& core, const GitHubLink& link,
                                     QWidget* parent)
    : QDialog(parent), m_core(core), m_link(link)
{
  setObjectName("githubFilesDialog");
  setWindowTitle(tr("Download from GitHub"));
  resize(760, 480);

  auto* layout = new QVBoxLayout(this);
  m_status     = new QLabel(tr("Asking GitHub..."));
  m_status->setWordWrap(true);
  layout->addWidget(m_status);

  m_list = new QTreeWidget;
  m_list->setHeaderLabels({tr("File"), tr("Size"), tr("Date")});
  m_list->setUniformRowHeights(true);
  m_list->setSelectionMode(QAbstractItemView::ExtendedSelection);
  m_list->header()->setStretchLastSection(false);
  m_list->header()->setSectionResizeMode(0, QHeaderView::Stretch);
  layout->addWidget(m_list, 1);

  auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close);
  m_download    = buttons->addButton(tr("Download"), QDialogButtonBox::ActionRole);
  m_download->setEnabled(false);
  layout->addWidget(buttons);

  connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
  connect(m_download, &QPushButton::clicked, this,
          &GitHubFilesDialog::downloadSelected);
  connect(m_list, &QTreeWidget::itemSelectionChanged, this, [this] {
    const auto selected = m_list->selectedItems();
    m_download->setEnabled(
        std::any_of(selected.begin(), selected.end(), [](const auto* item) {
          return !item->data(0, UrlRole).toString().isEmpty();
        }));
  });
  connect(m_list, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem* item) {
    if (!item->data(0, UrlRole).toString().isEmpty()) {
      downloadSelected();
    }
  });

  m_core.downloadManager()->gitHub().get(m_link.key(), this,
                                         [this](GitHubReleases::Repo repo) {
                                           showRepo(repo);
                                         });
}

void GitHubFilesDialog::showRepo(GitHubReleases::Repo repo)
{
  if (!repo->error.isEmpty()) {
    m_status->setText(repo->error);
    return;
  }
  if (repo->assets.empty()) {
    m_status->setText(tr("%1 has no release file.").arg(repo->fullName));
    return;
  }
  m_status->setText(repo->fullName);

  const QLocale locale         = QLocale::system();
  const QStringList extensions = m_core.installationManager()->getSupportedExtensions();
  QTreeWidgetItem* release     = nullptr;
  QTreeWidgetItem* chosen      = nullptr;
  QString tag;
  for (const GitHubAsset& a : repo->assets) {
    if (release == nullptr || a.tag != tag) {
      tag     = a.tag;
      release = new QTreeWidgetItem(m_list);
      release->setText(0, a.prerelease ? tr("%1 (pre-release)").arg(tag) : tag);
      release->setText(
          2, locale.toString(a.published.toLocalTime().date(), QLocale::ShortFormat));
      QFont bold = release->font(0);
      bold.setBold(true);
      release->setFont(0, bold);
    }
    auto* item = new QTreeWidgetItem(release);
    item->setText(0, a.name);
    item->setText(1, locale.formattedDataSize(a.size));
    item->setTextAlignment(1, Qt::AlignRight | Qt::AlignVCenter);
    item->setData(0, UrlRole, a.url);

    // the file of the link, else the first archive of its release or of the newest
    const bool wanted =
        !m_link.file.isEmpty()
            ? a.name == m_link.file
            : extensions.contains(QFileInfo(a.name).suffix(), Qt::CaseInsensitive);
    if (chosen == nullptr && wanted && (m_link.tag.isEmpty() || a.tag == m_link.tag)) {
      chosen = item;
    }
  }

  if (chosen == nullptr) {
    chosen = m_list->topLevelItem(0);
  }
  (chosen->parent() != nullptr ? chosen->parent() : chosen)->setExpanded(true);
  m_list->setCurrentItem(chosen);
  m_list->scrollToItem(chosen);
  m_list->resizeColumnToContents(1);
  m_list->resizeColumnToContents(2);
}

void GitHubFilesDialog::downloadSelected()
{
  QStringList urls;
  for (const QTreeWidgetItem* item : m_list->selectedItems()) {
    const QString url = item->data(0, UrlRole).toString();
    if (!url.isEmpty()) {
      urls.append(url);
    }
  }
  for (const QString& url : urls) {
    m_core.downloadManager()->startDownloadURLs({url});
  }
  if (!urls.isEmpty()) {
    accept();
  }
}

void GitHubFilesDialog::downloadFrom(OrganizerCore& core, QWidget* parent, QString link)
{
  if (link.isEmpty()) {
    // what was copied in the browser just before, most of the time
    const QString copied = QApplication::clipboard()->text().trimmed();
    const bool isLink    = copied.startsWith("http", Qt::CaseInsensitive) &&
                           copied.size() < 2048 && QUrl(copied).isValid();
    bool ok              = false;
    link                 = QInputDialog::getText(
                               parent, tr("Download from a link"),
                               tr("Link of a file, or address of a GitHub repository or release:"),
                               QLineEdit::Normal, isLink ? copied : QString(), &ok)
                               .trimmed();
    if (!ok || link.isEmpty()) {
      return;
    }
  }

  if (const auto gitHub = GitHubLink::parse(link)) {
    // a file with a tag, or the source code, is downloaded from its link; the rest
    // ("latest" included, whose file changes) goes through the list of files
    const bool file = !gitHub->name.isEmpty() &&
                      ((gitHub->kind == GitHubLink::Asset && !gitHub->tag.isEmpty()) ||
                       gitHub->kind == GitHubLink::SourceTag ||
                       gitHub->kind == GitHubLink::SourceOther);
    if (!file) {
      GitHubFilesDialog dialog(core, *gitHub, parent);
      dialog.exec();
      return;
    }
  }

  const QUrl url(link);
  if (!url.isValid() || (url.scheme() != "https" && url.scheme() != "http")) {
    QMessageBox::warning(parent, tr("Download from a link"),
                         tr("\"%1\" is not a web link.").arg(link));
    return;
  }
  core.downloadManager()->startDownloadURLs({link});
}
