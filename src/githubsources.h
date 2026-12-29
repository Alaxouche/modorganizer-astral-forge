#ifndef GITHUBSOURCES_H
#define GITHUBSOURCES_H

#include "githubreleases.h"

#include <QString>
#include <QStringList>

#include <atomic>
#include <optional>
#include <vector>

// Where the archives of the downloads folder come from, as their .meta files tell and,
// for those from GitHub, as its releases tell. The functions here touch no mod and no
// widget: they run on a pool thread.
namespace githubsources
{

struct Download
{
  // where the .meta file says the archive comes from
  enum Source
  {
    None,    // nothing in the .meta file, or no .meta file
    Nexus,   // game, mod and file id
    GitHub,  // directURL is a file of a GitHub release or the source of a tag
    Other    // another directURL or manualURL
  };

  QString path;
  QString name;
  qint64 size   = 0;
  Source source = None;
  // directURL or manualURL
  QString url;
  bool hasMeta = false;

  // the GitHub address found in the .meta file or in what the browser wrote with the
  // file, a guess until the release file is compared
  std::optional<GitHubLink> link;
};

struct Match
{
  enum How
  {
    NoMatch,
    Sha256,       // the hash GitHub gives is the one of the file
    NameAndSize,  // GitHub has no hash for this file
    SourceCode    // archive of a tag, which GitHub describes nowhere
  };

  How how = NoMatch;
  // "owner/name"
  QString repo;
  GitHubAsset asset;
  // for NoMatch, what differs
  QString reason;
};

// whether the .meta file or the browser gave the GitHub address a file was saved from
std::optional<GitHubLink> linkOfFile(const QString& path);

// the archives of the folder
std::vector<Download> scan(const QString& folder, const QStringList& extensions);

// SHA-256 of a file, empty when it cannot be read or stop became true
QByteArray sha256Of(const QString& path, const std::atomic<bool>& stop);

// whether a release file has the size of the download and a hash to compare with
bool needsHash(const Download& download, const GitHubRepo& repo);

Match match(const Download& download, const QByteArray& sha256, const GitHubRepo& repo);

// "CommunityShaders" for "CommunityShaders-1.3.7 (1).zip"
QString titleOf(const QString& fileName);

// "1.3.7" for the tag "v1.3.7", else what the file name has, else nothing
QString versionOf(const QString& tag, const QString& fileName);

// What is known of the archive a mod was installed from
struct Installed
{
  QString fileName;
  // -1 when the archive is gone
  qint64 size = -1;
  std::optional<GitHubLink> link;
  // the version of the mod
  QString version;
};

// the release the archive is from: the one its address names, else the only one with
// this file, else the one of this version
std::optional<GitHubRelease> releaseOf(const Installed& installed,
                                       const GitHubRepo& repo);

// The release to update to, nothing when the archive is from the newest one or when
// that cannot be told. A repository can publish several mods, each with its own
// releases: only those with the same file, whatever its version, count. Prereleases
// only count for a mod installed from one, or when there is nothing else.
std::optional<GitHubRelease> newerRelease(const Installed& installed,
                                          const GitHubRepo& repo);

// the version a release gives to the files called like this one
QString versionOf(const GitHubRelease& release, const QString& fileName,
                  const GitHubRepo& repo);

// Writes the source in the .meta file, what else it holds (installed, hidden...) stays.
// gameName is left empty on purpose: Wabbajack takes a .meta file with a game, a mod id
// and a file id for a Nexus file, even when the ids are 0, and never looks at
// directURL.
bool writeMeta(const Download& download, const Match& match, const QString& modName);

}  // namespace githubsources

#endif  // GITHUBSOURCES_H
