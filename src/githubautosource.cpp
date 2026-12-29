#include "githubautosource.h"
#include "downloadmanager.h"

#include <QFile>
#include <QFileInfo>
#include <QTimer>
#include <QtConcurrent/QtConcurrentRun>
#include <log.h>

#include <algorithm>

using namespace MOBase;
using namespace githubsources;

GitHubAutoSource::GitHubAutoSource(DownloadManager& downloads, GitHubReleases& releases)
    : QObject(&downloads), m_downloads(downloads), m_releases(releases),
      m_stop(std::make_shared<std::atomic<bool>>(false))
{}

GitHubAutoSource::~GitHubAutoSource()
{
  *m_stop = true;
}

void GitHubAutoSource::check(const QString& folder, const QStringList& names)
{
  QStringList fresh;
  for (const QString& name : names) {
    const QString path = folder + "/" + name;
    if (!m_seen.contains(path.toLower())) {
      fresh.append(path);
    }
  }
  if (fresh.isEmpty()) {
    return;
  }

  // the browser writes the address right after it gave the file its name
  QTimer::singleShot(3000, this, [this, fresh] {
    QtConcurrent::run([fresh] {
      std::vector<Download> found;
      for (const QString& path : fresh) {
        const QFileInfo info(path);
        if (!info.exists() || info.size() == 0 || QFile::exists(path + ".meta")) {
          continue;
        }
        const auto link = linkOfFile(path);
        if (link &&
            (link->kind == GitHubLink::Asset || link->kind == GitHubLink::SourceTag)) {
          Download d;
          d.path = path;
          d.name = info.fileName();
          d.size = info.size();
          d.link = link;
          found.push_back(std::move(d));
        }
      }
      return found;
    }).then(this, [this, fresh](const std::vector<Download>& found) {
      for (const QString& path : fresh) {
        // a file still being downloaded is looked at again
        if (QFileInfo(path).size() > 0) {
          m_seen.insert(path.toLower());
        }
      }
      for (const Download& d : found) {
        const bool queued =
            std::any_of(m_queue.begin(), m_queue.end(), [&](const Download& q) {
              return q.path.compare(d.path, Qt::CaseInsensitive) == 0;
            });
        if (!queued) {
          m_queue.push_back(d);
        }
      }
      next();
    });
  });
}

void GitHubAutoSource::next()
{
  if (m_busy || m_queue.empty()) {
    return;
  }
  m_busy           = true;
  const Download d = m_queue.front();
  m_queue.erase(m_queue.begin());

  const auto done = [this] {
    m_busy = false;
    next();
  };

  m_releases.get(d.link->key(), this, [this, d, done](GitHubReleases::Repo repo) {
    if (!repo->error.isEmpty()) {
      if (repo->limited) {
        // the others would only get the same answer; the window can do them later
        m_queue.clear();
      }
      done();
      return;
    }
    if (!needsHash(d, *repo)) {
      write(d, match(d, {}, *repo));
      done();
      return;
    }
    QtConcurrent::run([path = d.path, stop = m_stop] {
      return sha256Of(path, *stop);
    }).then(this, [this, d, repo, done](const QByteArray& sha256) {
      write(d, match(d, sha256, *repo));
      done();
    });
  });
}

void GitHubAutoSource::write(const Download& download, const Match& match)
{
  if (match.how == Match::NoMatch) {
    log::debug("github: {} not found in {}: {}", download.name, match.repo,
               match.reason);
    return;
  }
  if (!QFile::exists(download.path) || QFile::exists(download.path + ".meta")) {
    return;
  }
  bool written = false;
  {
    const auto noRefresh = m_downloads.dirWatcher().scopedGuard();
    written              = writeMeta(download, match, {});
  }
  if (written) {
    m_downloads.refreshList();
  }
}
