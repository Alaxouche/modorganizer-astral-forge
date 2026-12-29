#ifndef GITHUBAUTOSOURCE_H
#define GITHUBAUTOSOURCE_H

#include "githubsources.h"

#include <QObject>
#include <QSet>
#include <QStringList>

#include <atomic>
#include <memory>
#include <vector>

class DownloadManager;

// Writes the .meta file of the archives a browser saved in the downloads folder from a
// GitHub release, when the release file is the same. The files without a .meta file are
// given by the download manager after a refresh.
class GitHubAutoSource : public QObject
{
  Q_OBJECT

public:
  GitHubAutoSource(DownloadManager& downloads, GitHubReleases& releases);
  ~GitHubAutoSource();

  // names of files without a .meta file, in the folder
  void check(const QString& folder, const QStringList& names);

private:
  DownloadManager& m_downloads;
  GitHubReleases& m_releases;
  std::shared_ptr<std::atomic<bool>> m_stop;
  // looked at in this session, by lower case path
  QSet<QString> m_seen;
  std::vector<githubsources::Download> m_queue;
  bool m_busy = false;

  void next();
  void write(const githubsources::Download& download,
             const githubsources::Match& match);
};

#endif  // GITHUBAUTOSOURCE_H
