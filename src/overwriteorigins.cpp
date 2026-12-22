#include "overwriteorigins.h"
#include "modlist.h"
#include "organizercore.h"
#include "settings.h"
#include <filesystemutilities.h>
#include <guessedvalue.h>
#include <log.h>
#include <utility.h>

#include <QApplication>
#include <QDialogButtonBox>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QHeaderView>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMessageBox>
#include <QSaveFile>
#include <QVBoxLayout>

#include <map>

#include <Windows.h>

using namespace MOBase;

namespace
{

// the tool a path of overwrite belongs to, for files no recorded run wrote; the path
// is relative, lower case, with forward slashes
QString toolOfPath(const QString& path)
{
  const QString name = path.section('/', -1);

  if (name == "dyndolod.esm" || name == "dyndolod.esp" || name == "occlusion.esp" ||
      path.startsWith("skse/plugins/dyndolod_data/") ||
      path.startsWith("meshes/lod/") ||
      (path.startsWith("meshes/terrain/") && path.contains("/objects/")) ||
      (path.startsWith("textures/dyndolod/") && name.contains("atlas"))) {
    return "DynDOLOD";
  }
  if (path.startsWith("textures/lod/") || path.startsWith("textures/dyndolod/")) {
    return "TexGen";
  }
  if (path.startsWith("meshes/terrain/") || path.startsWith("textures/terrain/")) {
    return "xLODGen";
  }
  if (path.startsWith("nemesis_engine/")) {
    return "Nemesis";
  }
  if (path.startsWith("pandora_engine/")) {
    return "Pandora";
  }
  if (name == "fnis.esp" || name == "animationdatasinglefile.txt" ||
      name == "animationsetdatasinglefile.txt" ||
      (path.startsWith("meshes/") && path.contains("/behaviors/")) ||
      (path.startsWith("meshes/") && path.contains("/characters/") &&
       name.endsWith(".hkx"))) {
    return "Behavior engine";
  }
  if (name == "synthesis.esp") {
    return "Synthesis";
  }
  if (name == "pgpatcher.esp" || name == "parallaxgen.esp" ||
      name == "parallaxgen_diff.json" ||
      (name.startsWith("pg_") && name.endsWith(".esp"))) {
    return "PGPatcher";
  }
  if (path.startsWith("calientetools/")) {
    return "BodySlide";
  }
  return {};
}

QString relativeKey(const QString& root, const QString& absolute)
{
  return QDir::fromNativeSeparators(absolute.mid(root.size() + 1)).toLower();
}

}  // namespace

OverwriteOrigins::OverwriteOrigins(QString overwritePath, QString journalPath)
    : m_Overwrite(QDir::fromNativeSeparators(std::move(overwritePath))),
      m_Journal(std::move(journalPath))
{
  while (m_Overwrite.endsWith('/')) {
    m_Overwrite.chop(1);
  }
}

OverwriteOrigins::Snapshot OverwriteOrigins::snapshot() const
{
  Snapshot result;
  QDirIterator it(m_Overwrite, QDir::Files | QDir::Hidden | QDir::System,
                  QDirIterator::Subdirectories);
  while (it.hasNext()) {
    it.next();
    const QFileInfo info = it.fileInfo();
    result.insert(relativeKey(m_Overwrite, info.absoluteFilePath()),
                  Stamp{info.size(), info.lastModified().toMSecsSinceEpoch()});
  }
  return result;
}

void OverwriteOrigins::record(const Snapshot& before, const QString& program)
{
  const Snapshot after = snapshot();
  int written          = 0;

  std::scoped_lock lock(m_Mutex);
  loadLocked();
  for (auto it = after.begin(); it != after.end(); ++it) {
    const auto old = before.find(it.key());
    if (old == before.end() || !(old.value() == it.value())) {
      m_Programs.insert(it.key(), program);
      ++written;
    }
  }
  if (written > 0) {
    log::info("{} file(s) of overwrite written by {}", written, program);
    saveLocked();
  }
}

QString OverwriteOrigins::programOf(const QString& relativePath) const
{
  const QString key = QDir::fromNativeSeparators(relativePath).toLower();
  {
    std::scoped_lock lock(m_Mutex);
    const_cast<OverwriteOrigins*>(this)->loadLocked();
    const auto it = m_Programs.find(key);
    if (it != m_Programs.end()) {
      return it.value();
    }
  }
  return toolOfPath(key);
}

void OverwriteOrigins::prune()
{
  std::scoped_lock lock(m_Mutex);
  loadLocked();
  bool changed = false;
  for (auto it = m_Programs.begin(); it != m_Programs.end();) {
    if (!QFileInfo::exists(m_Overwrite + "/" + it.key())) {
      it      = m_Programs.erase(it);
      changed = true;
    } else {
      ++it;
    }
  }
  if (changed) {
    saveLocked();
  }
}

void OverwriteOrigins::loadLocked()
{
  if (m_Loaded) {
    return;
  }
  m_Loaded = true;

  QFile file(m_Journal);
  if (!file.open(QIODevice::ReadOnly)) {
    return;
  }
  const QJsonObject files =
      QJsonDocument::fromJson(file.readAll()).object().value("files").toObject();
  for (auto it = files.begin(); it != files.end(); ++it) {
    m_Programs.insert(it.key(), it.value().toString());
  }
}

void OverwriteOrigins::saveLocked() const
{
  QJsonObject files;
  for (auto it = m_Programs.begin(); it != m_Programs.end(); ++it) {
    files.insert(it.key(), it.value());
  }
  QJsonObject root;
  root.insert("version", 1);
  root.insert("files", files);

  QSaveFile file(m_Journal);
  if (!file.open(QIODevice::WriteOnly)) {
    log::warn("cannot write {}: {}", m_Journal, file.errorString());
    return;
  }
  file.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
  if (!file.commit()) {
    log::warn("cannot write {}: {}", m_Journal, file.errorString());
  }
}

namespace
{
enum Columns
{
  ProgramColumn,
  FilesColumn,
  ModColumn
};
constexpr int FilesRole = Qt::UserRole;
}  // namespace

OverwriteSortDialog::OverwriteSortDialog(OrganizerCore& core, OverwriteOrigins& origins,
                                         QWidget* parent)
    : QDialog(parent), m_core(core), m_origins(origins)
{
  setWindowTitle(tr("Sort overwrite by program"));
  resize(800, 500);

  auto* layout = new QVBoxLayout(this);
  m_summary    = new QLabel;
  m_summary->setWordWrap(true);
  layout->addWidget(m_summary);

  m_list = new QTreeWidget;
  m_list->setHeaderLabels({tr("Program"), tr("Files"), tr("Move to mod")});
  m_list->setRootIsDecorated(false);
  m_list->setEditTriggers(QAbstractItemView::DoubleClicked |
                          QAbstractItemView::EditKeyPressed);
  layout->addWidget(m_list, 1);

  auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close);
  m_move =
      buttons->addButton(tr("Move the checked files"), QDialogButtonBox::ActionRole);
  layout->addWidget(buttons);

  connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
  connect(m_move, &QPushButton::clicked, this, [this] {
    moveChecked();
  });

  fill();
}

void OverwriteSortDialog::fill()
{
  m_list->clear();
  m_origins.prune();

  const QString root = m_origins.overwritePath();
  std::map<QString, QStringList> byProgram;
  int unknown = 0;
  QDirIterator it(root, QDir::Files | QDir::Hidden | QDir::System,
                  QDirIterator::Subdirectories);
  while (it.hasNext()) {
    it.next();
    const QString relative = it.filePath().mid(root.size() + 1);
    const QString program  = m_origins.programOf(relative);
    if (program.isEmpty()) {
      ++unknown;
      continue;
    }
    byProgram[program].append(relative);
  }

  for (const auto& [program, files] : byProgram) {
    auto* item = new QTreeWidgetItem(m_list);
    item->setText(ProgramColumn, program);
    item->setData(FilesColumn, Qt::DisplayRole, static_cast<int>(files.size()));
    item->setData(ProgramColumn, FilesRole, files);
    item->setText(ModColumn, tr("%1 Output").arg(program));
    item->setFlags(item->flags() | Qt::ItemIsEditable | Qt::ItemIsUserCheckable);
    item->setCheckState(ProgramColumn, Qt::Checked);
  }
  m_list->header()->resizeSections(QHeaderView::ResizeToContents);

  m_summary->setText(
      tr("Files of overwrite by the program that wrote them, as noted when Mod "
         "Organizer started it, or as told by their path. %1 file(s) from an unknown "
         "program stay in overwrite. Double-click a mod name to change it; an existing "
         "mod receives the files and keeps its place, a new one is enabled at the end.")
          .arg(unknown));
  m_move->setEnabled(!byProgram.empty());
}

void OverwriteSortDialog::moveChecked()
{
  const QString root    = m_origins.overwritePath();
  const QString modsDir = QDir::fromNativeSeparators(m_core.settings().paths().mods());
  QStringList created;
  int moved = 0, failed = 0;

  // an output made again replaces the one its mod has, which cannot be undone
  int replaced = 0;
  QStringList receivers;
  for (int i = 0; i < m_list->topLevelItemCount(); ++i) {
    const QTreeWidgetItem* item = m_list->topLevelItem(i);
    GuessedValue<QString> name(item->text(ModColumn).trimmed(), GUESS_USER);
    name.setFilter(&fixDirectoryName);
    if (item->checkState(ProgramColumn) != Qt::Checked || name->isEmpty() ||
        m_core.modList()->getMod(name) == nullptr) {
      continue;
    }
    const QString target = modsDir + "/" + static_cast<const QString&>(name);
    int existing         = 0;
    for (const QString& relative :
         item->data(ProgramColumn, FilesRole).toStringList()) {
      existing += QFileInfo::exists(target + "/" + relative) ? 1 : 0;
    }
    if (existing > 0) {
      replaced += existing;
      receivers.append(QString("%1 (%2)").arg(name).arg(existing));
    }
  }
  if (replaced > 0) {
    if (QMessageBox::question(this, windowTitle(),
                              tr("%1 file(s) already in these mods will be replaced by "
                                 "the ones of overwrite:")
                                      .arg(replaced) +
                                  "\n\n" + receivers.join("\n") + "\n\n" +
                                  tr("Continue?")) != QMessageBox::Yes) {
      return;
    }
    log::info("overwrite sorted: {} file(s) replaced in {}", replaced,
              receivers.join(", "));
  }

  QApplication::setOverrideCursor(Qt::WaitCursor);
  for (int i = 0; i < m_list->topLevelItemCount(); ++i) {
    QTreeWidgetItem* item = m_list->topLevelItem(i);
    if (item->checkState(ProgramColumn) != Qt::Checked) {
      continue;
    }

    GuessedValue<QString> name(item->text(ModColumn).trimmed(), GUESS_USER);
    name.setFilter(&fixDirectoryName);
    if (name->isEmpty()) {
      continue;
    }

    QString target;
    if (m_core.modList()->getMod(name) != nullptr) {
      target = modsDir + "/" + static_cast<const QString&>(name);
    } else {
      const IModInterface* mod = m_core.createMod(name);
      if (mod == nullptr) {
        continue;
      }
      target = QDir::fromNativeSeparators(mod->absolutePath());
      created.append(mod->name());
    }

    for (const QString& relative :
         item->data(ProgramColumn, FilesRole).toStringList()) {
      const QString from = root + "/" + relative;
      const QString to   = target + "/" + relative;
      QDir().mkpath(QFileInfo(to).absolutePath());
      if (MoveFileExW(QDir::toNativeSeparators(from).toStdWString().c_str(),
                      QDir::toNativeSeparators(to).toStdWString().c_str(),
                      MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
        ++moved;
      } else {
        ++failed;
        log::warn("cannot move {} to {}: {}", from, to,
                  formatSystemMessage(GetLastError()));
      }
    }
  }

  // the folders the moves emptied, deepest first
  QStringList folders;
  QDirIterator dirs(root, QDir::Dirs | QDir::NoDotAndDotDot,
                    QDirIterator::Subdirectories);
  while (dirs.hasNext()) {
    folders.append(dirs.next());
  }
  std::sort(folders.begin(), folders.end(), [](const QString& a, const QString& b) {
    return a.size() > b.size();
  });
  for (const QString& folder : folders) {
    QDir().rmdir(folder);
  }
  QApplication::restoreOverrideCursor();

  log::info("overwrite sorted: {} file(s) moved, {} failed, new mods: {}", moved,
            failed, created.join(", "));

  m_core.refresh();
  if (!created.isEmpty()) {
    m_core.onNextRefresh(
        [core = &m_core, created] {
          core->modList()->setActive(created, true);
        },
        OrganizerCore::RefreshCallbackGroup::INTERNAL,
        OrganizerCore::RefreshCallbackMode::RUN_NOW_IF_POSSIBLE);
  }

  if (failed > 0) {
    QMessageBox::warning(this, windowTitle(),
                         tr("%1 file(s) could not be moved; they stay in overwrite. "
                            "See the log.")
                             .arg(failed));
  }
  fill();
}
