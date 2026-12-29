#ifndef GITHUBUPDATES_H
#define GITHUBUPDATES_H

#include "githubsources.h"

#include <QDateTime>
#include <QObject>
#include <QString>
#include <QStringList>

#include <deque>
#include <vector>

class ModInfo;
class OrganizerCore;

// Looks for newer releases of the mods installed from GitHub, as the update check of
// Nexus does for its mods: the newest version goes in the mod, where the mod list, its
// filter and the Updates tab find it.
class GitHubUpdates : public QObject
{
  Q_OBJECT

public:
  explicit GitHubUpdates(OrganizerCore& core, QObject* parent = nullptr);

  // the page of the repository a mod is from, empty when it is not from GitHub or also
  // from Nexus, whose check is used then
  static QString pageOf(const ModInfo& mod);

  // Checks the mods of these names, those from elsewhere are passed over. The ones
  // checked the longest ago come first: when GitHub's limit of requests is reached, the
  // rest is for the next check. Nothing is done while a check runs.
  void check(const QStringList& mods);

signals:
  // how many mods were checked, have a newer release, and are left because of the limit
  void checked(int mods, int updates, int left);

private:
  struct Mod
  {
    QString name;
    QString url;
    QString archive;
    QDateTime lastCheck;
    githubsources::Installed installed;
    QString key;
  };

  struct Repo
  {
    QString key;
    std::vector<Mod> mods;
  };

  OrganizerCore& m_core;
  bool m_running = false;
  std::deque<Repo> m_queue;
  int m_requests = 0;
  int m_checked  = 0;
  int m_updates  = 0;
  int m_left     = 0;

  // reads what the archives are from, on a pool thread
  static std::vector<Mod> readSources(std::vector<Mod> mods);
  void start(std::vector<Mod> mods);
  void next();
  void apply(const Mod& mod, const GitHubRepo& repo);
};

#endif  // GITHUBUPDATES_H
