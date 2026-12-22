#ifndef MODORGANIZER_NEXUSCOLLECTIONS_INCLUDED
#define MODORGANIZER_NEXUSCOLLECTIONS_INCLUDED

#include <QDateTime>
#include <QHash>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QObject>
#include <QPixmap>
#include <QSet>
#include <QString>
#include <vector>

class QNetworkReply;

// a collection as the search lists it
struct CollectionSummary
{
  QString slug;
  QString name;
  QString summary;
  QString author;
  QString category;
  QString imageUrl;
  int endorsements = 0;
  int downloads    = 0;
  int modCount     = 0;
  int revision     = 0;
  qint64 totalSize = 0;
  double rating    = 0;
  bool adult       = false;
  QDateTime updated;
};

// one Nexus file of a collection revision
struct CollectionFile
{
  int modId  = 0;
  int fileId = 0;
  QString modName;
  QString fileName;
  QString version;
  QString author;
  QString uri;
  qint64 size   = 0;
  bool optional = false;
};

// a file a collection takes from outside Nexus
struct CollectionExternal
{
  QString name;
  QString type;  // "direct" or "browse"
  QString url;
  bool optional = false;
};

struct CollectionRevision
{
  CollectionSummary collection;
  QString installationInfo;
  std::vector<CollectionFile> files;
  std::vector<CollectionExternal> externals;
};

// Reads the collections of Nexus through its public GraphQL API, which needs no API
// key: the search of one game, the files of a revision, and the pictures they show.
class NexusCollections : public QObject
{
  Q_OBJECT

public:
  enum class Sort
  {
    Endorsements,
    Downloads,
    Updated,
    Rating,
    Created
  };

  explicit NexusCollections(QObject* parent = nullptr);

  // the collections of one game (Nexus domain name); a new search makes the answers of
  // the previous ones ignored
  void search(const QString& domain, const QString& text, Sort sort, bool adult,
              int offset, int count);

  // the files of a revision; revision 0 is the latest published one
  void fetchRevision(const QString& domain, const QString& slug, int revision,
                     bool adult);

  // the answer to the last fetchRevision() is ignored
  void forgetRevision() { ++m_RevisionSerial; }

  // the picture of an url, from memory when it was loaded already
  QPixmap image(const QString& url);

  static QString collectionPageUrl(const QString& domain, const QString& slug);
  static QString filePageUrl(const QString& domain, int modId, int fileId);

signals:
  void searchDone(int offset, int total, const std::vector<CollectionSummary>& results);
  void searchFailed(const QString& error);
  void revisionDone(const CollectionRevision& revision);
  void revisionFailed(const QString& error);
  void imageReady(const QString& url);

private:
  QNetworkAccessManager m_Network;
  int m_SearchSerial   = 0;
  int m_RevisionSerial = 0;
  QHash<QString, QPixmap> m_Images;
  QSet<QString> m_ImagesPending;

  QNetworkReply* post(const QString& query, const QJsonObject& variables);
  static QString replyError(QNetworkReply* reply, const QJsonObject& document);
};

#endif  // MODORGANIZER_NEXUSCOLLECTIONS_INCLUDED
