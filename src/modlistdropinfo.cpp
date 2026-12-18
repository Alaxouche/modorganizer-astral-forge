#include "modlistdropinfo.h"

#include "organizercore.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <windows.h>

void ModListDropInfo::addItems(QMimeData* mimeData, bool mods,
                               const std::vector<Item>& items)
{
  QJsonArray array;
  for (const Item& item : items) {
    array.append(QJsonObject{
        {"path", item.path}, {"name", item.name}, {"enabled", item.enabled}});
  }
  const QJsonObject object{{"pid", static_cast<qint64>(GetCurrentProcessId())},
                           {"kind", mods ? "mods" : "downloads"},
                           {"items", array}};
  mimeData->setData(ItemsMime, QJsonDocument(object).toJson(QJsonDocument::Compact));
}

bool ModListDropInfo::foreignItems(const QMimeData* mimeData, bool& mods,
                                   std::vector<Item>& items)
{
  if (!mimeData->hasFormat(ItemsMime)) {
    return false;
  }
  const QJsonObject object =
      QJsonDocument::fromJson(mimeData->data(ItemsMime)).object();
  if (object.value("pid").toInteger() == static_cast<qint64>(GetCurrentProcessId())) {
    return false;
  }
  mods = object.value("kind").toString() == "mods";
  items.clear();
  for (const QJsonValue& value : object.value("items").toArray()) {
    const QJsonObject o = value.toObject();
    Item item{o.value("path").toString(), o.value("name").toString(),
              o.value("enabled").toBool()};
    if (!item.path.isEmpty() && !item.name.isEmpty()) {
      items.push_back(std::move(item));
    }
  }
  return !items.empty();
}

ModListDropInfo::ModListDropInfo(const QMimeData* mimeData, OrganizerCore& core)
    : m_rows{}, m_download{-1}, m_localUrls{}, m_url{}
{
  // this only check if the drop is valid, not if the content of the drop
  // matches the target, a drop is valid if either
  // 1. it contains items from another model (drag&drop in modlist or from download
  // list)
  // 2. it contains URLs from MO2 (overwrite or from another mod)
  // 3. it contains a single URL to an external folder
  // 4. it contains a single URL to a valid archive for MO2
  try {
    // from another Mod Organizer window: its rows mean nothing in this list
    if (mimeData->hasFormat(ItemsMime) &&
        QJsonDocument::fromJson(mimeData->data(ItemsMime))
                .object()
                .value("pid")
                .toInteger() != static_cast<qint64>(GetCurrentProcessId())) {
      bool mods = false;
      std::vector<Item> items;
      m_foreign = foreignItems(mimeData, mods, items);
      return;
    }

    if (mimeData->hasUrls()) {
      for (auto& url : mimeData->urls()) {
        auto p = relativeUrl(url);
        if (p) {
          m_localUrls.push_back(*p);
        }
      }

      // external drop
      if (m_localUrls.empty() && mimeData->urls().size() == 1) {
        auto url = mimeData->urls()[0];
        if (url.isLocalFile() && !relativeUrl(url)) {
          QFileInfo info(url.toLocalFile());
          if (info.isDir()) {
            m_url = url;
          } else if (core.installationManager()->getSupportedExtensions().contains(
                         info.suffix(), Qt::CaseInsensitive)) {
            m_url = url;
          }
        }
      }

    } else if (mimeData->hasText()) {
      QByteArray encoded = mimeData->data("application/x-qabstractitemmodeldatalist");
      QDataStream stream(&encoded, QIODevice::ReadOnly);

      while (!stream.atEnd()) {
        int sourceRow, col;
        QMap<int, QVariant> roleDataMap;
        stream >> sourceRow >> col >> roleDataMap;
        if (col == 0) {
          m_rows.push_back(sourceRow);
        }
      }

      if (mimeData->text() != ModListDropInfo::ModText) {
        if (mimeData->text() == ModListDropInfo::DownloadText && m_rows.size() == 1) {
          m_download = m_rows[0];
        }
        m_rows = {};
      }
    }
  } catch (std::exception const&) {
    m_rows     = {};
    m_download = -1;
    m_localUrls.clear();
    m_url = {};
  }
}

std::optional<ModListDropInfo::RelativeUrl>
ModListDropInfo::relativeUrl(const QUrl& url) const
{
  if (!url.isLocalFile()) {
    return {};
  }

  QDir allModsDir(Settings::instance().paths().mods());
  QDir overwriteDir(Settings::instance().paths().overwrite());

  QFileInfo sourceInfo(url.toLocalFile());
  QString sourceFile = sourceInfo.canonicalFilePath();

  QString relativePath;
  QString originName;

  if (sourceFile.startsWith(allModsDir.canonicalPath())) {
    QDir relativeDir(allModsDir.relativeFilePath(sourceFile));
    QStringList splitPath = relativeDir.path().split("/");
    originName            = splitPath[0];
    splitPath.pop_front();
    return {{url, splitPath.join("/"), originName}};
  } else if (sourceFile.startsWith(overwriteDir.canonicalPath())) {
    return {{url, overwriteDir.relativeFilePath(sourceFile),
             ModInfo::getOverwrite()->name()}};
  }

  return {};
}

bool ModListDropInfo::isValid() const
{
  return isLocalFileDrop() || isModDrop() || isDownloadDrop() || m_url.isLocalFile() ||
         m_foreign;
}

bool ModListDropInfo::isLocalFileDrop() const
{
  return !m_localUrls.empty();
}

bool ModListDropInfo::isModDrop() const
{
  return !m_rows.empty();
}

bool ModListDropInfo::isDownloadDrop() const
{
  return m_download != -1;
}

bool ModListDropInfo::isExternalArchiveDrop() const
{
  return m_url.isLocalFile() && QFileInfo(m_url.toLocalFile()).isFile();
}

bool ModListDropInfo::isExternalFolderDrop() const
{
  return m_url.isLocalFile() && QFileInfo(m_url.toLocalFile()).isDir();
}
