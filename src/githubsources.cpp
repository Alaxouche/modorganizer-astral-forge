#include "githubsources.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSettings>
#include <log.h>
#include <versioninfo.h>

#include <algorithm>

using namespace MOBase;

namespace githubsources
{

namespace
{

  QString tr(const char* text)
  {
    return QCoreApplication::translate("GitHubSources", text);
  }

  // the addresses in the stream Windows keeps with a downloaded file; not read as an
  // ini file, the addresses have characters QSettings gives a meaning to
  QStringList browserAddresses(const QString& path)
  {
    QFile f(path + ":Zone.Identifier");
    if (!f.open(QIODevice::ReadOnly)) {
      return {};
    }
    QString host, referrer;
    for (const QByteArray& line : f.read(64 * 1024).split('\n')) {
      const QByteArray l = line.trimmed();
      if (l.startsWith("HostUrl=")) {
        host = QString::fromUtf8(l.mid(8));
      } else if (l.startsWith("ReferrerUrl=")) {
        referrer = QString::fromUtf8(l.mid(12));
      }
    }
    return {host, referrer};
  }

  bool namesFile(const GitHubLink& link)
  {
    return link.kind == GitHubLink::Asset || link.kind == GitHubLink::SourceTag;
  }

  // GitHub replaces the characters it does not want by dots, browsers and Mod Organizer
  // add a number to a name already taken
  QString comparable(const QString& fileName)
  {
    static const QRegularExpression copy(" ?\\(\\d+\\)(?=\\.[^.]+$)");
    static const QRegularExpression other("[^a-z0-9]+");
    return fileName.toLower().remove(copy).replace(other, ".");
  }

  bool sameName(const QString& download, const QString& asset)
  {
    static const QRegularExpression number("^\\d+_");
    const QString wanted = comparable(asset);
    return comparable(download) == wanted ||
           comparable(QString(download).remove(number)) == wanted;
  }

}  // namespace

std::optional<GitHubLink> linkOfFile(const QString& path)
{
  std::optional<GitHubLink> best;
  const auto consider = [&](const QString& address) {
    auto link = GitHubLink::parse(address);
    if (!link) {
      return;
    }
    if (!best) {
      best = link;
    } else if (best->name.isEmpty() && !link->name.isEmpty()) {
      // the name of a repository known by its number, from the page it was got from
      best->owner = link->owner;
      best->name  = link->name;
      if (best->tag.isEmpty()) {
        best->tag = link->tag;
      }
    }
  };

  if (QFile::exists(path + ".meta")) {
    const QSettings meta(path + ".meta", QSettings::IniFormat);
    for (const char* key : {"directURL", "url", "manualURL"}) {
      for (const QString& address :
           meta.value(key).toString().split(';', Qt::SkipEmptyParts)) {
        consider(address);
      }
    }
  }
  if (!best || !namesFile(*best)) {
    for (const QString& address : browserAddresses(path)) {
      consider(address);
    }
  }
  return best;
}

std::vector<Download> scan(const QString& folder, const QStringList& extensions)
{
  std::vector<Download> downloads;
  for (const QFileInfo& info : QDir(folder).entryInfoList(QDir::Files, QDir::Name)) {
    if (!extensions.contains(info.suffix(), Qt::CaseInsensitive)) {
      continue;
    }
    Download d;
    d.path = info.absoluteFilePath();
    d.name = info.fileName();
    d.size = info.size();

    const QString metaPath = d.path + ".meta";
    d.hasMeta              = QFile::exists(metaPath);
    if (d.hasMeta) {
      const QSettings meta(metaPath, QSettings::IniFormat);
      const QString direct = meta.value("directURL").toString();
      const QString manual = meta.value("manualURL").toString();
      if (!meta.value("gameName").toString().isEmpty() &&
          meta.value("modID").toInt() > 0 && meta.value("fileID").toInt() > 0) {
        d.source = Download::Nexus;
      } else if (!direct.isEmpty()) {
        d.url           = direct;
        const auto link = GitHubLink::parse(direct);
        d.source        = link && namesFile(*link) ? Download::GitHub : Download::Other;
      } else if (!manual.isEmpty()) {
        d.url    = manual;
        d.source = Download::Other;
      }
    }
    if (d.source == Download::None || d.source == Download::GitHub) {
      d.link = linkOfFile(d.path);
    }
    downloads.push_back(std::move(d));
  }
  return downloads;
}

QByteArray sha256Of(const QString& path, const std::atomic<bool>& stop)
{
  QFile file(path);
  if (!file.open(QIODevice::ReadOnly | QIODevice::Unbuffered)) {
    return {};
  }
  QCryptographicHash hash(QCryptographicHash::Sha256);
  QByteArray buffer(1024 * 1024, Qt::Uninitialized);
  for (;;) {
    if (stop) {
      return {};
    }
    const qint64 read = file.read(buffer.data(), buffer.size());
    if (read < 0) {
      return {};
    }
    if (read == 0) {
      return hash.result();
    }
    hash.addData(QByteArrayView(buffer.constData(), read));
  }
}

bool needsHash(const Download& download, const GitHubRepo& repo)
{
  return std::any_of(repo.assets.begin(), repo.assets.end(), [&](const auto& a) {
    return a.size == download.size && !a.sha256.isEmpty();
  });
}

Match match(const Download& download, const QByteArray& sha256, const GitHubRepo& repo)
{
  Match result;
  result.repo = repo.fullName;

  if (download.link && download.link->kind == GitHubLink::SourceTag) {
    result.how       = Match::SourceCode;
    result.asset.tag = download.link->tag;
    result.asset.url =
        QString("https://github.com/%1/archive/refs/tags/%2.zip")
            .arg(repo.fullName,
                 QString::fromUtf8(QUrl::toPercentEncoding(download.link->tag, "/")));
    return result;
  }
  if (download.link && download.link->kind == GitHubLink::SourceOther) {
    result.reason = tr("The source code of a branch changes, it has no lasting link");
    return result;
  }

  // the same file can be in several releases: the one it was downloaded from first,
  // then the one with the same name, then the newest
  const QString tag = download.link ? download.link->tag : QString();
  int best          = -1;
  int bestScore     = -1;
  bool nameSeen     = false;
  bool sizeSeen     = false;
  bool unreadable   = false;
  const int count   = static_cast<int>(repo.assets.size());
  for (int i = 0; i < count; ++i) {
    const GitHubAsset& a = repo.assets[i];
    const bool named     = sameName(download.name, a.name) ||
                           (download.link && !download.link->file.isEmpty() &&
                            sameName(download.link->file, a.name));
    nameSeen             = nameSeen || named;
    if (a.size != download.size) {
      continue;
    }

    int score = 0;
    if (!a.sha256.isEmpty()) {
      if (sha256.isEmpty()) {
        unreadable = true;
        continue;
      }
      if (a.sha256 != sha256) {
        sizeSeen = true;
        continue;
      }
      score = 4;
    } else if (!named) {
      sizeSeen = true;
      continue;
    }
    score += (!tag.isEmpty() && a.tag == tag ? 2 : 0) + (named ? 1 : 0);
    if (score > bestScore) {
      best      = i;
      bestScore = score;
    }
  }

  if (best >= 0) {
    result.asset = repo.assets[best];
    result.how   = bestScore >= 4 ? Match::Sha256 : Match::NameAndSize;
  } else if (unreadable) {
    result.reason = tr("The file could not be read");
  } else if (repo.assets.empty()) {
    result.reason = tr("This repository has no release file");
  } else if (nameSeen) {
    result.reason = tr("The release has a file of this name with another content");
  } else if (sizeSeen) {
    result.reason = tr("A release file has the same size but another content");
  } else {
    result.reason = tr("No release file has this size");
  }
  return result;
}

QString titleOf(const QString& fileName)
{
  static const QRegularExpression copy(" ?\\(\\d+\\)$");
  // the version and what follows: "-1.3.7", "_v2.0-beta", " 1-2-5"
  static const QRegularExpression version(
      "[-_. ]*(?<![a-z0-9])v?\\d+([._-]\\d+)+.*$|[-_. ]+v\\d+$",
      QRegularExpression::CaseInsensitiveOption);

  QString base = fileName.left(fileName.lastIndexOf('.')).remove(copy);
  if (base.endsWith(".tar", Qt::CaseInsensitive)) {
    base.chop(4);
  }
  const QString title = QString(base).remove(version).trimmed();
  return title.isEmpty() ? base : title;
}

QString versionOf(const QString& tag, const QString& fileName)
{
  static const QRegularExpression number(
      "\\d+(\\.\\d+)+([-.]?(alpha|beta|rc)[-.]?\\d*)?",
      QRegularExpression::CaseInsensitiveOption);
  static const QRegularExpression whole("^v?(\\d.*)$",
                                        QRegularExpression::CaseInsensitiveOption);
  if (const auto m = number.match(tag); m.hasMatch()) {
    return m.captured(0);
  }
  if (const auto m = number.match(fileName); m.hasMatch()) {
    return m.captured(0);
  }
  if (const auto m = whole.match(tag); m.hasMatch()) {
    return m.captured(1);
  }
  return {};
}

namespace
{

  // what stays the same in the names of a file from one version to the next
  QString sameTitle(const QString& fileName)
  {
    static const QRegularExpression number("^\\d+_(?=\\D)");
    return comparable(titleOf(QString(fileName).remove(number)) + ".x");
  }

  // "skse-" for "skse-v1.2": the releases of the same thing share it
  QString tagPrefix(const QString& tag)
  {
    static const QRegularExpression number("v?\\d.*$",
                                           QRegularExpression::CaseInsensitiveOption);
    return QString(tag).remove(number).toLower();
  }

  VersionInfo numbered(const QString& version)
  {
    VersionInfo v(version);
    if (v.scheme() == VersionInfo::SCHEME_DATE || v == VersionInfo("0")) {
      v.clear();
    }
    return v;
  }

  const GitHubAsset* assetLike(const QString& title, const QString& tag,
                               const GitHubRepo& repo)
  {
    for (const GitHubAsset& asset : repo.assets) {
      if (asset.tag == tag && sameTitle(asset.name) == title) {
        return &asset;
      }
    }
    return nullptr;
  }

}  // namespace

QString versionOf(const GitHubRelease& release, const QString& fileName,
                  const GitHubRepo& repo)
{
  const GitHubAsset* asset = assetLike(sameTitle(fileName), release.tag, repo);
  return versionOf(release.tag, asset != nullptr ? asset->name : QString());
}

std::optional<GitHubRelease> releaseOf(const Installed& installed,
                                       const GitHubRepo& repo)
{
  const auto byTag = [&](const QString& tag) -> std::optional<GitHubRelease> {
    for (const GitHubRelease& release : repo.releases) {
      if (release.tag == tag) {
        return release;
      }
    }
    return {};
  };

  if (installed.link && !installed.link->tag.isEmpty()) {
    if (const auto release = byTag(installed.link->tag)) {
      return release;
    }
    // removed since, or too old to be listed
    return GitHubRelease{installed.link->tag, false, {}};
  }

  QStringList tags;
  for (const GitHubAsset& asset : repo.assets) {
    if (sameName(installed.fileName, asset.name) &&
        (installed.size < 0 || installed.size == asset.size) &&
        !tags.contains(asset.tag)) {
      tags.append(asset.tag);
    }
  }
  if (tags.size() == 1) {
    return byTag(tags.first());
  }

  if (const VersionInfo version = numbered(installed.version); version.isValid()) {
    for (const GitHubRelease& release : repo.releases) {
      if (!tags.isEmpty() && !tags.contains(release.tag)) {
        continue;
      }
      const VersionInfo other = numbered(versionOf(release, installed.fileName, repo));
      if (other.isValid() && other == version) {
        return release;
      }
    }
  }
  return {};
}

std::optional<GitHubRelease> newerRelease(const Installed& installed,
                                          const GitHubRepo& repo)
{
  const auto current  = releaseOf(installed, repo);
  const QString title = sameTitle(installed.fileName);

  // the version of the release rather than the one of the mod, which can be changed
  VersionInfo version;
  if (current) {
    version = numbered(versionOf(*current, installed.fileName, repo));
  }
  if (!version.isValid()) {
    version = numbered(installed.version);
  }
  if (!current && !version.isValid()) {
    return {};
  }

  // whether another release has the file too: its name can be trusted then
  const bool isTitled =
      std::any_of(repo.assets.begin(), repo.assets.end(), [&](const GitHubAsset& a) {
        return (!current || a.tag != current->tag) && sameTitle(a.name) == title;
      });
  const auto isSameMod = [&](const GitHubRelease& release) {
    if (isTitled) {
      return assetLike(title, release.tag, repo) != nullptr;
    }
    return tagPrefix(release.tag) == (current ? tagPrefix(current->tag) : QString());
  };

  std::vector<GitHubRelease> others;
  for (const GitHubRelease& release : repo.releases) {
    if ((!current || release.tag != current->tag) && isSameMod(release)) {
      others.push_back(release);
    }
  }
  const bool wantsPrereleases =
      (current && current->prerelease) ||
      std::all_of(others.begin(), others.end(), [](const GitHubRelease& release) {
        return release.prerelease;
      });
  std::stable_sort(others.begin(), others.end(),
                   [](const GitHubRelease& a, const GitHubRelease& b) {
                     return a.published > b.published;
                   });

  for (const GitHubRelease& release : others) {
    if (release.prerelease && !wantsPrereleases) {
      continue;
    }
    const VersionInfo other = numbered(versionOf(release, installed.fileName, repo));
    if (version.isValid() && other.isValid()) {
      // a fix of an older version can be published after the newest one
      if (version < other) {
        return release;
      }
    } else if (current && current->published.isValid() &&
               release.published > current->published) {
      return release;
    }
  }
  return {};
}

bool writeMeta(const Download& download, const Match& match, const QString& modName)
{
  if (match.how == Match::NoMatch || match.asset.url.isEmpty()) {
    return false;
  }

  QSettings meta(download.path + ".meta", QSettings::IniFormat);
  meta.setValue("gameName", "");
  meta.setValue("modID", 0);
  meta.setValue("fileID", 0);
  meta.setValue("repository", "GitHub");
  meta.setValue("directURL", match.asset.url);
  meta.setValue("url", match.asset.url);
  // Wabbajack marks so the files it finds nowhere
  meta.remove("unknownArchive");

  // the names the user or a plugin gave stay
  if (meta.value("name").toString().isEmpty()) {
    meta.setValue("name", titleOf(download.name));
  }
  if (meta.value("modName").toString().isEmpty()) {
    meta.setValue("modName", modName.isEmpty() ? titleOf(download.name) : modName);
  }
  const VersionInfo known(meta.value("version").toString());
  if (!known.isValid() || known == VersionInfo("0")) {
    const VersionInfo version(versionOf(match.asset.tag, download.name));
    if (version.isValid()) {
      meta.setValue("version", version.canonicalString());
    }
  }
  meta.sync();
  if (meta.status() != QSettings::NoError) {
    log::error("cannot write the source of {} in its .meta file", download.path);
    return false;
  }
  log::info("source of {}: {}", download.name, match.asset.url);
  return true;
}

}  // namespace githubsources
