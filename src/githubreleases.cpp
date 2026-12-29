#include "githubreleases.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <log.h>

using namespace MOBase;

namespace
{

constexpr int ReleasesPerPage = 100;
// 500 releases: only repositories with a build for every commit have more
constexpr int MaxPages = 5;

// first part of the paths of github.com that are not the name of an owner
bool isGitHubOwnPage(const QString& first)
{
  static const QStringList pages = {
      "about",         "apps",     "collections", "customer-stories",
      "enterprise",    "explore",  "events",      "features",
      "login",         "logout",   "marketplace", "new",
      "notifications", "orgs",     "pricing",     "search",
      "security",      "settings", "signup",      "site",
      "sponsors",      "stars",    "topics",      "trending",
      "users"};
  return pages.contains(first.toLower());
}

QString joined(const QStringList& parts, int from, int to)
{
  return parts.mid(from, to - from).join('/');
}

// the tag out of "refs/tags/v1.zip" or "v1.zip"
QString withoutArchiveSuffix(QString s)
{
  for (const char* suffix : {".zip", ".tar.gz"}) {
    if (s.endsWith(QLatin1String(suffix), Qt::CaseInsensitive)) {
      s.chop(static_cast<int>(qstrlen(suffix)));
      break;
    }
  }
  return s;
}

}  // namespace

std::optional<GitHubLink> GitHubLink::parse(const QString& text)
{
  QString address = text.trimmed();
  if (address.isEmpty()) {
    return {};
  }
  if (!address.contains("://")) {
    address.prepend("https://");
  }
  const QUrl url(address);
  if (url.scheme() != "https" && url.scheme() != "http") {
    return {};
  }
  const QString host = url.host().toLower();

  // decoded one by one, a tag can have an encoded '/'
  QStringList parts;
  for (const QString& p : url.path(QUrl::FullyEncoded).split('/', Qt::SkipEmptyParts)) {
    parts.append(QUrl::fromPercentEncoding(p.toUtf8()));
  }

  GitHubLink link;

  if (host == "release-assets.githubusercontent.com" ||
      host == "objects.githubusercontent.com") {
    // where a release file is really downloaded from: .../<repository>/<file guid>
    if (parts.size() < 2 || !parts[0].startsWith("github-production-release-asset")) {
      return {};
    }
    link.kind   = Asset;
    link.repoId = parts[1].toLongLong();
    if (link.repoId <= 0) {
      return {};
    }
    const QUrlQuery query(url);
    for (const char* name : {"rscd", "response-content-disposition"}) {
      // '+' stands for a space here, a real one is encoded
      QString value = query.queryItemValue(name, QUrl::FullyEncoded).replace('+', ' ');
      value         = QUrl::fromPercentEncoding(value.toUtf8());
      static const QRegularExpression fileName("filename=\"?([^\";]+)\"?");
      const auto match = fileName.match(value);
      if (match.hasMatch()) {
        link.file = match.captured(1).trimmed();
        break;
      }
    }
    return link;
  }

  const bool codeload = host == "codeload.github.com";
  if (!codeload && host != "github.com" && host != "www.github.com") {
    return {};
  }
  if (parts.size() < 2 || isGitHubOwnPage(parts[0])) {
    return {};
  }

  link.owner = parts[0];
  link.name  = parts[1];
  if (link.name.endsWith(".git", Qt::CaseInsensitive)) {
    link.name.chop(4);
  }

  const int count = static_cast<int>(parts.size());
  if (codeload) {
    // /owner/name/zip/refs/tags/v1
    link.kind = SourceOther;
    if (count > 5 && parts[3] == "refs" && parts[4] == "tags") {
      link.kind = SourceTag;
      link.tag  = joined(parts, 5, count);
    }
    return link;
  }

  if (count > 3 && parts[2] == "releases" && parts[3] == "download" && count > 5) {
    link.kind = Asset;
    link.tag  = joined(parts, 4, count - 1);
    link.file = parts.last();
  } else if (count == 6 && parts[2] == "releases" && parts[3] == "latest" &&
             parts[4] == "download") {
    link.kind = Asset;
    link.file = parts.last();
  } else if (count > 4 && parts[2] == "releases" && parts[3] == "tag") {
    link.kind = Release;
    link.tag  = joined(parts, 4, count);
  } else if (count > 5 && parts[2] == "archive" && parts[3] == "refs" &&
             parts[4] == "tags") {
    link.kind = SourceTag;
    link.tag  = withoutArchiveSuffix(joined(parts, 5, count));
  } else if (count > 3 && (parts[2] == "archive" || parts[2] == "zipball" ||
                           parts[2] == "tarball")) {
    link.kind = SourceOther;
  }
  return link;
}

QString GitHubLink::key() const
{
  return repoId > 0 && name.isEmpty() ? QString("#%1").arg(repoId) : owner + "/" + name;
}

QString GitHubLink::pageUrl() const
{
  if (owner.isEmpty() || name.isEmpty()) {
    return {};
  }
  QString page = "https://github.com/" + owner + "/" + name;
  if (!tag.isEmpty()) {
    page += "/releases/tag/" + QString::fromUtf8(QUrl::toPercentEncoding(tag));
  }
  return page;
}

GitHubReleases::GitHubReleases(QObject* parent) : QObject(parent)
{
  m_token = qgetenv("GITHUB_TOKEN").trimmed();
  if (m_token.isEmpty()) {
    m_token = qgetenv("GH_TOKEN").trimmed();
  }
}

QNetworkReply* GitHubReleases::request(const QUrl& url)
{
  QNetworkRequest r{url};
  r.setHeader(QNetworkRequest::UserAgentHeader, "ModOrganizer2");
  r.setRawHeader("Accept", "application/vnd.github+json");
  r.setRawHeader("X-GitHub-Api-Version", "2022-11-28");
  // a renamed repository redirects within the api; the token never goes elsewhere
  r.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                 QNetworkRequest::SameOriginRedirectPolicy);
  if (!m_token.isEmpty() && url.host() == "api.github.com") {
    r.setRawHeader("Authorization", "Bearer " + m_token);
  }
  r.setTransferTimeout(30000);
  return m_network.get(r);
}

void GitHubReleases::readLimit(QNetworkReply* reply)
{
  // searches are counted apart
  if (reply->rawHeader("X-RateLimit-Resource") != "core" ||
      !reply->hasRawHeader("X-RateLimit-Remaining")) {
    return;
  }
  m_left  = reply->rawHeader("X-RateLimit-Remaining").toInt();
  m_limit = reply->rawHeader("X-RateLimit-Limit").toInt();
  m_reset =
      QDateTime::fromSecsSinceEpoch(reply->rawHeader("X-RateLimit-Reset").toLongLong());
  emit limitChanged();
}

bool GitHubReleases::limitReached() const
{
  return m_left == 0 && m_reset.isValid() && QDateTime::currentDateTime() < m_reset;
}

QString GitHubReleases::limitError() const
{
  return m_reset.isValid()
             ? tr("GitHub's limit of requests is reached until %1")
                   .arg(QLocale::system().toString(m_reset.toLocalTime().time(),
                                                   QLocale::ShortFormat))
             : tr("GitHub's limit of requests is reached");
}

QString GitHubReleases::errorOf(QNetworkReply* reply, bool& limited) const
{
  limited = false;
  if (reply->error() == QNetworkReply::NoError) {
    return {};
  }
  const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
  if (status == 429 ||
      (status == 403 && (reply->rawHeader("X-RateLimit-Remaining") == "0" ||
                         reply->hasRawHeader("Retry-After")))) {
    limited = true;
    return reply->rawHeader("X-RateLimit-Resource") == "core"
               ? limitError()
               : tr("Too many GitHub requests, wait a minute");
  }
  if (status == 401) {
    return tr("GitHub refused the token of GITHUB_TOKEN");
  }
  if (status == 404 || status == 451) {
    return tr("No such repository on GitHub, or a private one");
  }
  return reply->errorString();
}

GitHubReleases::Repo GitHubReleases::parseReleases(const QByteArray& json,
                                                   const QString& key)
{
  auto repo = std::make_shared<GitHubRepo>();
  if (!key.startsWith('#')) {
    repo->fullName = key;
  }
  for (const QJsonValue& value : QJsonDocument::fromJson(json).array()) {
    const QJsonObject release = value.toObject();
    if (release["draft"].toBool()) {
      continue;
    }
    if (const auto page = GitHubLink::parse(release["html_url"].toString())) {
      repo->fullName = page->owner + "/" + page->name;
    }
    repo->releases.push_back(
        {release["tag_name"].toString(), release["prerelease"].toBool(),
         QDateTime::fromString(release["published_at"].toString(), Qt::ISODate)});
    for (const QJsonValue& v : release["assets"].toArray()) {
      const QJsonObject o = v.toObject();
      GitHubAsset a;
      a.name = o["name"].toString();
      a.size = static_cast<qint64>(o["size"].toDouble());
      a.url  = o["browser_download_url"].toString();

      const QString digest = o["digest"].toString();
      if (digest.startsWith("sha256:")) {
        a.sha256 = QByteArray::fromHex(digest.mid(7).toLatin1());
        if (a.sha256.size() != 32) {
          a.sha256.clear();
        }
      }
      a.tag        = release["tag_name"].toString();
      a.prerelease = release["prerelease"].toBool();
      a.published =
          QDateTime::fromString(release["published_at"].toString(), Qt::ISODate);
      repo->assets.push_back(std::move(a));
    }
  }
  return repo;
}

void GitHubReleases::get(const QString& key, QObject* context, RepoCallback done)
{
  const QString lower = key.toLower();
  auto& waiting       = m_waiting[lower];
  waiting.push_back({context, std::move(done)});
  if (waiting.size() > 1) {
    return;
  }

  if (const auto known = m_repos.constFind(lower); known != m_repos.constEnd()) {
    QTimer::singleShot(0, this, [this, key, repo = known->repo] {
      finish(key, repo);
    });
    return;
  }

  if (limitReached()) {
    auto repo     = std::make_shared<GitHubRepo>();
    repo->error   = limitError();
    repo->limited = true;
    QTimer::singleShot(0, this, [this, key, repo] {
      finish(key, repo);
    });
    return;
  }

  QUrl url("https://api.github.com");
  if (key.startsWith('#')) {
    url.setPath("/repositories/" + key.mid(1) + "/releases");
  } else {
    url.setPath("/repos/" + key + "/releases");
  }
  url.setQuery(QString("per_page=%1").arg(ReleasesPerPage));
  requestPage(key, url, 1, nullptr);
}

void GitHubReleases::requestPage(const QString& key, const QUrl& url, int page,
                                 std::shared_ptr<GitHubRepo> sofar)
{
  QNetworkReply* reply = request(url);
  connect(reply, &QNetworkReply::finished, this, [=, this] {
    reply->deleteLater();
    readLimit(reply);

    bool limited        = false;
    const QString error = errorOf(reply, limited);
    if (!error.isEmpty()) {
      log::warn("github: releases of {}: {}", key, error);
      // the pages before are still good to look in
      auto repo     = sofar ? sofar : std::make_shared<GitHubRepo>();
      repo->error   = sofar ? QString() : error;
      repo->limited = limited;
      finish(key, repo);
      return;
    }

    const Repo read = parseReleases(reply->readAll(), key);
    auto repo       = sofar;
    if (!repo) {
      repo = std::make_shared<GitHubRepo>(*read);
    } else {
      repo->assets.insert(repo->assets.end(), read->assets.begin(), read->assets.end());
      repo->releases.insert(repo->releases.end(), read->releases.begin(),
                            read->releases.end());
    }

    // <https://api.github.com/...&page=2>; rel="next", ...
    static const QRegularExpression next("<([^>]+)>;\\s*rel=\"next\"");
    const auto match = next.match(QString::fromLatin1(reply->rawHeader("Link")));
    const QUrl nextUrl(match.captured(1));
    if (match.hasMatch() && page < MaxPages && nextUrl.scheme() == "https" &&
        nextUrl.host() == "api.github.com" && !limitReached()) {
      requestPage(key, nextUrl, page + 1, repo);
      return;
    }

    log::debug("github: {} release files in {}, {} requests left", repo->assets.size(),
               key, m_left);
    const Known known{repo, QDateTime::currentDateTimeUtc()};
    m_repos[key.toLower()] = known;
    if (!repo->fullName.isEmpty()) {
      m_repos[repo->fullName.toLower()] = known;
    }
    finish(key, repo);
  });
}

void GitHubReleases::finish(const QString& key, Repo repo)
{
  // a callback can ask for the same repository again
  const auto waiting = m_waiting.take(key.toLower());
  for (const Waiting& w : waiting) {
    if (w.context != nullptr) {
      w.done(repo);
    }
  }
}

void GitHubReleases::search(const QString& text, QObject* context, SearchCallback done)
{
  QUrl url("https://api.github.com/search/repositories");
  QUrlQuery query;
  query.addQueryItem("q",
                     QString::fromUtf8(QUrl::toPercentEncoding(text + " in:name")));
  query.addQueryItem("per_page", "5");
  url.setQuery(query);

  QNetworkReply* reply = request(url);
  connect(reply, &QNetworkReply::finished, this,
          [=, this, guard = QPointer<QObject>(context), done = std::move(done)] {
            reply->deleteLater();
            if (guard == nullptr) {
              return;
            }
            bool limited        = false;
            const QString error = errorOf(reply, limited);
            QStringList names;
            if (error.isEmpty()) {
              const QJsonArray items =
                  QJsonDocument::fromJson(reply->readAll()).object()["items"].toArray();
              for (const QJsonValue& v : items) {
                names.append(v.toObject()["full_name"].toString());
              }
            } else {
              log::warn("github: search of '{}': {}", text, error);
            }
            done(names, error);
          });
}

void GitHubReleases::clear(int olderThan)
{
  const QDateTime oldest = QDateTime::currentDateTimeUtc().addSecs(-olderThan);
  m_repos.removeIf([&](const auto& it) {
    return it->read <= oldest;
  });
}
