#include "githubupdates.h"
#include "downloadmanager.h"
#include "modinfo.h"
#include "organizercore.h"
#include "settings.h"

#include <QDir>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QtConcurrent/QtConcurrentRun>
#include <log.h>
#include <versioninfo.h>

#include <algorithm>

using namespace MOBase;

namespace
{

// an answer of the last minutes is not asked again
constexpr int FreshSeconds = 300;
constexpr int MaxRequests  = 4;

}  // namespace

GitHubUpdates::GitHubUpdates(OrganizerCore& core, QObject* parent)
    : QObject(parent), m_core(core)
{}

QString GitHubUpdates::pageOf(const ModInfo& mod)
{
  if (mod.nexusId() > 0) {
    return {};
  }
  auto link = GitHubLink::parse(mod.url());
  if (!link) {
    return {};
  }
  link->tag.clear();
  return link->pageUrl();
}

void GitHubUpdates::check(const QStringList& names)
{
  if (m_running || m_core.settings().network().offlineMode()) {
    return;
  }

  const QDir downloads(m_core.settings().paths().downloads());
  std::vector<Mod> mods;
  for (const QString& name : names) {
    const ModInfo::Ptr info = ModInfo::getByName(name);
    if (!info || !info->isRegular() || info->isBackup() || info->isSeparator() ||
        info->nexusId() > 0) {
      continue;
    }
    Mod mod;
    mod.name          = name;
    mod.url           = info->url();
    const QString own = info->installationFile();
    if (!own.isEmpty()) {
      mod.archive = QDir::cleanPath(downloads.absoluteFilePath(own));
    }
    if (mod.url.isEmpty() && mod.archive.isEmpty()) {
      continue;
    }
    mod.lastCheck         = info->getLastNexusUpdate();
    mod.installed.version = info->version().canonicalString();
    mods.push_back(std::move(mod));
  }
  if (mods.empty()) {
    return;
  }

  m_running     = true;
  auto* watcher = new QFutureWatcher<std::vector<Mod>>(this);
  connect(watcher, &QFutureWatcher<std::vector<Mod>>::finished, this, [this, watcher] {
    watcher->deleteLater();
    start(watcher->result());
  });
  watcher->setFuture(QtConcurrent::run(&GitHubUpdates::readSources, std::move(mods)));
}

std::vector<GitHubUpdates::Mod> GitHubUpdates::readSources(std::vector<Mod> mods)
{
  std::vector<Mod> found;
  for (Mod& mod : mods) {
    const auto page = GitHubLink::parse(mod.url);
    if (!mod.archive.isEmpty()) {
      const QFileInfo file(mod.archive);
      mod.installed.fileName = file.fileName();
      mod.installed.size     = file.exists() ? file.size() : -1;
      mod.installed.link     = githubsources::linkOfFile(mod.archive);
    }

    // a mod with a page elsewhere is followed there
    if (!page && !mod.url.isEmpty()) {
      continue;
    }
    const auto& link = mod.installed.link;
    if (page && link && !link->name.isEmpty() &&
        page->key().compare(link->key(), Qt::CaseInsensitive) != 0) {
      // the page the user chose; the release named is one of another repository
      mod.installed.link.reset();
      mod.key = page->key();
    } else if (link) {
      mod.key = page ? page->key() : link->key();
    } else if (page) {
      mod.key = page->key();
    } else {
      continue;
    }
    found.push_back(std::move(mod));
  }
  return found;
}

void GitHubUpdates::start(std::vector<Mod> mods)
{
  m_core.downloadManager()->gitHub().clear(FreshSeconds);

  // mods without a check yet come first, their date is not valid
  std::stable_sort(mods.begin(), mods.end(), [](const Mod& a, const Mod& b) {
    return a.lastCheck < b.lastCheck;
  });
  m_checked = m_updates = m_left = 0;
  for (Mod& mod : mods) {
    const auto it = std::find_if(m_queue.begin(), m_queue.end(), [&](const Repo& repo) {
      return repo.key.compare(mod.key, Qt::CaseInsensitive) == 0;
    });
    if (it != m_queue.end()) {
      it->mods.push_back(std::move(mod));
    } else {
      Repo repo{mod.key, {}};
      repo.mods.push_back(std::move(mod));
      m_queue.push_back(std::move(repo));
    }
  }
  log::debug("github: checking {} mods from {} repositories for updates", mods.size(),
             m_queue.size());
  next();
}

void GitHubUpdates::next()
{
  if (m_queue.empty() && m_requests == 0) {
    m_running = false;
    if (m_checked > 0 || m_left > 0) {
      log::info("github: {} mods checked, {} with a newer release, {} left", m_checked,
                m_updates, m_left);
    }
    emit checked(m_checked, m_updates, m_left);
    return;
  }

  while (!m_queue.empty() && m_requests < MaxRequests) {
    Repo repo = std::move(m_queue.front());
    m_queue.pop_front();
    ++m_requests;
    const QString key = repo.key;
    m_core.downloadManager()->gitHub().get(
        key, this, [this, repo = std::move(repo)](GitHubReleases::Repo answer) {
          --m_requests;
          if (answer->limited) {
            m_left += static_cast<int>(repo.mods.size());
            for (const Repo& other : m_queue) {
              m_left += static_cast<int>(other.mods.size());
            }
            m_queue.clear();
          } else if (answer->error.isEmpty()) {
            for (const Mod& mod : repo.mods) {
              apply(mod, *answer);
            }
          }
          next();
        });
  }
}

void GitHubUpdates::apply(const Mod& mod, const GitHubRepo& repo)
{
  // the list can have changed meanwhile
  const ModInfo::Ptr info = ModInfo::getByName(mod.name);
  if (!info || info->nexusId() > 0 || info->url() != mod.url) {
    return;
  }

  const auto& installed = mod.installed;
  if (mod.url.isEmpty() && !repo.fullName.isEmpty()) {
    info->setUrl("https://github.com/" + repo.fullName);
  }

  ++m_checked;
  const auto newer = githubsources::newerRelease(installed, repo);
  if (newer) {
    // without a number in the version of the mod, the one of its release
    if (const auto current = githubsources::releaseOf(installed, repo);
        current && (!info->version().isValid() ||
                    info->version().scheme() == VersionInfo::SCHEME_DATE)) {
      const VersionInfo version(
          githubsources::versionOf(*current, installed.fileName, repo));
      if (version.isValid()) {
        info->setVersion(version);
      }
    }

    VersionInfo newest(githubsources::versionOf(*newer, installed.fileName, repo));
    if (!newest.isValid()) {
      newest = VersionInfo("d" + newer->published.toString("yyyy.M.d"));
    }
    if (info->version() < newest) {
      ++m_updates;
    } else {
      log::info("github: {} is newer than the release of {}, but its version {} is not "
                "above {}",
                newer->tag, mod.name, newest.displayString(),
                info->version().displayString());
    }
    info->setNewestVersion(newest);
    if (newer->published.isValid()) {
      info->setNexusLastModified(newer->published);
    }
  } else if (info->updateAvailable()) {
    // updated since the last check
    info->setNewestVersion(info->version());
  }
  info->setLastNexusUpdate(QDateTime::currentDateTimeUtc());
}
