#ifndef GITHUBRELEASES_H
#define GITHUBRELEASES_H

#include <QByteArray>
#include <QDateTime>
#include <QElapsedTimer>
#include <QHash>
#include <QNetworkAccessManager>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>

#include <functional>
#include <memory>
#include <optional>
#include <vector>

class QNetworkReply;

// What a GitHub address points to. A browser saves the address a release file really
// came from, which only has the number of the repository: repoId is then set instead of
// owner and name.
struct GitHubLink
{
  enum Kind
  {
    Repository,  // the repository or one of its pages
    Release,     // the page of a release (tag)
    Asset,       // a file of a release (tag and file, no tag for "latest")
    SourceTag,   // the source code of a tag, made by GitHub (tag)
    SourceOther  // the source code of a branch or a commit: changes or has no name
  };

  Kind kind = Repository;
  QString owner;
  QString name;
  qint64 repoId = 0;
  QString tag;
  QString file;

  static std::optional<GitHubLink> parse(const QString& url);

  // "owner/name", or "#number"; what GitHubReleases::get() takes
  QString key() const;

  // the page to show in a browser: the release when there is a tag; empty without a
  // name
  QString pageUrl() const;
};

struct GitHubAsset
{
  QString name;
  qint64 size = 0;
  // the SHA-256 GitHub computed, empty for files uploaded before it did
  QByteArray sha256;
  QString url;
  QString tag;
  bool prerelease = false;
  QDateTime published;
};

struct GitHubRelease
{
  QString tag;
  bool prerelease = false;
  QDateTime published;
};

struct GitHubRepo
{
  // "owner/name" as GitHub gives it now, a renamed repository answers to its old name
  QString fullName;
  // the files of the releases, the newest release first
  std::vector<GitHubAsset> assets;
  // the releases, also those without files
  std::vector<GitHubRelease> releases;
  // why there is nothing, empty when the request worked
  QString error;
  // the error is the number of requests per hour, worth asking again later
  bool limited = false;
};

// Reads the releases of GitHub repositories from its public API. Answers are kept for
// the session, so each repository costs one request; there are 60 an hour without a
// token, 5000 with one. The token comes from GITHUB_TOKEN (or GH_TOKEN) and is only
// sent to api.github.com.
class GitHubReleases : public QObject
{
  Q_OBJECT

public:
  using Repo         = std::shared_ptr<const GitHubRepo>;
  using RepoCallback = std::function<void(Repo)>;
  // the names of the repositories found; the error is empty when the request worked
  using SearchCallback = std::function<void(QStringList, QString)>;

  explicit GitHubReleases(QObject* parent = nullptr);

  // the callback is dropped if the context is destroyed first; it is always called
  // later, never from within get()
  void get(const QString& key, QObject* context, RepoCallback done);
  void search(const QString& text, QObject* context, SearchCallback done);

  // forgets the answers, to see new releases; with a number of seconds, only those
  // older than that
  void clear(int olderThan = 0);

  // requests left this hour, -1 before the first answer
  int left() const { return m_left; }
  int limit() const { return m_limit; }
  QDateTime resetTime() const { return m_reset; }
  bool hasToken() const { return !m_token.isEmpty(); }

  static Repo parseReleases(const QByteArray& json, const QString& key);

signals:
  void limitChanged();

private:
  struct Waiting
  {
    QPointer<QObject> context;
    RepoCallback done;
  };

  QNetworkAccessManager m_network;
  QByteArray m_token;
  struct Known
  {
    Repo repo;
    QDateTime read;
  };
  QHash<QString, Known> m_repos;
  QHash<QString, std::vector<Waiting>> m_waiting;
  int m_left  = -1;
  int m_limit = 0;
  QDateTime m_reset;

  QNetworkReply* request(const QUrl& url);
  void requestPage(const QString& key, const QUrl& url, int page,
                   std::shared_ptr<GitHubRepo> sofar);
  void finish(const QString& key, Repo repo);
  void readLimit(QNetworkReply* reply);
  QString limitError() const;
  bool limitReached() const;
  // the error of a finished request, empty when it worked
  QString errorOf(QNetworkReply* reply, bool& limited) const;
};

#endif  // GITHUBRELEASES_H
