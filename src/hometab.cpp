#include "hometab.h"
#include "modinfo.h"
#include "organizercore.h"
#include "pluginlist.h"
#include "settings.h"
#include "shared/directoryentry.h"
#include "shared/filesorigin.h"
#include <iplugingame.h>
#include <utility.h>

#include <QDirIterator>
#include <QFrame>
#include <QGridLayout>
#include <QLabel>
#include <QLocale>
#include <QPushButton>
#include <QResizeEvent>
#include <QScrollArea>
#include <QStorageInfo>
#include <QVBoxLayout>
#include <QtConcurrent/QtConcurrentRun>
#include <algorithm>

using namespace MOBase;

namespace
{

// a card is not made narrower than this: the cards take one column more or less
constexpr int CardWidth = 260;

// less than this left on a drive is worth a word: an update of a large mod, or the
// pagefile, may no longer fit
constexpr qint64 LowSpace = 15ll * 1024 * 1024 * 1024;

}  // namespace

HomeTab::HomeTab(OrganizerCore& core, QWidget* parent) : QWidget(parent), m_core(core)
{
  setObjectName("homeTab");

  auto* layout = new QVBoxLayout(this);
  layout->setContentsMargins(0, 0, 0, 0);
  auto* scroll = new QScrollArea;
  scroll->setWidgetResizable(true);
  scroll->setFrameShape(QFrame::NoFrame);
  scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
  layout->addWidget(scroll);

  auto* content       = new QWidget;
  auto* contentLayout = new QVBoxLayout(content);
  m_grid              = new QGridLayout;
  m_grid->setSpacing(8);
  contentLayout->addLayout(m_grid);
  contentLayout->addStretch(1);
  scroll->setWidget(content);

  m_mods     = addCard(tr("Mods"), tr("Conflict map"));
  m_plugins  = addCard(tr("Plugins"), tr("Show the plugins"));
  m_updates  = addCard(tr("Updates on Nexus"), tr("Show the updates"));
  m_problems = addCard(tr("Notifications"), tr("Show the notifications"));
  m_crashes  = addCard(tr("Last crashes"), tr("Show the crash logs"));
  m_disk     = addCard(tr("Disk space"), tr("Show the downloads"));
  if (SkseLogsTab::extenderName(core).isEmpty()) {
    // no script extender, no crash logs
    m_crashes.frame->hide();
    m_cards.erase(std::find_if(m_cards.begin(), m_cards.end(), [this](const Card& c) {
      return c.frame == m_crashes.frame;
    }));
  }

  auto* share = new QPushButton(tr("Export this list as a collection..."));
  share->setToolTip(tr("Writes a collection file Vortex can install, with the mods of "
                       "this profile that come from Nexus"));
  contentLayout->insertWidget(1, share, 0, Qt::AlignLeft);

  connect(m_mods.button, &QPushButton::clicked, this, &HomeTab::showConflicts);
  connect(m_plugins.button, &QPushButton::clicked, this, &HomeTab::showPlugins);
  connect(m_updates.button, &QPushButton::clicked, this, &HomeTab::showUpdates);
  connect(m_problems.button, &QPushButton::clicked, this, &HomeTab::showNotifications);
  connect(m_crashes.button, &QPushButton::clicked, this, &HomeTab::showCrashes);
  connect(m_disk.button, &QPushButton::clicked, this, &HomeTab::showDownloads);
  connect(share, &QPushButton::clicked, this, &HomeTab::exportCollection);

  connect(&m_reading, &QFutureWatcher<DiskFacts>::finished, this, [this] {
    showDiskFacts();
  });
  connect(&m_core, &OrganizerCore::directoryStructureReady, this, [this] {
    if (isVisible()) {
      activated();
    }
  });

  placeCards();
}

HomeTab::Card HomeTab::addCard(const QString& title, const QString& button)
{
  Card card;
  auto* frame = new QFrame;
  frame->setFrameShape(QFrame::StyledPanel);
  frame->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
  auto* layout = new QVBoxLayout(frame);
  auto* name   = new QLabel(title);
  layout->addWidget(name);

  card.frame = frame;
  card.value = new QLabel;
  QFont font = card.value->font();
  font.setPointSizeF(font.pointSizeF() * 1.7);
  font.setBold(true);
  card.value->setFont(font);
  layout->addWidget(card.value);

  card.detail = new QLabel;
  card.detail->setWordWrap(true);
  card.detail->setTextFormat(Qt::PlainText);
  card.detail->setAlignment(Qt::AlignLeft | Qt::AlignTop);
  card.detail->setTextInteractionFlags(Qt::TextSelectableByMouse);
  layout->addWidget(card.detail, 1);

  card.button = new QPushButton(button);
  layout->addWidget(card.button, 0, Qt::AlignLeft);

  m_cards.push_back(card);
  return card;
}

void HomeTab::placeCards()
{
  const int columns = std::clamp(width() / CardWidth, 1, 3);
  if (columns == m_columns) {
    return;
  }
  m_columns = columns;
  for (const Card& card : m_cards) {
    m_grid->removeWidget(card.frame);
  }
  for (int i = 0; i < static_cast<int>(m_cards.size()); ++i) {
    m_grid->addWidget(m_cards[i].frame, i / columns, i % columns);
  }
  for (int c = 0; c < 3; ++c) {
    m_grid->setColumnStretch(c, c < columns ? 1 : 0);
  }
}

void HomeTab::resizeEvent(QResizeEvent* e)
{
  QWidget::resizeEvent(e);
  placeCards();
}

void HomeTab::activated()
{
  fillList();
  fillNotifications();
  readDisks();
}

void HomeTab::setNotifications(std::size_t count)
{
  m_notifications = count;
  if (isVisible()) {
    fillNotifications();
  }
}

void HomeTab::fillNotifications()
{
  m_problems.value->setText(QLocale().toString(qulonglong(m_notifications)));
  m_problems.detail->setText(m_notifications == 0 ? tr("Nothing to report.")
                                                  : tr("Things to look at."));
  m_problems.button->setEnabled(m_notifications > 0);
}

void HomeTab::fillList()
{
  const QLocale locale;
  const Profile* profile = m_core.currentProfile();
  if (profile == nullptr) {
    return;
  }

  const auto* structure = m_core.directoryStructure();
  int mods = 0, active = 0, separators = 0, updates = 0;
  qulonglong files = 0;
  QStringList behind;
  m_modBytes = 0;
  for (unsigned int i = 0; i < ModInfo::getNumMods(); ++i) {
    const ModInfo::Ptr info = ModInfo::getByIndex(i);
    if (info->isSeparator()) {
      ++separators;
      continue;
    }
    if (!info->isRegular() || info->isBackup()) {
      continue;
    }
    ++mods;
    if (info->updateAvailable()) {
      ++updates;
      if (behind.size() < 4) {
        behind.append(info->name());
      }
    }
    if (!profile->modEnabled(i)) {
      continue;
    }
    ++active;
    const std::wstring name = info->internalName().toStdWString();
    if (structure != nullptr && structure->originExists(name)) {
      const auto& origin = structure->getOriginByName(name);
      files += origin.diskFiles();
      m_modBytes += static_cast<qint64>(origin.diskBytes());
    }
  }
  m_mods.value->setText(
      tr("%1 of %2 active").arg(locale.toString(active)).arg(locale.toString(mods)));
  m_mods.detail->setText(tr("%1 files, %2 in the active mods. %3 separators.")
                             .arg(locale.toString(files))
                             .arg(localizedByteSize(m_modBytes))
                             .arg(locale.toString(separators)));

  int full = 0, light = 0, medium = 0;
  PluginList* plugins = m_core.pluginList();
  for (const QString& plugin : plugins->pluginNames()) {
    if (!plugins->isEnabled(plugin)) {
      continue;
    }
    if (plugins->isMediumFlagged(plugin)) {
      ++medium;
    } else if (plugins->hasLightExtension(plugin) || plugins->isLightFlagged(plugin)) {
      ++light;
    } else {
      ++full;
    }
  }
  m_plugins.value->setText(tr("%1 active").arg(locale.toString(full + light + medium)));
  // the load order has 254 places for full plugins, 253 with light ones (FE) and 252
  // with medium ones (FD) as well; a light one takes a place of the 4096 under FE
  const int limit = 254 - (light > 0 ? 1 : 0) - (medium > 0 ? 1 : 0);
  QString detail  = tr("%1 full, %2 free. %3 light.")
                        .arg(locale.toString(full))
                        .arg(locale.toString(std::max(0, limit - full)))
                        .arg(locale.toString(light));
  if (medium > 0) {
    detail += " " + tr("%1 medium.").arg(locale.toString(medium));
  }
  m_plugins.detail->setText(detail);

  m_updates.value->setText(locale.toString(updates));
  if (updates == 0) {
    m_updates.detail->setText(tr("Every mod is at the version of the last check."));
  } else {
    QString text = behind.join("\n");
    if (updates > behind.size()) {
      text += "\n" + tr("and %1 more").arg(locale.toString(updates - behind.size()));
    }
    m_updates.detail->setText(text);
  }
}

void HomeTab::readDisks()
{
  if (m_reading.isRunning()) {
    return;
  }
  const auto paths        = m_core.settings().paths();
  const QString mods      = paths.mods();
  const QString downloads = paths.downloads();
  const QString overwrite = paths.overwrite();
  const QString game      = m_core.managedGame()->gameDirectory().absolutePath();
  const QStringList logs  = SkseLogsTab::folders(m_core);
  const QString binary    = m_core.managedGame()->binaryName();

  m_reading.setFuture(QtConcurrent::run([=] {
    DiskFacts facts;
    for (const QString& path : {mods, downloads, overwrite, game}) {
      const QStorageInfo info(path);
      if (!info.isValid() ||
          std::any_of(facts.drives.begin(), facts.drives.end(), [&](const Drive& d) {
            return d.root == info.rootPath();
          })) {
        continue;
      }
      facts.drives.push_back(
          {info.rootPath(), info.bytesTotal(), info.bytesAvailable()});
    }
    for (QDirIterator it(downloads, QDir::Files); it.hasNext();) {
      const QFileInfo file = it.nextFileInfo();
      facts.downloadBytes += file.size();
      facts.downloadFiles += file.suffix().compare("meta", Qt::CaseInsensitive) != 0;
    }
    for (QDirIterator it(overwrite, QDir::Files, QDirIterator::Subdirectories);
         it.hasNext(); it.next()) {
      ++facts.overwriteFiles;
    }
    facts.crashes = SkseLogsTab::recentCrashes(logs, binary, 4);
    return facts;
  }));
}

void HomeTab::showDiskFacts()
{
  const DiskFacts facts = m_reading.result();
  const QLocale locale;

  bool low = false;
  QStringList lines;
  for (const Drive& drive : facts.drives) {
    QString line = tr("%1 %2 free of %3")
                       .arg(QDir::toNativeSeparators(drive.root))
                       .arg(localizedByteSize(drive.free))
                       .arg(localizedByteSize(drive.total));
    if (drive.free < LowSpace) {
      low = true;
      line += " " + tr("(low)");
    }
    lines.append(line);
  }
  lines.append(tr("Downloads: %1 in %2 files")
                   .arg(localizedByteSize(facts.downloadBytes))
                   .arg(locale.toString(facts.downloadFiles)));
  lines.append(tr("Overwrite: %1 files").arg(locale.toString(facts.overwriteFiles)));
  m_disk.value->setText(low                    ? tr("Low space")
                        : facts.drives.empty() ? QString()
                                               : tr("%1 free").arg(localizedByteSize(
                                                     facts.drives.front().free)));
  m_disk.detail->setText(lines.join("\n"));

  QStringList crashes;
  for (const auto& crash : facts.crashes) {
    crashes.append(locale.toString(crash.time, QLocale::ShortFormat) +
                   (crash.summary.isEmpty() ? QString() : "\n    " + crash.summary));
  }
  QString last = tr("None");
  if (!facts.crashes.empty()) {
    const qint64 days = facts.crashes.front().time.daysTo(QDateTime::currentDateTime());
    last              = days <= 0   ? tr("Today")
                        : days == 1 ? tr("Yesterday")
                                    : tr("%1 days ago").arg(days);
  }
  m_crashes.value->setText(last);
  m_crashes.detail->setText(crashes.isEmpty() ? tr("No crash log.")
                                              : crashes.join("\n"));
  m_crashes.button->setEnabled(!facts.crashes.empty());
}
