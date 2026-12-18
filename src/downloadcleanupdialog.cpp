#include "downloadcleanupdialog.h"
#include "downloadmanager.h"
#include "modinfo.h"
#include "organizercore.h"
#include "settings.h"
#include <log.h>
#include <utility.h>

#include <QCryptographicHash>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHeaderView>
#include <QLocale>
#include <QMessageBox>
#include <QSettings>
#include <QVBoxLayout>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <map>

#include <Windows.h>
#include <shellapi.h>

using namespace MOBase;

namespace
{

enum Columns
{
  NameColumn,
  SizeColumn,
  VersionColumn,
  NoteColumn
};

constexpr int PathRole = Qt::UserRole;
constexpr int SizeRole = Qt::UserRole + 1;

QByteArray md5Of(const QString& path)
{
  QFile file(path);
  if (!file.open(QIODevice::ReadOnly)) {
    return {};
  }
  QCryptographicHash hash(QCryptographicHash::Md5);
  if (!hash.addData(&file)) {
    return {};
  }
  return hash.result();
}

}  // namespace

std::vector<DownloadCleanupDialog::Group>
DownloadCleanupDialog::scan(const QString& folder,
                            const QHash<QString, QString>& usedBy)
{
  std::vector<Archive> archives;
  for (const QFileInfo& info : QDir(folder).entryInfoList(QDir::Files, QDir::Name)) {
    const QString suffix = info.suffix().toLower();
    if (suffix == "meta" || suffix == "unfinished") {
      continue;
    }
    Archive a;
    a.path   = info.absoluteFilePath();
    a.name   = info.fileName();
    a.size   = info.size();
    a.time   = info.lastModified();
    a.usedBy = usedBy.value(a.name.toLower());

    const QString metaPath = a.path + ".meta";
    if (QFileInfo::exists(metaPath)) {
      QSettings meta(metaPath, QSettings::IniFormat);
      a.game      = meta.value("gameName").toString();
      a.modID     = meta.value("modID", 0).toInt();
      a.fileID    = meta.value("fileID", 0).toInt();
      a.nexusName = meta.value("name").toString();
      a.version   = meta.value("version").toString();
    }
    archives.push_back(std::move(a));
  }

  std::vector<Group> groups;
  std::vector<char> listed(archives.size(), 0);

  // older versions of the same Nexus file: the newest file id is kept
  std::map<QString, std::vector<size_t>> byFile;
  for (size_t i = 0; i < archives.size(); ++i) {
    const Archive& a = archives[i];
    if (a.modID > 0 && !a.nexusName.isEmpty()) {
      byFile[a.game.toLower() + "|" + QString::number(a.modID) + "|" +
             a.nexusName.toLower()]
          .push_back(i);
    }
  }
  for (auto& [key, members] : byFile) {
    if (members.size() < 2) {
      continue;
    }
    std::sort(members.begin(), members.end(), [&](size_t l, size_t r) {
      if (archives[l].fileID != archives[r].fileID) {
        return archives[l].fileID > archives[r].fileID;
      }
      return archives[l].time > archives[r].time;
    });
    Group g;
    g.kept = archives[members.front()];
    g.title =
        tr("Older versions of \"%1\" (mod %2)").arg(g.kept.nexusName).arg(g.kept.modID);
    for (size_t m = 1; m < members.size(); ++m) {
      g.others.push_back(archives[members[m]]);
      listed[members[m]] = 1;
    }
    listed[members.front()] = 1;
    groups.push_back(std::move(g));
  }

  // the same content: same size first, then the same MD5
  std::map<qint64, std::vector<size_t>> bySize;
  for (size_t i = 0; i < archives.size(); ++i) {
    if (archives[i].size > 0) {
      bySize[archives[i].size].push_back(i);
    }
  }
  for (const auto& [size, members] : bySize) {
    if (members.size() < 2) {
      continue;
    }
    std::map<QByteArray, std::vector<size_t>> byHash;
    for (size_t i : members) {
      const QByteArray hash = md5Of(archives[i].path);
      if (!hash.isEmpty()) {
        byHash[hash].push_back(i);
      }
    }
    for (auto& [hash, same] : byHash) {
      if (same.size() < 2) {
        continue;
      }
      // kept: one a mod was installed from, else one with Nexus data, else the oldest
      std::sort(same.begin(), same.end(), [&](size_t l, size_t r) {
        const Archive& a = archives[l];
        const Archive& b = archives[r];
        if (a.usedBy.isEmpty() != b.usedBy.isEmpty()) {
          return !a.usedBy.isEmpty();
        }
        if ((a.modID > 0) != (b.modID > 0)) {
          return a.modID > 0;
        }
        return a.time < b.time;
      });
      Group g;
      g.kept  = archives[same.front()];
      g.title = tr("Same content as \"%1\" (MD5 %2)")
                    .arg(g.kept.name)
                    .arg(QString::fromLatin1(hash.toHex()));
      for (size_t m = 1; m < same.size(); ++m) {
        // a file already listed as an older version is not listed twice
        if (!listed[same[m]]) {
          g.others.push_back(archives[same[m]]);
        }
      }
      if (!g.others.empty()) {
        groups.push_back(std::move(g));
      }
    }
  }

  return groups;
}

DownloadCleanupDialog::DownloadCleanupDialog(OrganizerCore& core, QWidget* parent)
    : QDialog(parent), m_core(core)
{
  setWindowTitle(tr("Clean up downloads"));
  resize(1000, 600);

  auto* layout = new QVBoxLayout(this);
  m_summary    = new QLabel;
  m_summary->setWordWrap(true);
  layout->addWidget(m_summary);

  m_list = new QTreeWidget;
  m_list->setHeaderLabels({tr("File"), tr("Size"), tr("Version"), tr("Note")});
  m_list->setUniformRowHeights(true);
  layout->addWidget(m_list, 1);

  auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close);
  m_remove      = buttons->addButton(tr("Move the checked files to the Recycle Bin"),
                                     QDialogButtonBox::ActionRole);
  m_remove->setEnabled(false);
  layout->addWidget(buttons);

  connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
  connect(m_remove, &QPushButton::clicked, this, [this] {
    removeChecked();
  });
  connect(m_list, &QTreeWidget::itemChanged, this, [this] {
    updateSummary();
  });
  connect(&m_scan, &QFutureWatcher<std::vector<Group>>::finished, this, [this] {
    showGroups(m_scan.result());
  });

  startScan();
}

DownloadCleanupDialog::~DownloadCleanupDialog()
{
  m_scan.waitForFinished();
}

void DownloadCleanupDialog::startScan()
{
  m_list->clear();
  m_remove->setEnabled(false);
  m_summary->setText(tr("Reading the downloads folder and comparing files of the "
                        "same size..."));

  // the mods are read here, on the main thread
  QHash<QString, QString> usedBy;
  for (unsigned int i = 0; i < ModInfo::getNumMods(); ++i) {
    const ModInfo::Ptr mod = ModInfo::getByIndex(i);
    if (mod->isSeparator() || mod->isOverwrite() || mod->isForeign()) {
      continue;
    }
    for (const QString& file : mod->installationFiles()) {
      if (!file.isEmpty()) {
        usedBy.insert(QFileInfo(file).fileName().toLower(), mod->name());
      }
    }
  }

  const QString folder = m_core.downloadManager()->getOutputDirectory();
  m_scan.setFuture(QtConcurrent::run([folder, usedBy] {
    return scan(folder, usedBy);
  }));
}

void DownloadCleanupDialog::showGroups(const std::vector<Group>& groups)
{
  QSignalBlocker blocker(m_list);
  m_list->clear();

  const QLocale locale;
  const auto fileItem = [&](QTreeWidgetItem* parent, const Archive& a) {
    auto* item = new QTreeWidgetItem(parent);
    item->setText(NameColumn, a.name);
    item->setText(SizeColumn, locale.formattedDataSize(a.size));
    item->setTextAlignment(SizeColumn, Qt::AlignRight | Qt::AlignVCenter);
    item->setText(VersionColumn, a.version);
    item->setData(NameColumn, PathRole, a.path);
    item->setData(NameColumn, SizeRole, a.size);
    item->setToolTip(NameColumn, QDir::toNativeSeparators(a.path));
    return item;
  };

  for (const Group& g : groups) {
    auto* top = new QTreeWidgetItem(m_list);
    top->setText(NameColumn, g.title);
    top->setFirstColumnSpanned(true);
    QFont bold = top->font(NameColumn);
    bold.setBold(true);
    top->setFont(NameColumn, bold);

    auto* kept = fileItem(top, g.kept);
    kept->setText(
        NoteColumn,
        g.kept.usedBy.isEmpty()
            ? tr("kept")
            : tr("kept, mod \"%1\" was installed from it").arg(g.kept.usedBy));
    kept->setDisabled(true);

    for (const Archive& a : g.others) {
      auto* item = fileItem(top, a);
      if (a.usedBy.isEmpty()) {
        item->setCheckState(NameColumn, Qt::Checked);
      } else {
        // left to the user: reinstalling that mod needs it
        item->setCheckState(NameColumn, Qt::Unchecked);
        item->setText(NoteColumn, tr("mod \"%1\" was installed from it").arg(a.usedBy));
      }
    }
    top->setExpanded(true);
  }

  m_list->header()->resizeSections(QHeaderView::ResizeToContents);
  blocker.unblock();
  updateSummary();
}

void DownloadCleanupDialog::updateSummary()
{
  qint64 bytes = 0;
  int files    = 0;
  for (int i = 0; i < m_list->topLevelItemCount(); ++i) {
    const QTreeWidgetItem* top = m_list->topLevelItem(i);
    for (int c = 0; c < top->childCount(); ++c) {
      const QTreeWidgetItem* item = top->child(c);
      if (!item->isDisabled() && item->checkState(NameColumn) == Qt::Checked) {
        bytes += item->data(NameColumn, SizeRole).toLongLong();
        ++files;
      }
    }
  }

  if (m_list->topLevelItemCount() == 0) {
    m_summary->setText(tr("Nothing to clean up: no older versions of a Nexus file and "
                          "no files with the same content."));
  } else {
    m_summary->setText(tr("%1 group(s). %2 file(s) checked, %3.")
                           .arg(m_list->topLevelItemCount())
                           .arg(files)
                           .arg(QLocale().formattedDataSize(bytes)));
  }
  m_remove->setEnabled(files > 0);
}

void DownloadCleanupDialog::removeChecked()
{
  QStringList paths;
  for (int i = 0; i < m_list->topLevelItemCount(); ++i) {
    const QTreeWidgetItem* top = m_list->topLevelItem(i);
    for (int c = 0; c < top->childCount(); ++c) {
      const QTreeWidgetItem* item = top->child(c);
      if (!item->isDisabled() && item->checkState(NameColumn) == Qt::Checked) {
        const QString path = item->data(NameColumn, PathRole).toString();
        paths.append(QDir::toNativeSeparators(path));
        if (QFileInfo::exists(path + ".meta")) {
          paths.append(QDir::toNativeSeparators(path + ".meta"));
        }
      }
    }
  }
  if (paths.isEmpty()) {
    return;
  }

  if (QMessageBox::question(
          this, tr("Clean up downloads"),
          tr("Move %n file(s) to the Recycle Bin?", "", static_cast<int>(paths.size())),
          QMessageBox::Yes | QMessageBox::No) != QMessageBox::Yes) {
    return;
  }

  // Not shellDelete: without a question, Windows deletes for good a file the Recycle
  // Bin cannot take (larger than it, or a drive without one). FOF_WANTNUKEWARNING asks
  // first for those.
  std::wstring from;
  for (const QString& path : paths) {
    from += path.toStdWString();
    from += L'\0';
  }
  from += L'\0';
  SHFILEOPSTRUCTW op{};
  op.hwnd          = reinterpret_cast<HWND>(winId());
  op.wFunc         = FO_DELETE;
  op.pFrom         = from.c_str();
  op.fFlags        = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_WANTNUKEWARNING;
  const int result = SHFileOperationW(&op);
  if (result != 0) {
    log::error("moving downloads to the Recycle Bin failed: error {}", result);
  } else if (op.fAnyOperationsAborted) {
    log::info("moving downloads to the Recycle Bin was cancelled");
  } else {
    log::info("{} download file(s) moved to the Recycle Bin", paths.size());
  }

  m_core.downloadManager()->refreshList();
  startScan();
}
