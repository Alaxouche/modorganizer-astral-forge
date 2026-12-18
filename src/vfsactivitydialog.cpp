#include "vfsactivitydialog.h"
#include "organizercore.h"
#include "settings.h"
#include "shared/directoryentry.h"
#include "shared/fileentry.h"
#include "shared/filesorigin.h"
#include <iplugingame.h>
#include <log.h>

#include <cmath>

#include <QApplication>
#include <QCoreApplication>
#include <QDateTime>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QMessageBox>
#include <QPushButton>
#include <QTabWidget>
#include <QTextStream>
#include <QVBoxLayout>

#include <unordered_map>

using namespace MOBase;

namespace
{

// the most rows a list shows; the sums per mod count every row
constexpr int MaxRows = 5000;

QTreeWidget* makeList(const QStringList& headers)
{
  auto* list = new QTreeWidget;
  list->setHeaderLabels(headers);
  list->setRootIsDecorated(false);
  list->setUniformRowHeights(true);
  list->setAlternatingRowColors(true);
  list->setSortingEnabled(true);
  list->setSelectionMode(QAbstractItemView::ExtendedSelection);
  // the numbers stay next to their header instead of following a stretched last column
  list->header()->setStretchLastSection(false);
  return list;
}

// numbers are set as numbers, so that the columns sort as numbers
void setNumber(QTreeWidgetItem* item, int column, double value)
{
  // a few significant digits: 127.704 us read like 127704 with a French separator
  const double scale = value >= 100.0 ? 1.0 : value >= 1.0 ? 10.0 : 1000.0;
  item->setData(column, Qt::DisplayRole, std::round(value * scale) / scale);
  item->setTextAlignment(column, Qt::AlignRight | Qt::AlignVCenter);
}

void setNumber(QTreeWidgetItem* item, int column, qulonglong value)
{
  item->setData(column, Qt::DisplayRole, value);
  item->setTextAlignment(column, Qt::AlignRight | Qt::AlignVCenter);
}

}  // namespace

VfsActivityDialog::VfsActivityDialog(OrganizerCore& core, QWidget* parent)
    : QDialog(parent), m_core(core)
{
  setWindowTitle(tr("VFS activity"));
  resize(1100, 650);

  auto* layout = new QVBoxLayout(this);

  m_enable = new QCheckBox(tr("Count what programs ask of the VFS"));
  m_enable->setToolTip(
      tr("Creates usvfs_stats.enable next to usvfs_x64.dll. Programs started after "
         "this are counted; it slows the VFS down a little. Turn it off before a "
         "Wabbajack compile."));
  m_enable->setChecked(QFileInfo::exists(enableFile()));
  layout->addWidget(m_enable);

  auto* warning =
      new QLabel(tr("Leave this off when the list is compiled for Wabbajack: the file "
                    "usvfs_stats.enable would ship with it."));
  warning->setWordWrap(true);
  layout->addWidget(warning);

  auto* top = new QHBoxLayout;
  top->addWidget(new QLabel(tr("Program:")));
  m_files = new QComboBox;
  m_files->setSizeAdjustPolicy(QComboBox::AdjustToContents);
  top->addWidget(m_files, 1);
  auto* reload = new QPushButton(tr("Reload"));
  top->addWidget(reload);
  auto* clear = new QPushButton(tr("Delete the counts"));
  top->addWidget(clear);
  layout->addLayout(top);

  m_summary = new QLabel;
  m_summary->setWordWrap(true);
  layout->addWidget(m_summary);

  auto* tabs = new QTabWidget;
  m_mods     = makeList({tr("Mod"), tr("Calls"), tr("Time (ms)"), tr("Paths")});
  m_paths    = makeList({tr("Path"), tr("Mod"), tr("Hook"), tr("Outcome"), tr("Reason"),
                         tr("Calls"), tr("Time (ms)")});
  m_hooks    = makeList({tr("Hook"), tr("Calls"), tr("Time (ms)"), tr("us/call"),
                         tr("Rerouted"), tr("Failed"), tr("Missing"), tr("Answered")});
  tabs->addTab(m_mods, tr("Per mod"));
  tabs->addTab(m_paths, tr("Per path"));
  tabs->addTab(m_hooks, tr("Per hook"));
  layout->addWidget(tabs, 1);

  auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close);
  layout->addWidget(buttons);

  connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
  connect(m_enable, &QCheckBox::toggled, this, [this](bool on) {
    if (on) {
      QFile file(enableFile());
      if (!file.open(QIODevice::WriteOnly)) {
        QMessageBox::warning(this, tr("VFS activity"),
                             tr("Cannot create %1: %2")
                                 .arg(QDir::toNativeSeparators(enableFile()))
                                 .arg(file.errorString()));
        m_enable->setChecked(false);
      }
    } else if (QFileInfo::exists(enableFile()) && !QFile::remove(enableFile())) {
      QMessageBox::warning(
          this, tr("VFS activity"),
          tr("Cannot delete %1.").arg(QDir::toNativeSeparators(enableFile())));
      m_enable->setChecked(true);
    }
  });
  connect(reload, &QPushButton::clicked, this, [this] {
    listFiles();
  });
  connect(clear, &QPushButton::clicked, this, [this] {
    clearFiles();
  });
  connect(m_files, &QComboBox::currentIndexChanged, this, [this] {
    load();
  });

  listFiles();
}

QString VfsActivityDialog::enableFile()
{
  // usvfs looks for it next to its DLL, in the folder of Mod Organizer
  return QCoreApplication::applicationDirPath() + "/usvfs_stats.enable";
}

QString VfsActivityDialog::statsFolder()
{
  return QCoreApplication::applicationDirPath() + "/logs/usvfs-stats";
}

void VfsActivityDialog::listFiles()
{
  const QString previous = m_files->currentData().toString();
  QSignalBlocker blocker(m_files);
  m_files->clear();

  // one set of files per process: <exe>-<pid>.txt, .csv and .paths.tsv
  QFileInfoList files =
      QDir(statsFolder()).entryInfoList({"*.csv"}, QDir::Files, QDir::Time);
  for (const QFileInfo& file : files) {
    const QString base = file.absolutePath() + "/" + file.completeBaseName();
    m_files->addItem(
        tr("%1, %2")
            .arg(file.completeBaseName())
            .arg(QLocale().toString(file.lastModified(), QLocale::ShortFormat)),
        base);
  }
  const int index = m_files->findData(previous);
  m_files->setCurrentIndex(index >= 0 ? index : 0);
  blocker.unblock();
  load();
}

void VfsActivityDialog::clearFiles()
{
  const QString folder = statsFolder();
  int removed          = 0;
  for (const QFileInfo& file :
       QDir(folder).entryInfoList({"*.csv", "*.txt", "*.tsv"}, QDir::Files)) {
    if (QFile::remove(file.absoluteFilePath())) {
      ++removed;
    }
  }
  log::debug("{} usvfs count file(s) deleted", removed);
  listFiles();
}

void VfsActivityDialog::load()
{
  m_hooks->clear();
  m_paths->clear();
  m_mods->clear();

  const QString base = m_files->currentData().toString();
  if (base.isEmpty()) {
    m_summary->setText(
        m_enable->isChecked()
            ? tr("Nothing counted yet: start a program from Mod Organizer.")
            : tr("Nothing counted: turn the counts on, then start a program from Mod "
                 "Organizer."));
    return;
  }

  QApplication::setOverrideCursor(Qt::WaitCursor);
  loadHooks(base + ".csv");
  loadPaths(base + ".paths.tsv");
  QApplication::restoreOverrideCursor();
}

void VfsActivityDialog::loadHooks(const QString& csvPath)
{
  QFile file(csvPath);
  if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
    return;
  }

  // snapshot,elapsed_s,hook,calls,time_us,real_us,nested,rerouted,failed,missing,
  // answered,nested_us; a snapshot every 5 s, the last one counts everything
  QTextStream in(&file);
  in.readLine();
  QString lastSnapshot;
  QString elapsed;
  std::vector<QStringList> rows;
  while (!in.atEnd()) {
    QStringList fields = in.readLine().split(',');
    if (fields.size() < 12) {
      continue;
    }
    // usvfs before astral-forge.15 wrote the elapsed time with the locale of the
    // program, a comma in French: the two halves are joined again
    while (fields.size() > 12) {
      fields[1] += "." + fields[2];
      fields.removeAt(2);
    }
    if (fields[0] != lastSnapshot) {
      lastSnapshot = fields[0];
      rows.clear();
    }
    elapsed = fields[1];
    rows.push_back(std::move(fields));
  }

  double totalMs = 0;
  m_hooks->setSortingEnabled(false);
  for (const QStringList& fields : rows) {
    auto* item          = new QTreeWidgetItem;
    const auto calls    = fields[3].toULongLong();
    const double timeMs = fields[4].toDouble() / 1000.0;
    item->setText(0, fields[2]);
    setNumber(item, 1, static_cast<qulonglong>(calls));
    setNumber(item, 2, timeMs);
    setNumber(item, 3, calls > 0 ? fields[4].toDouble() / calls : 0.0);
    setNumber(item, 4, fields[7].toULongLong());
    setNumber(item, 5, fields[8].toULongLong());
    setNumber(item, 6, fields[9].toULongLong());
    setNumber(item, 7, fields[10].toULongLong());
    m_hooks->addTopLevelItem(item);
    if (!fields[2].startsWith("phase:")) {
      totalMs += timeMs;
    }
  }
  m_hooks->setSortingEnabled(true);
  m_hooks->sortByColumn(2, Qt::DescendingOrder);
  m_hooks->header()->resizeSections(QHeaderView::ResizeToContents);

  m_summary->setText(tr("%1 s of counts, %2 ms spent in the VFS hooks. Paths are "
                        "written once a minute and when the program ends.")
                         .arg(elapsed)
                         .arg(QString::number(totalMs, 'f', 0)));
}

void VfsActivityDialog::loadPaths(const QString& tsvPath)
{
  QFile file(tsvPath);
  if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
    return;
  }

  struct ModSum
  {
    qulonglong calls = 0;
    double timeUs    = 0;
    qulonglong paths = 0;
  };
  std::unordered_map<std::wstring, ModSum> mods;
  std::unordered_map<std::wstring, QString> originCache;

  // hook, outcome, reason, calls, time_us, path; most time first
  QTextStream in(&file);
  in.setEncoding(QStringConverter::Utf8);
  in.readLine();
  int rows = 0;
  m_paths->setSortingEnabled(false);
  while (!in.atEnd()) {
    const QStringList fields = in.readLine().split('\t');
    if (fields.size() < 6) {
      continue;
    }
    const QString& path    = fields[5];
    const std::wstring key = path.toLower().toStdWString();
    auto cached            = originCache.find(key);
    if (cached == originCache.end()) {
      cached = originCache.emplace(key, originOf(path)).first;
    }
    const QString& origin = cached->second;

    const auto calls    = fields[3].toULongLong();
    const double timeUs = fields[4].toDouble();
    ModSum& sum         = mods[origin.toStdWString()];
    sum.calls += calls;
    sum.timeUs += timeUs;
    ++sum.paths;

    if (rows < MaxRows) {
      auto* item = new QTreeWidgetItem;
      item->setText(0, path);
      item->setText(1, origin);
      item->setText(2, fields[0]);
      item->setText(3, fields[1]);
      item->setText(4, fields[2]);
      setNumber(item, 5, static_cast<qulonglong>(calls));
      setNumber(item, 6, timeUs / 1000.0);
      m_paths->addTopLevelItem(item);
      ++rows;
    }
  }
  m_paths->setSortingEnabled(true);
  m_paths->sortByColumn(6, Qt::DescendingOrder);
  m_paths->header()->resizeSections(QHeaderView::ResizeToContents);

  m_mods->setSortingEnabled(false);
  for (const auto& [name, sum] : mods) {
    auto* item = new QTreeWidgetItem;
    item->setText(0, QString::fromStdWString(name));
    setNumber(item, 1, sum.calls);
    setNumber(item, 2, sum.timeUs / 1000.0);
    setNumber(item, 3, sum.paths);
    m_mods->addTopLevelItem(item);
  }
  m_mods->setSortingEnabled(true);
  m_mods->sortByColumn(2, Qt::DescendingOrder);
  m_mods->header()->resizeSections(QHeaderView::ResizeToContents);
}

QString VfsActivityDialog::originOf(QString path) const
{
  if (path.startsWith(R"(\??\)") || path.startsWith(R"(\\?\)")) {
    path.remove(0, 4);
  }
  path = QDir::fromNativeSeparators(path);

  const auto below = [&path](const QString& folder, QString& rest) {
    const QString prefix = QDir::fromNativeSeparators(folder) + "/";
    if (!path.startsWith(prefix, Qt::CaseInsensitive)) {
      return false;
    }
    rest = path.mid(prefix.size());
    return true;
  };

  QString rest;
  if (below(m_core.settings().paths().mods(), rest)) {
    return rest.section('/', 0, 0);
  }
  if (below(m_core.settings().paths().overwrite(), rest)) {
    return tr("Overwrite");
  }

  const auto* game = m_core.managedGame();
  if (game != nullptr && below(game->dataDirectory().absolutePath(), rest)) {
    const auto* structure = m_core.directoryStructure();
    if (structure != nullptr && !rest.isEmpty()) {
      const auto file =
          structure->searchFile(QDir::toNativeSeparators(rest).toStdWString());
      if (file.get() != nullptr) {
        return QString::fromStdWString(
            structure->getOriginByID(file->getOrigin()).getName());
      }
    }
    return tr("(data folder, in no mod)");
  }

  return tr("(outside the data folder)");
}
