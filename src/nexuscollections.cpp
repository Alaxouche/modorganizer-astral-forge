#include "nexuscollections.h"

#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QUrl>
#include <log.h>

using namespace MOBase;

namespace
{

const char* const GraphQLUrl = "https://api.nexusmods.com/v2/graphql";

const char* const SearchQuery = R"(
query Collections($filter: CollectionsSearchFilter, $sort: [CollectionsSearchSort!],
                  $offset: Int, $count: Int) {
  collectionsV2(filter: $filter, sort: $sort, offset: $offset, count: $count) {
    totalCount
    nodes {
      slug name summary endorsements totalDownloads overallRating adultContent
      tileImage { thumbnailUrl(size: med) }
      user { name }
      category { name }
      latestPublishedRevision { revisionNumber totalSize modCount updatedAt }
    }
  }
})";

const char* const RevisionQuery = R"(
query Revision($slug: String, $revision: Int, $domain: String, $adult: Boolean) {
  collectionRevision(slug: $slug, revision: $revision, domainName: $domain,
                     viewAdultContent: $adult) {
    revisionNumber totalSize modCount updatedAt installationInfo
    externalResources { name resourceType resourceUrl optional }
    collection {
      slug name summary endorsements totalDownloads overallRating adultContent
      user { name }
      category { name }
      tileImage { thumbnailUrl(size: med) }
    }
    modFiles {
      fileId optional
      file { name version sizeInBytes uri mod { modId name author } }
    }
  }
})";

QJsonArray filterValue(const QJsonValue& value, const char* op = "EQUALS")
{
  return QJsonArray{QJsonObject{{"value", value}, {"op", op}}};
}

// BigInt fields come as strings
qint64 bigInt(const QJsonValue& value)
{
  return value.isString() ? value.toString().toLongLong()
                          : static_cast<qint64>(value.toDouble());
}

CollectionSummary readSummary(const QJsonObject& node)
{
  CollectionSummary s;
  s.slug         = node["slug"].toString();
  s.name         = node["name"].toString();
  s.summary      = node["summary"].toString();
  s.author       = node["user"].toObject()["name"].toString();
  s.category     = node["category"].toObject()["name"].toString();
  s.imageUrl     = node["tileImage"].toObject()["thumbnailUrl"].toString();
  s.endorsements = node["endorsements"].toInt();
  s.downloads    = node["totalDownloads"].toInt();
  s.rating       = node["overallRating"].toString().toDouble();
  s.adult        = node["adultContent"].toBool();

  const QJsonObject revision = node["latestPublishedRevision"].toObject();
  s.revision                 = revision["revisionNumber"].toInt();
  s.modCount                 = revision["modCount"].toInt();
  s.totalSize                = bigInt(revision["totalSize"]);
  s.updated = QDateTime::fromString(revision["updatedAt"].toString(), Qt::ISODate);
  return s;
}

}  // namespace

NexusCollections::NexusCollections(QObject* parent) : QObject(parent) {}

QString NexusCollections::collectionPageUrl(const QString& domain, const QString& slug)
{
  return QString("https://www.nexusmods.com/games/%1/collections/%2").arg(domain, slug);
}

QString NexusCollections::filePageUrl(const QString& domain, int modId, int fileId)
{
  // the page Vortex opens for an account that cannot get download links: its "mod
  // manager download" button sends the nxm link back
  return QString("https://www.nexusmods.com/%1/mods/%2?tab=files&file_id=%3&nmm=1")
      .arg(domain)
      .arg(modId)
      .arg(fileId);
}

QNetworkReply* NexusCollections::post(const QString& query, const QJsonObject& variables)
{
  QNetworkRequest request{QUrl(GraphQLUrl)};
  request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
  request.setHeader(QNetworkRequest::UserAgentHeader, "ModOrganizer2/2.5.2");
  const QJsonObject body{{"query", query}, {"variables", variables}};
  return m_Network.post(request, QJsonDocument(body).toJson(QJsonDocument::Compact));
}

QString NexusCollections::replyError(QNetworkReply* reply, const QJsonObject& document)
{
  const QJsonArray errors = document["errors"].toArray();
  if (!errors.isEmpty()) {
    return errors.first().toObject()["message"].toString();
  }
  if (reply->error() != QNetworkReply::NoError) {
    return reply->errorString();
  }
  return {};
}

void NexusCollections::search(const QString& domain, const QString& text, Sort sort,
                              bool adult, int offset, int count)
{
  QJsonObject filter{{"gameDomain", filterValue(domain)},
                     {"hasPublishedRevision", filterValue(true)}};
  if (!adult) {
    filter["adultContent"] = filterValue(false);
  }
  if (!text.trimmed().isEmpty()) {
    filter["generalSearch"] = filterValue(text.trimmed(), "WILDCARD");
  }

  const char* sortKey = "endorsements";
  switch (sort) {
  case Sort::Downloads:
    sortKey = "downloads";
    break;
  case Sort::Updated:
    sortKey = "updatedAt";
    break;
  case Sort::Rating:
    sortKey = "rating";
    break;
  case Sort::Created:
    sortKey = "createdAt";
    break;
  case Sort::Endorsements:
    break;
  }
  const QJsonArray sorts{QJsonObject{{sortKey, QJsonObject{{"direction", "DESC"}}}}};

  const int serial = ++m_SearchSerial;
  QNetworkReply* reply =
      post(SearchQuery, QJsonObject{{"filter", filter},
                                    {"sort", sorts},
                                    {"offset", offset},
                                    {"count", count}});

  connect(reply, &QNetworkReply::finished, this, [this, reply, serial, offset] {
    reply->deleteLater();
    if (serial != m_SearchSerial) {
      return;  // a newer search replaced it
    }
    const QJsonObject document = QJsonDocument::fromJson(reply->readAll()).object();
    const QJsonObject result =
        document["data"].toObject()["collectionsV2"].toObject();
    if (result.isEmpty()) {
      const QString error = replyError(reply, document);
      log::warn("collections: search failed: {}", error);
      emit searchFailed(error);
      return;
    }

    std::vector<CollectionSummary> list;
    for (const QJsonValue& node : result["nodes"].toArray()) {
      list.push_back(readSummary(node.toObject()));
    }
    emit searchDone(offset, result["totalCount"].toInt(), list);
  });
}

void NexusCollections::fetchRevision(const QString& domain, const QString& slug,
                                     int revision, bool adult)
{
  QJsonObject variables{{"slug", slug}, {"domain", domain}, {"adult", adult}};
  if (revision > 0) {
    variables["revision"] = revision;
  }

  const int serial      = ++m_RevisionSerial;
  QNetworkReply* reply  = post(RevisionQuery, variables);

  connect(reply, &QNetworkReply::finished, this, [this, reply, serial] {
    reply->deleteLater();
    if (serial != m_RevisionSerial) {
      return;
    }
    const QJsonObject document = QJsonDocument::fromJson(reply->readAll()).object();
    const QJsonObject node =
        document["data"].toObject()["collectionRevision"].toObject();
    if (node.isEmpty()) {
      const QString error = replyError(reply, document);
      log::warn("collections: revision failed: {}", error);
      emit revisionFailed(error.isEmpty() ? tr("Nexus did not find this revision.")
                                          : error);
      return;
    }

    CollectionRevision result;
    result.collection           = readSummary(node["collection"].toObject());
    result.collection.revision  = node["revisionNumber"].toInt();
    result.collection.totalSize = bigInt(node["totalSize"]);
    result.collection.modCount  = node["modCount"].toInt();
    result.collection.updated =
        QDateTime::fromString(node["updatedAt"].toString(), Qt::ISODate);
    result.installationInfo = node["installationInfo"].toString();

    for (const QJsonValue& value : node["modFiles"].toArray()) {
      const QJsonObject entry = value.toObject();
      const QJsonObject file  = entry["file"].toObject();
      const QJsonObject mod   = file["mod"].toObject();

      CollectionFile f;
      f.fileId   = entry["fileId"].toInt();
      f.optional = entry["optional"].toBool();
      f.modId    = mod["modId"].toInt();
      f.modName  = mod["name"].toString();
      f.author   = mod["author"].toString();
      f.fileName = file["name"].toString();
      f.version  = file["version"].toString();
      f.uri      = file["uri"].toString();
      f.size     = bigInt(file["sizeInBytes"]);
      if (f.modId > 0 && f.fileId > 0) {
        result.files.push_back(std::move(f));
      }
    }

    for (const QJsonValue& value : node["externalResources"].toArray()) {
      const QJsonObject entry = value.toObject();
      result.externals.push_back(CollectionExternal{
          entry["name"].toString(), entry["resourceType"].toString(),
          entry["resourceUrl"].toString(), entry["optional"].toBool()});
    }

    emit revisionDone(result);
  });
}

QPixmap NexusCollections::image(const QString& url)
{
  if (url.isEmpty()) {
    return {};
  }
  const auto found = m_Images.constFind(url);
  if (found != m_Images.constEnd()) {
    return *found;
  }
  if (m_ImagesPending.contains(url)) {
    return {};
  }
  m_ImagesPending.insert(url);

  QNetworkRequest request{QUrl(url)};
  request.setHeader(QNetworkRequest::UserAgentHeader, "ModOrganizer2/2.5.2");
  QNetworkReply* reply = m_Network.get(request);
  connect(reply, &QNetworkReply::finished, this, [this, reply, url] {
    reply->deleteLater();
    m_ImagesPending.remove(url);
    QImage picture;
    if (reply->error() == QNetworkReply::NoError &&
        picture.loadFromData(reply->readAll())) {
      m_Images.insert(url, QPixmap::fromImage(picture));
    } else {
      // kept empty: not asked again in this session
      m_Images.insert(url, QPixmap());
    }
    emit imageReady(url);
  });
  return {};
}
