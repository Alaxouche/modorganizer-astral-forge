#include "collectionexport.h"
#include "downloadmanager.h"
#include "modinfo.h"
#include "organizercore.h"
#include "pluginlist.h"
#include "settings.h"
#include "shared/directoryentry.h"
#include "shared/fileentry.h"
#include "shared/fileregister.h"
#include "shared/filesorigin.h"
#include <archive/archive.h>
#include <iplugingame.h>
#include <log.h>
#include <report.h>
#include <utility.h>

#include <QCheckBox>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QFutureWatcher>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProgressDialog>
#include <QPushButton>
#include <QRandomGenerator>
#include <QSaveFile>
#include <QTemporaryDir>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <QtConcurrent/QtConcurrentRun>

#include <array>
#include <atomic>
#include <map>
#include <set>

using namespace MOBase;
using namespace MOShared;

namespace
{

constexpr int EntryRole = Qt::UserRole + 1;

quint32 crc32(const QByteArray& data)
{
  static const auto table = [] {
    std::array<quint32, 256> t{};
    for (quint32 i = 0; i < 256; ++i) {
      quint32 c = i;
      for (int k = 0; k < 8; ++k) {
        c = (c & 1) != 0 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
      }
      t[i] = c;
    }
    return t;
  }();
  quint32 crc = 0xFFFFFFFFu;
  for (const char byte : data) {
    crc = table[(crc ^ static_cast<quint8>(byte)) & 0xFF] ^ (crc >> 8);
  }
  return crc ^ 0xFFFFFFFFu;
}

// a zip with one file, compressed
QByteArray zipOf(const QByteArray& name, const QByteArray& data)
{
  // what qCompress gives is the size on 4 bytes, then a zlib stream: 2 bytes, the
  // deflate data a zip holds, and 4 bytes of checksum
  const QByteArray zlib    = qCompress(data, 9);
  const QByteArray deflate = zlib.mid(6, zlib.size() - 10);
  const quint32 crc        = crc32(data);

  const QDateTime now = QDateTime::currentDateTime();
  const quint16 time =
      static_cast<quint16>((now.time().hour() << 11) | (now.time().minute() << 5) |
                           (now.time().second() / 2));
  const quint16 date = static_cast<quint16>(
      ((now.date().year() - 1980) << 9) | (now.date().month() << 5) | now.date().day());

  QByteArray out;
  const auto put16 = [&out](quint32 v) {
    out.append(static_cast<char>(v & 0xFF)).append(static_cast<char>((v >> 8) & 0xFF));
  };
  const auto put32 = [&put16](quint32 v) {
    put16(v & 0xFFFF);
    put16(v >> 16);
  };
  // the fields the header of the file and its line in the directory have in common
  const auto common = [&] {
    put16(20);  // version needed
    put16(0);
    put16(8);  // deflate
    put16(time);
    put16(date);
    put32(crc);
    put32(static_cast<quint32>(deflate.size()));
    put32(static_cast<quint32>(data.size()));
    put16(static_cast<quint32>(name.size()));
    put16(0);
  };

  put32(0x04034b50);
  common();
  out.append(name).append(deflate);

  const quint32 directory = static_cast<quint32>(out.size());
  put32(0x02014b50);
  put16(20);
  common();
  put16(0);  // comment
  put16(0);  // disk
  put16(0);
  put32(0);
  put32(0);  // offset of the file
  out.append(name);
  const quint32 directorySize = static_cast<quint32>(out.size()) - directory;

  put32(0x06054b50);
  put16(0);
  put16(0);
  put16(1);
  put16(1);
  put32(directorySize);
  put32(directory);
  put16(0);
  return out;
}

QString newTag()
{
  static const QString letters =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
  QString tag;
  for (int i = 0; i < 9; ++i) {
    tag.append(letters[QRandomGenerator::global()->bounded(letters.size())]);
  }
  return tag;
}

QString domainOf(OrganizerCore& core)
{
  const QString name = core.managedGame()->gameNexusName();
  return (name.isEmpty() ? core.managedGame()->gameShortName() : name).toLower();
}

}  // namespace

CollectionExportDialog::CollectionExportDialog(OrganizerCore& core, QWidget* parent)
    : QDialog(parent), m_core(core)
{
  setWindowTitle(tr("Export the list as a collection"));
  setWindowFlag(Qt::WindowMaximizeButtonHint);
  resize(900, 700);

  auto* layout = new QVBoxLayout(this);
  auto* intro  = new QLabel(tr(
      "Writes a collection file with the active mods of this profile. It holds no "
      "mod: it says which file of Nexus each one is. Vortex installs it with \"Install "
      "From File\", and the Collection Downloader of Mod Organizer opens it."));
  intro->setWordWrap(true);
  layout->addWidget(intro);

  auto* form = new QFormLayout;
  m_name     = new QLineEdit(
      m_core.currentProfile() != nullptr ? m_core.currentProfile()->name() : QString());
  form->addRow(tr("Name"), m_name);
  m_author = new QLineEdit;
  form->addRow(tr("Author"), m_author);
  m_description = new QPlainTextEdit;
  m_description->setMaximumHeight(70);
  form->addRow(tr("Description"), m_description);
  layout->addLayout(form);

  m_mods = new QTreeWidget;
  m_mods->setHeaderLabels({tr("Mod"), tr("Version"), tr("Source")});
  m_mods->setUniformRowHeights(true);
  m_mods->setAlternatingRowColors(true);
  m_mods->header()->setStretchLastSection(true);
  layout->addWidget(m_mods, 1);
  m_count = new QLabel;
  m_count->setWordWrap(true);
  layout->addWidget(m_count);

  m_rules = new QCheckBox(tr("Conflict rules, from the order of the mods"));
  m_rules->setChecked(true);
  layout->addWidget(m_rules);
  m_plugins = new QCheckBox(tr("Active plugins"));
  m_plugins->setChecked(true);
  layout->addWidget(m_plugins);
  m_md5 =
      new QCheckBox(tr("MD5 of the archives, to be sure of each file (reads all the "
                       "archives, which can take long)"));
  layout->addWidget(m_md5);

  auto* note =
      new QLabel(tr("The options chosen in the installers are not in the file: whoever "
                    "installs it chooses them again."));
  note->setWordWrap(true);
  layout->addWidget(note);

  auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel);
  m_export      = buttons->addButton(tr("Export..."), QDialogButtonBox::AcceptRole);
  layout->addWidget(buttons);
  connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
  connect(m_export, &QPushButton::clicked, this, [this] {
    save();
  });
  connect(m_mods, &QTreeWidget::itemChanged, this, [this] {
    updateCount();
  });

  listMods();
}

void CollectionExportDialog::listMods()
{
  // what the downloads say of a file: its name on Nexus and its archive
  std::map<std::pair<int, int>, int> byFile;
  DownloadManager* downloads = m_core.downloadManager();
  for (int i = 0; i < downloads->numTotalDownloads(); ++i) {
    if (const ModRepositoryFileInfo* info = downloads->getFileInfo(i);
        info != nullptr && info->modID > 0 && info->fileID > 0) {
      byFile.try_emplace({info->modID, info->fileID}, i);
    }
  }

  const QSignalBlocker blocker(m_mods);
  const QString downloadFolder = m_core.settings().paths().downloads();
  const auto profile           = m_core.currentProfile();

  auto* nexus   = new QTreeWidgetItem(m_mods, {tr("From Nexus")});
  auto* outside = new QTreeWidgetItem(m_mods, {tr("From another site")});
  auto* left    = new QTreeWidgetItem(m_mods, {tr("Left out: no known source")});

  const auto add = [&](QTreeWidgetItem* parent, Entry entry, bool checked) {
    entry.tag  = newTag();
    auto* item = new QTreeWidgetItem(
        parent,
        {entry.mod, entry.version,
         entry.external ? entry.url
                        : (entry.fileName.isEmpty() ? entry.archive : entry.fileName)});
    item->setData(0, EntryRole, static_cast<int>(m_entries.size()));
    item->setCheckState(0, checked ? Qt::Checked : Qt::Unchecked);
    m_entries.push_back(std::move(entry));
  };

  for (const auto& [priority, index] : profile->getAllIndexesByPriority()) {
    const ModInfo::Ptr info = ModInfo::getByIndex(index);
    if (!info->isRegular() || info->isSeparator() || info->isBackup() ||
        !profile->modEnabled(index)) {
      continue;
    }

    Entry entry;
    entry.mod     = info->name();
    entry.version = info->version().canonicalString();
    entry.author  = info->author();
    entry.domain  = domainOf(m_core);
    if (IPluginGame* game = m_core.getGame(info->gameName());
        game != nullptr && !game->gameNexusName().isEmpty()) {
      entry.domain = game->gameNexusName().toLower();
    }

    // the archives of the mod, when it was made from several of them
    std::vector<Entry> files;
    for (const auto& [modId, fileId] : info->installedFiles()) {
      if (modId <= 0 || fileId <= 0) {
        continue;
      }
      Entry file  = entry;
      file.modId  = modId;
      file.fileId = fileId;
      if (const auto it = byFile.find({modId, fileId}); it != byFile.end()) {
        const ModRepositoryFileInfo* d = downloads->getFileInfo(it->second);
        file.fileName                  = d->name;
        file.archive                   = downloads->getFileName(it->second);
        file.archivePath               = downloads->getFilePath(it->second);
        if (d->version.isValid()) {
          file.version = d->version.canonicalString();
        }
      }
      files.push_back(std::move(file));
    }
    if (files.size() == 1 && files.front().archive.isEmpty()) {
      files.front().archive = QFileInfo(info->installationFile()).fileName();
      const QString path    = downloadFolder + "/" + files.front().archive;
      if (!files.front().archive.isEmpty() && QFileInfo(path).isFile()) {
        files.front().archivePath = path;
      }
    }
    if (!files.empty()) {
      for (Entry& file : files) {
        if (!file.archivePath.isEmpty()) {
          file.size = QFileInfo(file.archivePath).size();
        }
        add(nexus, std::move(file), true);
      }
      continue;
    }

    if (const QString url = info->url(); url.startsWith("http", Qt::CaseInsensitive)) {
      entry.external = true;
      entry.url      = url;
      entry.archive  = QFileInfo(info->installationFile()).fileName();
      add(outside, std::move(entry), true);
      continue;
    }
    m_left.append(info->name());
    new QTreeWidgetItem(left, {info->name(), entry.version});
  }

  for (QTreeWidgetItem* group : {nexus, outside, left}) {
    group->setText(0, QString("%1 (%2)").arg(group->text(0)).arg(group->childCount()));
    group->setExpanded(group == nexus);
  }
  m_mods->resizeColumnToContents(1);
  m_mods->setColumnWidth(0, 420);
  updateCount();
}

void CollectionExportDialog::updateCount()
{
  int checked = 0;
  for (int g = 0; g < 2; ++g) {
    const QTreeWidgetItem* group = m_mods->topLevelItem(g);
    for (int i = 0; i < group->childCount(); ++i) {
      checked += group->child(i)->checkState(0) == Qt::Checked;
    }
  }
  const QLocale locale;
  m_count->setText(
      tr("Files in the collection: %1. Mods without a known source, left out: %2.")
          .arg(locale.toString(checked))
          .arg(locale.toString(m_left.size())));
  m_export->setEnabled(checked > 0);
}

bool CollectionExportDialog::hashArchives(std::vector<Entry>& entries)
{
  QProgressDialog progress(tr("Reading the archives"), tr("Cancel"), 0,
                           static_cast<int>(entries.size()), this);
  progress.setWindowModality(Qt::WindowModal);
  progress.setMinimumDuration(0);

  std::atomic<int> done{0};
  std::atomic<bool> stop{false};
  QFutureWatcher<void> watcher;
  QEventLoop loop;
  connect(&watcher, &QFutureWatcher<void>::finished, &loop, &QEventLoop::quit);
  QTimer timer;
  connect(&timer, &QTimer::timeout, &progress, [&] {
    if (progress.wasCanceled()) {
      stop = true;
    } else {
      progress.setValue(done);
    }
  });
  timer.start(100);
  watcher.setFuture(QtConcurrent::run([&] {
    for (Entry& entry : entries) {
      if (stop) {
        return;
      }
      if (QFile file(entry.archivePath);
          !entry.archivePath.isEmpty() && file.open(QIODevice::ReadOnly)) {
        QCryptographicHash hash(QCryptographicHash::Md5);
        while (!file.atEnd() && !stop) {
          hash.addData(file.read(4 * 1024 * 1024));
        }
        entry.md5 = QString::fromLatin1(hash.result().toHex());
      }
      ++done;
    }
  }));
  loop.exec();
  return !stop;
}

QJsonArray
CollectionExportDialog::conflictRules(const std::vector<Entry>& entries) const
{
  DirectoryEntry* root = m_core.directoryStructure();

  // the entries of each origin; a mod made from several archives has several
  std::map<OriginID, std::vector<const Entry*>> byOrigin;
  for (const Entry& entry : entries) {
    const std::wstring name = entry.mod.toStdWString();
    if (root->originExists(name)) {
      byOrigin[root->getOriginByName(name).getID()].push_back(&entry);
    }
  }

  // which mod wins over which, by the files they have in common
  std::set<std::pair<OriginID, OriginID>> pairs;
  const auto files   = root->getFileRegister();
  const size_t count = files->highestCount();
  for (size_t i = 0; i < count; ++i) {
    const FileEntryPtr file = files->getFile(static_cast<FileIndex>(i));
    if (file == nullptr || file->getAlternatives().empty()) {
      continue;
    }
    std::vector<OriginID> chain;
    for (const FileAlternative& a : file->getAlternatives()) {
      if (!a.isFromArchive() && byOrigin.contains(a.originID())) {
        chain.push_back(a.originID());
      }
    }
    if (!file->getArchive().isValid() && byOrigin.contains(file->getOrigin())) {
      chain.push_back(file->getOrigin());
    }
    for (size_t winner = 1; winner < chain.size(); ++winner) {
      for (size_t loser = 0; loser < winner; ++loser) {
        if (chain[winner] != chain[loser]) {
          pairs.emplace(chain[winner], chain[loser]);
        }
      }
    }
  }

  const auto reference = [](const Entry& entry) {
    QJsonObject o;
    // Vortex looks at nothing else when the tag of a mod is the same
    o["tag"]          = entry.tag;
    o["versionMatch"] = "*";
    if (!entry.md5.isEmpty()) {
      o["fileMD5"] = entry.md5;
    }
    if (!entry.fileName.isEmpty()) {
      o["logicalFileName"] = entry.fileName;
    } else if (!entry.archive.isEmpty()) {
      o["fileExpression"] = QFileInfo(entry.archive).completeBaseName();
    }
    return o;
  };

  QJsonArray rules;
  const auto after = [&](const Entry& winner, const Entry& loser) {
    rules.append(QJsonObject{{"source", reference(winner)},
                             {"type", "after"},
                             {"reference", reference(loser)}});
  };
  for (const auto& [winner, loser] : pairs) {
    for (const Entry* w : byOrigin[winner]) {
      for (const Entry* l : byOrigin[loser]) {
        after(*w, *l);
      }
    }
  }
  return rules;
}

void CollectionExportDialog::save()
{
  if (m_name->text().trimmed().isEmpty()) {
    QMessageBox::warning(this, windowTitle(), tr("The collection needs a name."));
    m_name->setFocus();
    return;
  }

  std::vector<Entry> entries;
  for (int g = 0; g < 2; ++g) {
    const QTreeWidgetItem* group = m_mods->topLevelItem(g);
    for (int i = 0; i < group->childCount(); ++i) {
      if (group->child(i)->checkState(0) == Qt::Checked) {
        entries.push_back(m_entries[group->child(i)->data(0, EntryRole).toInt()]);
      }
    }
  }

  QString suggested = m_name->text().trimmed();
  suggested.replace(QRegularExpression("[\\\\/:*?\"<>|]"), "_");
  const QString path = QFileDialog::getSaveFileName(
      this, windowTitle(), suggested + ".zip", tr("Collection (*.zip)"));
  if (path.isEmpty()) {
    return;
  }
  if (m_md5->isChecked() && !hashArchives(entries)) {
    return;
  }

  QApplication::setOverrideCursor(Qt::WaitCursor);

  QJsonObject info;
  info["author"]              = m_author->text().trimmed();
  info["authorUrl"]           = "";
  info["name"]                = m_name->text().trimmed();
  info["description"]         = m_description->toPlainText().trimmed();
  info["installInstructions"] = "";
  info["domainName"]          = domainOf(m_core);
  info["gameVersions"]        = QJsonArray{m_core.managedGame()->gameVersion()};

  QJsonArray mods;
  for (const Entry& entry : entries) {
    QJsonObject source;
    if (entry.external) {
      source["type"]         = "browse";
      source["url"]          = entry.url;
      source["instructions"] = "";
    } else {
      source["type"]         = "nexus";
      source["modId"]        = entry.modId;
      source["fileId"]       = entry.fileId;
      source["updatePolicy"] = "exact";
    }
    if (!entry.md5.isEmpty()) {
      source["md5"] = entry.md5;
    }
    if (entry.size > 0) {
      source["fileSize"] = entry.size;
    }
    if (!entry.fileName.isEmpty()) {
      source["logicalFilename"] = entry.fileName;
    } else if (!entry.archive.isEmpty()) {
      source["fileExpression"] = QFileInfo(entry.archive).completeBaseName();
    }
    source["tag"] = entry.tag;

    QJsonObject mod;
    mod["name"]       = entry.mod;
    mod["version"]    = entry.version;
    mod["optional"]   = false;
    mod["domainName"] = entry.domain;
    mod["source"]     = source;
    mod["author"]     = entry.author;
    mod["details"]    = QJsonObject{{"category", ""}, {"type", ""}};
    mod["phase"]      = 0;
    mods.append(mod);
  }

  QJsonObject collection;
  collection["info"]     = info;
  collection["mods"]     = mods;
  const QJsonArray rules = m_rules->isChecked() ? conflictRules(entries) : QJsonArray();
  collection["modRules"] = rules;
  if (m_plugins->isChecked()) {
    // in load order
    PluginList* list = m_core.pluginList();
    std::map<int, QString> order;
    for (const QString& plugin : list->pluginNames()) {
      if (list->isEnabled(plugin)) {
        order.emplace(list->priority(plugin), plugin);
      }
    }
    QJsonArray plugins;
    for (const auto& [priority, plugin] : order) {
      plugins.append(QJsonObject{{"name", plugin}, {"enabled", true}});
    }
    collection["plugins"] = plugins;
    collection["pluginRules"] =
        QJsonObject{{"plugins", QJsonArray()}, {"groups", QJsonArray()}};
  }

  const QByteArray json = QJsonDocument(collection).toJson(QJsonDocument::Indented);
  QSaveFile file(path);
  const bool written = file.open(QIODevice::WriteOnly) &&
                       file.write(zipOf("collection.json", json)) > 0 && file.commit();
  QApplication::restoreOverrideCursor();
  if (!written) {
    reportError(tr("Cannot write %1: %2").arg(path, file.errorString()));
    return;
  }

  log::info("collection of {} files and {} conflict rules written to {}",
            entries.size(), rules.size(), path);
  QMessageBox::information(
      this, windowTitle(),
      tr("Files: %1\nConflict rules: %2\nMods without a known source, left out: %3")
          .arg(entries.size())
          .arg(rules.size())
          .arg(m_left.size()));
  accept();
}

std::optional<CollectionRevision> readCollectionFile(const QString& path,
                                                     QString& error)
{
  QByteArray json;
  if (path.endsWith(".json", Qt::CaseInsensitive)) {
    QFile file(path);
    if (file.open(QIODevice::ReadOnly)) {
      json = file.readAll();
    }
  } else {
    const auto archive = CreateArchive();
    if (!archive->isValid() ||
        !archive->open(QDir::toNativeSeparators(path).toStdWString(), nullptr)) {
      error = QObject::tr("The archive cannot be opened.");
      return {};
    }
    QTemporaryDir folder;
    bool found = false;
    for (FileData* file : archive->getFileList()) {
      if (_wcsicmp(file->getArchiveFilePath().c_str(), L"collection.json") == 0) {
        file->addOutputFilePath(L"collection.json");
        found = true;
      }
    }
    if (!found) {
      error = QObject::tr("There is no collection.json in this archive.");
      return {};
    }
    if (folder.isValid() &&
        archive->extract(QDir::toNativeSeparators(folder.path()).toStdWString(),
                         nullptr, nullptr, nullptr)) {
      QFile file(folder.filePath("collection.json"));
      if (file.open(QIODevice::ReadOnly)) {
        json = file.readAll();
      }
    }
    archive->close();
  }

  QJsonParseError parsed;
  const QJsonObject o = QJsonDocument::fromJson(json, &parsed).object();
  if (!o["info"].isObject() || !o["mods"].isArray()) {
    error = parsed.error != QJsonParseError::NoError
                ? parsed.errorString()
                : QObject::tr("This is not a collection.");
    return {};
  }

  CollectionRevision r;
  const QJsonObject info = o["info"].toObject();
  r.collection.name      = info["name"].toString();
  r.collection.author    = info["author"].toString();
  r.collection.summary   = info["description"].toString();
  r.collection.updated   = QFileInfo(path).lastModified();
  r.installationInfo     = info["installInstructions"].toString();
  const QString domain   = info["domainName"].toString();
  for (const QJsonValue& value : o["mods"].toArray()) {
    const QJsonObject mod    = value.toObject();
    const QJsonObject source = mod["source"].toObject();
    const QString type       = source["type"].toString();
    if (type == "nexus") {
      CollectionFile f;
      f.modId    = source["modId"].toInt();
      f.fileId   = source["fileId"].toInt();
      f.modName  = mod["name"].toString();
      f.fileName = source["logicalFilename"].toString();
      if (f.fileName.isEmpty()) {
        f.fileName = source["fileExpression"].toString();
      }
      f.version  = mod["version"].toString();
      f.author   = mod["author"].toString();
      f.size     = source["fileSize"].toInteger();
      f.optional = mod["optional"].toBool();
      if (f.modId > 0 && f.fileId > 0) {
        r.collection.totalSize += f.size;
        r.files.push_back(std::move(f));
      }
    } else {
      CollectionExternal e;
      e.name     = mod["name"].toString();
      e.type     = type;
      e.url      = source["url"].toString();
      e.optional = mod["optional"].toBool();
      r.externals.push_back(std::move(e));
    }
  }
  r.collection.modCount = static_cast<int>(r.files.size());
  return r;
}
