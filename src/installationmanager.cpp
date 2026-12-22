/*
Copyright (C) 2012 Sebastian Herbord. All rights reserved.

This file is part of Mod Organizer.

Mod Organizer is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

Mod Organizer is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Mod Organizer.  If not, see <http://www.gnu.org/licenses/>.
*/

#include <tuple>

#include "installationmanager.h"

#include "categories.h"
#include "filesystemutilities.h"
#include "iplugininstallercustom.h"
#include "iplugininstallersimple.h"
#include "messagedialog.h"
#include "modinfo.h"
#include "nexusinterface.h"
#include "pointlessfiles.h"
#include "queryoverwritedialog.h"
#include "questionboxmemory.h"
#include "report.h"
#include "selectiondialog.h"
#include "settings.h"
#include <scopeguard.h>
#include <utility.h>

#include <QApplication>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QDirIterator>
#include <QEventLoop>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QInputDialog>
#include <QLibrary>
#include <QMessageBox>
#include <QProgressDialog>
#include <QPushButton>
#include <QSettings>
#include <QTextDocument>
#include <QTimer>
#include <QtConcurrent/QtConcurrentRun>
#include <thread>

#include <QElapsedTimer>
#include <array>
#include <atomic>
#include <mutex>
#include <optional>
#include <thread>

#include <Shellapi.h>

#include <boost/assign.hpp>
#include <boost/scoped_ptr.hpp>

#include "archivefiletree.h"

using namespace MOBase;
using namespace MOShared;

InstallationResult::InstallationResult(IPluginInstaller::EInstallResult result)
    : m_result(result), m_name(), m_iniTweaks(false), m_backup(false), m_merged(false),
      m_replaced(false)
{}

template <typename T>
static T resolveFunction(QLibrary& lib, const char* name)
{
  T temp = reinterpret_cast<T>(lib.resolve(name));
  if (temp == nullptr) {
    throw std::runtime_error(QObject::tr("invalid 7-zip32.dll: %1")
                                 .arg(lib.errorString())
                                 .toLatin1()
                                 .constData());
  }
  return temp;
}

InstallationManager::InstallationManager() : m_ParentWidget(nullptr), m_IsRunning(false)
{
  m_ArchiveHandler = CreateArchive();
  if (!m_ArchiveHandler->isValid()) {
    throw MyException(getErrorString(m_ArchiveHandler->getLastError()));
  }
  m_ArchiveHandler->setLogCallback([](auto level, auto const& message) {
    using LogLevel = Archive::LogLevel;
    switch (level) {
    case LogLevel::Debug:
      log::debug("{}", message);
      break;
    case LogLevel::Info:
      log::info("{}", message);
      break;
    case LogLevel::Warning:
      log::warn("{}", message);
      break;
    case LogLevel::Error:
      log::error("{}", message);
      break;
    }
  });

  // Connect the query password slot - This is the only way I found to be able to query
  // user from a separate thread. We use a BlockingQueuedConnection so that calling
  // passwordRequested() will block until the end of the slot.
  connect(this, &InstallationManager::passwordRequested, this,
          &InstallationManager::queryPassword, Qt::BlockingQueuedConnection);
}

InstallationManager::~InstallationManager() {}

void InstallationManager::setParentWidget(QWidget* widget)
{
  m_ParentWidget = widget;
}

void InstallationManager::setPluginContainer(const PluginContainer* pluginContainer)
{
  m_PluginContainer = pluginContainer;
}

void InstallationManager::queryPassword()
{
  m_Password = QInputDialog::getText(m_ParentWidget, tr("Password required"),
                                     tr("Password"), QLineEdit::Password);
}

namespace
{
// whether the file is a zip, by its first bytes: its name may say otherwise
bool isZip(const QString& path)
{
  QFile file(path);
  return file.open(QIODevice::ReadOnly) && file.read(4) == QByteArray("PK\x03\x04", 4);
}

// copies a mod on another thread: the window was frozen until the last file of a large
// one was copied
bool copyInBackground(const QString& from, const QString& to, QWidget* parent)
{
  QProgressDialog progress(QObject::tr("Making a backup of the mod"), QString(), 0, 0,
                           parent);
  progress.setWindowModality(Qt::WindowModal);
  progress.setMinimumDuration(300);

  QFutureWatcher<bool> watcher;
  QEventLoop loop;
  QObject::connect(&watcher, &QFutureWatcher<bool>::finished, &loop, &QEventLoop::quit);
  watcher.setFuture(QtConcurrent::run([from, to] {
    return copyDir(from, to, false);
  }));

  QTimer::singleShot(300, &loop, [&progress] {
    progress.show();
  });
  loop.exec(QEventLoop::ExcludeUserInputEvents);
  return watcher.result();
}

}  // namespace

std::optional<bool> InstallationManager::extractInParallel(const QString& extractPath,
                                                           const QString& title,
                                                           bool silent)
{
  // Creating a file takes about 1 ms with an antivirus, one after the other, and a zip
  // is decoded by one thread: several readers of the archive, each with a share of the
  // files, overlap both. With four, a zip took a half to a third of the time whatever
  // the size of its files, and six took a quarter less again; a solid 7z of 4,000 small
  // files took a third with four.
  // Each reader of a solid archive decodes all that comes before its files: a 7z of big
  // files gains nothing and is read once.
  constexpr std::size_t minFiles   = 300;
  constexpr uint64_t maxAverage    = 1024 * 1024;
  constexpr std::size_t minZipSize = 32 * 1024 * 1024;
  constexpr std::size_t minReaders = 4;
  constexpr std::size_t maxReaders = 6;

  const unsigned int threadCount = std::thread::hardware_concurrency();
  if (m_ArchivePath.isEmpty() || threadCount < minReaders) {
    return std::nullopt;
  }

  const auto& files = m_ArchiveHandler->getFileList();
  std::vector<std::size_t> wanted;
  uint64_t bytes = 0;
  for (std::size_t i = 0; i < files.size(); ++i) {
    if (!files[i]->isDirectory() && !files[i]->getOutputFilePaths().empty()) {
      wanted.push_back(i);
      bytes += files[i]->getSize();
    }
  }
  if (wanted.size() < maxReaders) {
    return std::nullopt;
  }

  const bool zip = isZip(m_ArchivePath);
  const bool manySmall =
      wanted.size() >= minFiles && bytes / wanted.size() < maxAverage;
  if (!manySmall && (bytes < minZipSize || !zip)) {
    return std::nullopt;
  }
  // more readers of a 7z would only decode more of it, and hold more dictionaries
  const std::size_t readers = zip && threadCount >= 8 ? maxReaders : minReaders;

  std::vector<std::unique_ptr<Archive>> parts;
  for (std::size_t k = 0; k < readers; ++k) {
    auto part = CreateArchive();
    if (!part->isValid() ||
        !part->open(m_ArchivePath.toStdWString(),
                    [this]() -> std::wstring {
                      // the password given for the archive, if it needed one
                      return m_Password.toStdWString();
                    }) ||
        part->getFileList().size() != files.size()) {
      log::debug("cannot open '{}' a second time, extracting it once", m_ArchivePath);
      return std::nullopt;
    }
    parts.push_back(std::move(part));
  }

  // the folders go to the first reader
  for (std::size_t i = 0; i < files.size(); ++i) {
    if (files[i]->isDirectory()) {
      for (const auto& p : files[i]->getOutputFilePaths()) {
        parts[0]->getFileList()[i]->addOutputFilePath(p);
      }
    }
  }
  // contiguous shares, so that a reader does not decode what is after its last file,
  // nor the blocks without a file for it; a file costs its creation and its bytes
  const auto cost = [&](std::size_t i) {
    return 300'000 + files[i]->getSize();
  };
  uint64_t total = 0, before = 0;
  for (const std::size_t i : wanted) {
    total += cost(i);
  }
  for (const std::size_t i : wanted) {
    const auto k = std::min<std::size_t>(readers - 1, before * readers / total);
    before += cost(i);
    for (const auto& p : files[i]->getOutputFilePaths()) {
      parts[k]->getFileList()[i]->addOutputFilePath(p);
    }
  }
  // extract() does it for the archive it is called on: left there, the paths would be
  // written again, or twice, by the next extraction of this archive
  for (const auto& file : files) {
    file->clearOutputFilePaths();
  }

  log::debug("extracting {} files ({} MB) with {} readers of the archive",
             wanted.size(), bytes / (1024 * 1024), readers);

  QProgressDialog* progress = silent ? nullptr : new QProgressDialog(m_ParentWidget);
  ON_BLOCK_EXIT([=]() {
    if (progress == nullptr) {
      return;
    }
    progress->cancel();
    progress->hide();
    progress->deleteLater();
  });
  if (progress != nullptr) {
    progress->setWindowFlags(progress->windowFlags() &
                             (~Qt::WindowContextHelpButtonHint));
    if (!title.isEmpty()) {
      progress->setWindowTitle(title);
    }
    progress->setWindowModality(Qt::WindowModal);
    progress->setFixedSize(600, 100);
    progress->setAutoReset(false);
  }

  std::mutex mutex;
  QString errorMessage, currentFileName;
  std::array<std::atomic<int>, maxReaders> percent{};
  std::atomic<std::size_t> finished{0};

  // Archive::cancel() may only be called while extract() runs, as it uses an object
  // that extract() creates and deletes: each reader cancels itself, from its own
  // callbacks
  std::atomic<bool> cancelled{false};
  auto cancelAll = [&] {
    cancelled = true;
  };

  // at most one wake-up of the loop every 30 ms: one per file filled the event queue
  QElapsedTimer clock;
  clock.start();
  std::atomic<qint64> lastWake{-1000};
  auto wake = [&](bool always) {
    const qint64 now = clock.elapsed();
    qint64 last      = lastWake.load();
    if (always || (now - last >= 30 && lastWake.compare_exchange_strong(last, now))) {
      emit progressUpdate();
    }
  };

  QEventLoop loop;
  connect(this, &InstallationManager::progressUpdate, &loop, &QEventLoop::wakeUp,
          Qt::QueuedConnection);
  if (progress != nullptr) {
    connect(progress, &QProgressDialog::canceled, [&] {
      cancelAll();
    });
  }

  std::vector<std::thread> threads;
  std::array<bool, maxReaders> ok{};
  std::array<bool, maxReaders> skipped{};
  for (std::size_t k = 0; k < readers; ++k) {
    threads.emplace_back([&, k] {
      Archive::ProgressCallback onProgress = [&, k](auto type, uint64_t current,
                                                    uint64_t total) {
        if (cancelled) {
          parts[k]->cancel();
        }
        if (type == Archive::ProgressType::EXTRACTION && total != 0) {
          percent[k] = static_cast<int>(100 * current / total);
          wake(false);
        }
      };
      Archive::FileChangeCallback onFile = [&, k](auto type, std::wstring const& file) {
        if (cancelled) {
          parts[k]->cancel();
        }
        if (type == Archive::FileChangeType::EXTRACTION_START) {
          {
            std::scoped_lock guard(mutex);
            currentFileName = QString::fromStdWString(file);
          }
          wake(false);
        }
      };
      Archive::ErrorCallback onError = [&](std::wstring const& message) {
        {
          std::scoped_lock guard(mutex);
          errorMessage = QString::fromStdWString(message);
        }
        cancelAll();
      };

      skipped[k] = cancelled;
      ok[k] = !skipped[k] && parts[k]->extract(extractPath.toStdWString(), onProgress,
                                               onFile, onError);
      if (!ok[k]) {
        cancelAll();
      }
      ++finished;
      wake(true);
    });
  }

  if (progress != nullptr) {
    progress->setModal(true);
    progress->show();
  }

  while (finished < readers) {
    if (progress == nullptr) {
      // the window keeps painting; clicks and keys wait, as no one should act in the
      // middle of an installer
      loop.processEvents(QEventLoop::ExcludeUserInputEvents |
                         QEventLoop::WaitForMoreEvents);
      continue;
    }
    loop.processEvents(QEventLoop::AllEvents | QEventLoop::WaitForMoreEvents);

    int total = 0;
    for (const auto& p : percent) {
      total += p;
    }
    QString name;
    {
      std::scoped_lock guard(mutex);
      name = currentFileName;
    }

    // the lock is not held here: a modal QProgressDialog::setValue() processes the
    // events, and the readers wait for the lock at every file
    if (total / static_cast<int>(readers) != progress->value()) {
      progress->setValue(total / static_cast<int>(readers));
    }
    if (name != progress->labelText()) {
      progress->setLabelText(name);
    }
  }

  for (auto& t : threads) {
    t.join();
  }
  if (progress != nullptr) {
    progress->hide();
  }

  if (std::all_of(ok.begin(), ok.begin() + readers, [](bool b) {
        return b;
      })) {
    return true;
  }

  if (!errorMessage.isEmpty()) {
    throw MyException(tr("Extraction failed: %1").arg(errorMessage));
  }
  for (std::size_t k = 0; k < readers; ++k) {
    if (!ok[k] && !skipped[k] &&
        parts[k]->getLastError() != Archive::Error::ERROR_EXTRACT_CANCELLED) {
      throw MyException(
          tr("Extraction failed: %1").arg(static_cast<int>(parts[k]->getLastError())));
    }
  }

  m_ParallelCancelled = true;
  return false;
}

bool InstallationManager::extractFiles(QString extractPath, QString title,
                                       bool showFilenames, bool silent)
{
  TimeThis tt("InstallationManager::extractFiles");
  m_ParallelCancelled = false;

  // Callback for errors:
  QString errorMessage;
  auto errorCallback = [&errorMessage, this](std::wstring const& message) {
    m_ArchiveHandler->cancel();
    errorMessage = QString::fromStdWString(message);
  };

  // many small files or a large zip, extracted by several readers at once
  if (const auto r = extractInParallel(extractPath, title, silent)) {
    return *r;
  }

  // The future that will hold the result:
  QFuture<bool> future;

  if (silent) {
    future = QtConcurrent::run([&]() -> bool {
      return m_ArchiveHandler->extract(extractPath.toStdWString(), nullptr, nullptr,
                                       errorCallback);
    });
    // waitForFinished() lets the pool run a task not yet started on the waiting
    // thread, so the whole extraction ran on the UI thread (11 s held for a large
    // FOMOD). The window now keeps painting meanwhile; clicks and keys wait, as no
    // one should act in the middle of an installer.
    if (!future.isFinished()) {
      QFutureWatcher<bool> watcher;
      QEventLoop loop;
      connect(&watcher, &QFutureWatcher<bool>::finished, &loop, &QEventLoop::quit);
      watcher.setFuture(future);
      if (!future.isFinished()) {
        loop.exec(QEventLoop::ExcludeUserInputEvents);
      }
    }
    future.waitForFinished();
  } else {
    QProgressDialog* installationProgress = new QProgressDialog(m_ParentWidget);
    ON_BLOCK_EXIT([=]() {
      installationProgress->cancel();
      installationProgress->hide();
      installationProgress->deleteLater();
    });
    installationProgress->setWindowFlags(installationProgress->windowFlags() &
                                         (~Qt::WindowContextHelpButtonHint));
    if (!title.isEmpty()) {
      installationProgress->setWindowTitle(title);
    }
    installationProgress->setWindowModality(Qt::WindowModal);
    installationProgress->setFixedSize(600, 100);

    // Turn off auto-reset otherwize the progress dialog is reset before the end. This
    // is kind of annoying because updateProgress consider percentage of progression
    // through the archive (pack), while we are waiting for extracting archive entries,
    // so the percentage of in updateProgress is not really related to the percentage of
    // files extracted...
    installationProgress->setAutoReset(false);

    // Note: Using a loop with a progressUpdate() that only wake-up the loop. The
    // event-loop will be used in a loop and not via exec() because connecting to
    // QProgressDialog::setValue and using .exec() creates huge recursion that leads to
    // stack-overflow. See https://bugreports.qt.io/browse/QTBUG-10561
    QEventLoop loop;
    connect(this, &InstallationManager::progressUpdate, &loop, &QEventLoop::wakeUp,
            Qt::QueuedConnection);

    // Cancelling progress only cancel the extraction, we do not force exiting the
    // event-loop:
    connect(installationProgress, &QProgressDialog::canceled, [this]() {
      m_ArchiveHandler->cancel();
    });

    std::mutex mutex;
    int currentProgress = 0;
    QString currentFileName;

    // at most one wake-up of the loop every 30 ms, as with several readers: one for
    // each block and file kept the UI thread busy for the whole extraction
    QElapsedTimer clock;
    clock.start();
    std::atomic<qint64> lastWake{-1000};
    auto wake = [&] {
      const qint64 now = clock.elapsed();
      qint64 last      = lastWake.load();
      if (now - last >= 30 && lastWake.compare_exchange_strong(last, now)) {
        emit progressUpdate();
      }
    };

    // The callbacks:
    auto progressCallback = [&wake, &currentProgress, &mutex](
                                auto progressType, uint64_t current, uint64_t total) {
      if (progressType == Archive::ProgressType::EXTRACTION && total != 0) {
        {
          std::scoped_lock guard(mutex);
          currentProgress = static_cast<int>(100 * current / total);
        }
        wake();
      }
    };
    Archive::FileChangeCallback fileChangeCallback =
        [&wake, &currentFileName, &mutex](auto changeType, std::wstring const& file) {
          if (changeType == Archive::FileChangeType::EXTRACTION_START) {
            {
              std::scoped_lock guard(mutex);
              currentFileName = QString::fromStdWString(file);
            }
            wake();
          }
        };

    // unpack only the files we need for the installer
    QFutureWatcher<bool> futureWatcher;
    connect(&futureWatcher, &QFutureWatcher<bool>::finished, &loop, &QEventLoop::wakeUp,
            Qt::QueuedConnection);
    futureWatcher.setFuture(QtConcurrent::run([&]() -> bool {
      return m_ArchiveHandler->extract(extractPath.toStdWString(), progressCallback,
                                       showFilenames ? fileChangeCallback : nullptr,
                                       errorCallback);
    }));

    installationProgress->setModal(true);
    installationProgress->show();

    while (!futureWatcher.isFinished()) {
      loop.processEvents(QEventLoop::AllEvents | QEventLoop::WaitForMoreEvents);
      int percent;
      QString name;
      {
        std::scoped_lock guard(mutex);
        percent = currentProgress;
        name    = currentFileName;
      }

      // the lock is not held here: a modal QProgressDialog::setValue() processes the
      // events, and the extraction waits for the lock at every file
      if (percent != installationProgress->value()) {
        installationProgress->setValue(percent);
      }
      if (name != installationProgress->labelText()) {
        installationProgress->setLabelText(name);
      }
    }

    installationProgress->hide();

    future = futureWatcher.future();
  }

  // Check the result:
  if (!future.result()) {
    if (m_ArchiveHandler->getLastError() == Archive::Error::ERROR_EXTRACT_CANCELLED) {
      if (!errorMessage.isEmpty()) {
        throw MyException(tr("Extraction failed: %1").arg(errorMessage));
      } else {
        return false;
      }
    } else {
      throw MyException(tr("Extraction failed: %1")
                            .arg(static_cast<int>(m_ArchiveHandler->getLastError())));
    }
  }

  return true;
}

QString InstallationManager::extractFile(std::shared_ptr<const FileTreeEntry> entry,
                                         bool silent)
{
  QStringList result = this->extractFiles({entry}, silent);
  return result.isEmpty() ? QString() : result[0];
}

QStringList InstallationManager::extractFiles(
    std::vector<std::shared_ptr<const FileTreeEntry>> const& entries, bool silent)
{
  // Remove the directory since mapToArchive would add them:
  std::vector<std::shared_ptr<const FileTreeEntry>> files;
  std::copy_if(entries.begin(), entries.end(), std::back_inserter(files),
               [](auto const& entry) {
                 return entry->isFile();
               });

  // Update the archive:
  ArchiveFileTree::mapToArchive(*m_ArchiveHandler, files);

  // Retrieve the file path:
  QStringList result;

  for (auto& entry : files) {
    auto path = entry->path();
    result.append(QDir::tempPath().append("/").append(path));
    m_TempFilesToDelete.insert(path);
  }

  if (!extractFiles(QDir::tempPath(), tr("Extracting files"), false, silent)) {
    return QStringList();
  }

  return result;
}

QString
InstallationManager::createFile(std::shared_ptr<const MOBase::FileTreeEntry> entry)
{
  // Use QTemporaryFile to create the temporary file with the given template:
  QTemporaryFile tempFile(
      QDir::cleanPath(QDir::tempPath() + QDir::separator() + "mo2-install"));

  // Turn-off autoRemove otherwise the file is deleted when destructor is called:
  tempFile.setAutoRemove(false);

  // Open/Close the file so that installer can use it properly:
  if (!tempFile.open()) {
    return QString();
  }
  tempFile.close();

  // fileName() returns the full path since we provide a full path in the constructor:
  const QString absPath = tempFile.fileName();

  m_CreatedFiles[entry] = absPath;
  m_TempFilesToDelete.insert(QDir::temp().relativeFilePath(absPath));

  // Returns the path with native separators:
  return QDir::toNativeSeparators(absPath);
}

void InstallationManager::cleanCreatedFiles(
    std::shared_ptr<const MOBase::IFileTree> fileTree)
{
  // We simply have to check if all the entries have fileTree as a parent:
  for (auto it = std::begin(m_CreatedFiles); it != std::end(m_CreatedFiles);) {

    // Find the parent - Could this be in FileTreeEntry?
    bool found = false;
    {
      auto parent = it->first->parent();
      while (parent && !found) {
        if (parent == fileTree) {
          found = true;
        } else {
          parent = parent->parent();
        }
      }
    }

    // If the parent was not found, we remove the entry, otherwize we move to the next
    // one:
    if (!found) {
      it = m_CreatedFiles.erase(it);
    } else {
      ++it;
    }
  }
}

IPluginInstaller::EInstallResult
InstallationManager::installArchive(GuessedValue<QString>& modName,
                                    const QString& archiveName, int modId)
{
  // in earlier versions the modName was copied here and the copy passed to install. I
  // don't know why I did this and it causes a problem if this is called by the bundle
  // installer and the bundled installer adds additional names that then end up being
  // used, because the caller will then not have the right name.
  return install(archiveName, modName, modId).result();
}

QString InstallationManager::generateBackupName(const QString& directoryName) const
{
  QString backupName = directoryName + "_backup";
  if (QDir(backupName).exists()) {
    int idx      = 2;
    QString temp = backupName + QString::number(idx);
    while (QDir(temp).exists()) {
      ++idx;
      temp = backupName + QString::number(idx);
    }
    backupName = temp;
  }
  return backupName;
}

namespace
{
// Deletes a mod folder permanently without holding the UI: the folder is renamed out of
// the mods folder at once, into a "mo2-deleting" folder next to it on the same volume,
// then deleted on another thread. A shell delete of a large mod took seconds on the UI
// thread. Folders left there by an MO2 that exited meanwhile are deleted with the
// next one. Returns false when the rename fails; the caller then deletes as before.
bool deleteFolderInBackground(const QString& folder)
{
  const QDir modsParent = QFileInfo(QFileInfo(folder).absolutePath()).dir();
  const QString trash   = modsParent.absoluteFilePath("mo2-deleting");
  if (!QDir().mkpath(trash)) {
    return false;
  }
  const QString target = trash + "/" +
                         QString("%1-%2")
                             .arg(QDateTime::currentMSecsSinceEpoch())
                             .arg(QFileInfo(folder).fileName());
  if (!MoveFileExW(QDir::toNativeSeparators(folder).toStdWString().c_str(),
                   QDir::toNativeSeparators(target).toStdWString().c_str(), 0)) {
    log::warn("could not move '{}' out of the mods folder ({}), deleting it in place",
              folder, GetLastError());
    return false;
  }
  log::debug("deleting the replaced '{}' in the background", folder);

  std::thread([trash]() {
    // one at a time: two threads would delete the same folders
    static std::mutex deleting;
    std::scoped_lock guard(deleting);

    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    QStringList pending;
    for (const QFileInfo& entry :
         QDir(trash).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
      pending.append(entry.absoluteFilePath());
    }
    if (!pending.isEmpty() && !shellDelete(pending, false, nullptr)) {
      log::warn("could not delete everything in '{}' ({})", trash, GetLastError());
    }
    QDir().rmdir(trash);
    if (SUCCEEDED(com)) {
      CoUninitialize();
    }
  }).detach();
  return true;
}
}  // namespace

InstallationResult InstallationManager::testOverwrite(GuessedValue<QString>& modName)
{
  QString targetDirectory =
      QDir::fromNativeSeparators(m_ModsDirectory + "\\" + modName);

  // this is only returned on success
  InstallationResult result{IPluginInstaller::RESULT_SUCCESS};

  while (QDir(targetDirectory).exists()) {
    Settings& settings(Settings::instance());

    const bool backup = settings.keepBackupOnInstall();
    QueryOverwriteDialog overwriteDialog(m_ParentWidget,
                                         backup ? QueryOverwriteDialog::BACKUP_YES
                                                : QueryOverwriteDialog::BACKUP_NO);

    if (overwriteDialog.exec()) {
      settings.setKeepBackupOnInstall(overwriteDialog.backup());

      if (overwriteDialog.backup()) {
        QString backupDirectory = generateBackupName(targetDirectory);
        if (!copyInBackground(targetDirectory, backupDirectory, m_ParentWidget)) {
          reportError(tr("Failed to create backup"));
          return {IPluginInstaller::RESULT_FAILED};
        }
      }

      result.m_merged   = overwriteDialog.action() == QueryOverwriteDialog::ACT_MERGE;
      result.m_replaced = overwriteDialog.action() == QueryOverwriteDialog::ACT_REPLACE;
      result.m_backup   = overwriteDialog.backup();

      if (overwriteDialog.action() == QueryOverwriteDialog::ACT_RENAME) {
        bool ok      = false;
        QString name = QInputDialog::getText(m_ParentWidget, tr("Mod Name"), tr("Name"),
                                             QLineEdit::Normal, modName, &ok);
        if (ok && !name.isEmpty()) {
          modName.update(name, GUESS_USER);
          if (!ensureValidModName(modName)) {
            return {IPluginInstaller::RESULT_FAILED};
          }
          targetDirectory = QDir::fromNativeSeparators(m_ModsDirectory) + "/" + modName;
        }
      } else if (overwriteDialog.action() == QueryOverwriteDialog::ACT_REPLACE) {
        unsigned int idx = ModInfo::getIndex(modName);
        if (idx != UINT_MAX) {
          auto modInfo = ModInfo::getByIndex(idx);
          // mark the old install files as uninstalled, merged ones included
          emit modReplaced(modInfo->name(), modInfo->installationFiles(),
                           ModInfo::nexusFileList(modInfo->installedFiles()));
        }
        // save original settings like categories. Because it makes sense
        QString metaFilename = targetDirectory + "/meta.ini";
        QFile settingsFile(metaFilename);
        QByteArray originalSettings;
        if (settingsFile.open(QIODevice::ReadOnly)) {
          originalSettings = settingsFile.readAll();
          settingsFile.close();
        }

        // remove the directory with all content, then recreate it empty
        if (!deleteFolderInBackground(targetDirectory)) {
          shellDelete(QStringList(targetDirectory));
        }
        if (!QDir().mkdir(targetDirectory)) {
          // windows may keep the directory around for a moment, preventing its
          // re-creation. Not sure if this still happens with shellDelete
          Sleep(100);
          QDir().mkdir(targetDirectory);
        }
        // restore the saved settings
        if (settingsFile.open(QIODevice::WriteOnly)) {
          settingsFile.write(originalSettings);
          settingsFile.close();
        } else {
          log::error("failed to restore original settings: {}", metaFilename);
        }
        return result;
      } else if (overwriteDialog.action() == QueryOverwriteDialog::ACT_MERGE) {
        return result;
      } else /* if (overwriteDialog.action() == QueryOverwriteDialog::ACT_NONE) */
      {
        return {IPluginInstaller::RESULT_CANCELED};
      }
    } else {
      return {IPluginInstaller::RESULT_CANCELED};
    }
  }

  QDir().mkdir(targetDirectory);

  return result;
}

bool InstallationManager::ensureValidModName(GuessedValue<QString>& name) const
{
  while (name->isEmpty()) {
    bool ok;
    name.update(
        QInputDialog::getText(
            m_ParentWidget, tr("Invalid name"),
            tr("The name you entered is invalid, please enter a different one."),
            QLineEdit::Normal, "", &ok),
        GUESS_USER);
    if (!ok) {
      return false;
    }
  }
  return true;
}

InstallationResult InstallationManager::doInstall(GuessedValue<QString>& modName,
                                                  QString gameName, int modID,
                                                  const QString& version,
                                                  const QString& newestVersion,
                                                  int categoryID, int fileCategoryID,
                                                  const QString& repository)
{
  if (!ensureValidModName(modName)) {
    return {IPluginInstaller::RESULT_FAILED};
  }

  // determine target directory
  InstallationResult result = testOverwrite(modName);
  if (!result) {
    return result;
  }

  // installed into an existing mod with "Merge": the mod keeps its installed Nexus
  // files and its highest version, and the archive gets added to the ones it came from.
  // This was never set (always false), so a merge cleared the installed files like a
  // new install.
  const bool merge = result.merged();

  result.m_name = modName;

  QString targetDirectory       = QDir(m_ModsDirectory + "/" + modName).canonicalPath();
  QString targetDirectoryNative = QDir::toNativeSeparators(targetDirectory);

  log::debug("installing to \"{}\"", targetDirectoryNative);
  if (!extractFiles(targetDirectory, "", true, false)) {
    return {IPluginInstaller::RESULT_CANCELED};
  }

  // Copy the created files:
  for (auto& p : m_CreatedFiles) {
    QString destPath =
        QDir::cleanPath(targetDirectory + QDir::separator() + p.first->path());
    log::debug("Moving {} to {}.", p.second, destPath);

    // We need to remove the path if it exists:
    if (QFile::exists(destPath)) {
      QFile::remove(destPath);
    }

    QDir dir = QFileInfo(destPath).absoluteDir();
    if (!dir.exists()) {
      dir.mkpath(".");
    }

    QFile::copy(p.second, destPath);
  }

  QSettings settingsFile(targetDirectory + "/meta.ini", QSettings::IniFormat);

  // overwrite settings only if they are actually are available or haven't been set
  // before
  if ((gameName != "") || !settingsFile.contains("gameName")) {
    settingsFile.setValue("gameName", gameName);
  }
  if ((modID != 0) || !settingsFile.contains("modid")) {
    settingsFile.setValue("modid", modID);
  }
  if (!settingsFile.contains("version") ||
      (!version.isEmpty() &&
       (!merge || (VersionInfo(version) >=
                   VersionInfo(settingsFile.value("version").toString()))))) {
    settingsFile.setValue("version", version);
  }
  if (!newestVersion.isEmpty() || !settingsFile.contains("newestVersion")) {
    settingsFile.setValue("newestVersion", newestVersion);
  }
  // issue #51 used to overwrite the manually set categories
  if (!settingsFile.contains("category")) {
    settingsFile.setValue("category", QString::number(categoryID));
  }
  settingsFile.setValue("nexusFileStatus", fileCategoryID);

  // A merge installs one more archive into the mod: the archives it was installed from
  // before are kept in mergedInstallationFiles, so that removing or replacing the mod
  // marks them all uninstalled, not only the last one. A new install starts the list
  // over.
  {
    QStringList merged = settingsFile.value("mergedInstallationFiles").toStringList();
    if (merge) {
      const QString previous = settingsFile.value("installationFile").toString();
      if (!previous.isEmpty() && !merged.contains(previous, Qt::CaseInsensitive)) {
        merged.append(previous);
      }
      merged.removeIf([&](const QString& file) {
        return file.compare(m_CurrentFile, Qt::CaseInsensitive) == 0;
      });
    } else {
      merged.clear();
    }
    if (merged.isEmpty()) {
      settingsFile.remove("mergedInstallationFiles");
    } else {
      settingsFile.setValue("mergedInstallationFiles", merged);
    }
  }
  settingsFile.setValue("installationFile", m_CurrentFile);
  settingsFile.setValue("repository", repository);

  if (!merge) {
    // this does not clear the list we have in memory but the mod is going to have to be
    // re-read anyway btw.: installedFiles were written with beginWriteArray but we can
    // still clear it with beginGroup. nice
    settingsFile.beginGroup("installedFiles");
    settingsFile.remove("");
    settingsFile.endGroup();
  }

  return result;
}

bool InstallationManager::wasCancelled() const
{
  return m_ParallelCancelled ||
         m_ArchiveHandler->getLastError() == Archive::Error::ERROR_EXTRACT_CANCELLED;
}

bool InstallationManager::isRunning() const
{
  return m_IsRunning;
}

void InstallationManager::postInstallCleanup()
{
  // Clear the list of created files:
  m_CreatedFiles.clear();

  // Close the archive:
  m_ArchiveHandler->close();

  // directories we may want to remove. sorted from longest to shortest to ensure we
  // remove subdirectories first.
  auto longestFirst = [](const QString& LHS, const QString& RHS) -> bool {
    if (LHS.size() != RHS.size())
      return LHS.size() > RHS.size();
    else
      return LHS < RHS;
  };

  std::set<QString, std::function<bool(const QString&, const QString&)>>
      directoriesToRemove(longestFirst);

  // clean up temp files
  // TODO: this doesn't yet remove directories. Also, the files may be left there if
  // this point isn't reached
  for (const QString& tempFile : m_TempFilesToDelete) {
    QFileInfo fileInfo(QDir::tempPath() + "/" + tempFile);
    if (fileInfo.exists()) {
      if (!fileInfo.isReadable() || !fileInfo.isWritable()) {
        QFile::setPermissions(fileInfo.absoluteFilePath(),
                              QFile::ReadOther | QFile::WriteOther);
      }
      if (!QFile::remove(fileInfo.absoluteFilePath())) {
        log::warn("Unable to delete {}", fileInfo.absoluteFilePath());
      }
    }
    directoriesToRemove.insert(fileInfo.absolutePath());
  }

  m_TempFilesToDelete.clear();

  // try to delete each directory we had temporary files in. the call fails for
  // non-empty directories which is ok
  for (const QString& dir : directoriesToRemove) {
    QDir().rmdir(dir);
  }
}

InstallationResult InstallationManager::install(const QString& fileName,
                                                GuessedValue<QString>& modName,
                                                int modID)
{
  m_IsRunning         = true;
  m_ParallelCancelled = false;
  ON_BLOCK_EXIT([this]() {
    m_IsRunning = false;
  });

  QFileInfo fileInfo(fileName);
  if (!getSupportedExtensions().contains(fileInfo.suffix(), Qt::CaseInsensitive)) {
    reportError(tr("File format \"%1\" not supported").arg(fileInfo.suffix()));
    return InstallationResult(IPluginInstaller::RESULT_FAILED);
  }

  modName.setFilter(&fixDirectoryName);

  modName.update(QFileInfo(fileName).completeBaseName(), GUESS_FALLBACK);

  // read out meta information from the download if available
  QString gameName      = "";
  QString version       = "";
  QString newestVersion = "";
  int category          = 0;
  int categoryID        = 0;
  int fileCategoryID    = 1;
  QString repository    = "Nexus";

  QString metaName = fileName + ".meta";
  if (QFile(metaName).exists()) {
    QSettings metaFile(metaName, QSettings::IniFormat);
    gameName = metaFile.value("gameName", "").toString();
    modID    = metaFile.value("modID", 0).toInt();
    QTextDocument doc;
    doc.setHtml(metaFile.value("name", "").toString());
    modName.update(doc.toPlainText(), GUESS_FALLBACK);
    modName.update(metaFile.value("modName", "").toString(), GUESS_META);

    // the name the settings ask for, at GUESS_META so that the name of an installed
    // mod that this download updates (GUESS_PRESET) still wins
    const QString fileTitle   = doc.toPlainText().trimmed();
    const QString modPageName = metaFile.value("modName", "").toString().trimmed();
    const QString wantedName  = Settings::instance().interface().installModName();
    if (wantedName == "file" && !fileTitle.isEmpty()) {
      modName.update(fileTitle, GUESS_META);
    } else if (wantedName == "modfile" && !fileTitle.isEmpty() &&
               !modPageName.isEmpty() &&
               fileTitle.compare(modPageName, Qt::CaseInsensitive) != 0) {
      modName.update(modPageName + " - " + fileTitle, GUESS_META);
    }

    version                    = metaFile.value("version", "").toString();
    newestVersion              = metaFile.value("newestVersion", "").toString();
    category                   = metaFile.value("category", 0).toInt();
    unsigned int categoryIndex = CategoryFactory::instance().resolveNexusID(category);
    if (category != 0 && categoryIndex == 0U &&
        Settings::instance().nexus().categoryMappings()) {
      QMessageBox nexusQuery;
      nexusQuery.setWindowTitle(tr("No category found"));
      nexusQuery.setText(tr(
          "This Nexus category has not yet been mapped. Do you wish to proceed without "
          "setting a category, proceed and disable automatic Nexus mappings, or stop "
          "and configure your category mappings?"));
      QPushButton* proceedButton =
          nexusQuery.addButton(tr("&Proceed"), QMessageBox::YesRole);
      QPushButton* disableButton =
          nexusQuery.addButton(tr("&Disable"), QMessageBox::AcceptRole);
      QPushButton* stopButton =
          nexusQuery.addButton(tr("&Stop && Configure"), QMessageBox::DestructiveRole);
      nexusQuery.exec();
      if (nexusQuery.clickedButton() == disableButton) {
        Settings::instance().nexus().setCategoryMappings(false);
      } else if (nexusQuery.clickedButton() == stopButton) {
        return MOBase::IPluginInstaller::RESULT_CATEGORYREQUESTED;
      }
    } else {
      categoryID = CategoryFactory::instance().getCategoryID(categoryIndex);
    }
    repository     = metaFile.value("repository", "").toString();
    fileCategoryID = metaFile.value("fileCategory", 1).toInt();
  }

  if (version.isEmpty()) {
    QDateTime lastMod = fileInfo.lastModified();
    version           = "d" + lastMod.toString("yyyy.M.d");
  }

  {  // guess the mod name and mod if from the file name if there was no meta
     // information
    QString guessedModName;
    int guessedModID = modID;
    NexusInterface::interpretNexusFileName(QFileInfo(fileName).fileName(),
                                           guessedModName, guessedModID, false);
    if ((modID == 0) && (guessedModID != -1)) {
      modID = guessedModID;
    } else if (modID != guessedModID) {
      log::debug("passed mod id: {}, guessed id: {}", modID, guessedModID);
    }

    modName.update(guessedModName, GUESS_GOOD);
  }

  m_CurrentFile = fileInfo.absoluteFilePath();
  if (fileInfo.dir() == QDir(m_DownloadsDirectory)) {
    m_CurrentFile = fileInfo.fileName();
  }
  log::debug("using mod name \"{}\" (id {}) -> {}", QString(modName), modID,
             m_CurrentFile);

  // If there's an archive already open, close it. This happens with the bundle
  // installer when it uncompresses a split archive, then finds it has a real archive
  // to deal with.
  m_ArchiveHandler->close();

  // open the archive and construct the directory tree the installers work on

  m_ArchivePath = fileName;
  bool archiveOpen =
      m_ArchiveHandler->open(fileName.toStdWString(), [this]() -> std::wstring {
        m_Password = QString();

        // Note: If we are not in the Qt event thread, we cannot use queryPassword()
        // directly, so we emit passwordRequested() that is connected to
        // queryPassword(). The connection is made using Qt::BlockingQueuedConnection,
        // so the emit "call" is actually blocking. We cannot use emit if we are in the
        // even thread, otherwize we have a deadlock.
        if (QThread::currentThread() != QApplication::instance()->thread()) {
          emit passwordRequested();
        } else {
          queryPassword();
        }
        return m_Password.toStdWString();
      });
  if (!archiveOpen) {
    log::debug("integrated archiver can't open {}: {} ({})", fileName,
               getErrorString(m_ArchiveHandler->getLastError()),
               m_ArchiveHandler->getLastError());
  }
  ON_BLOCK_EXIT(std::bind(&InstallationManager::postInstallCleanup, this));

  std::shared_ptr<IFileTree> filesTree =
      archiveOpen ? ArchiveFileTree::makeTree(*m_ArchiveHandler) : nullptr;

  auto installers = m_PluginContainer->plugins<IPluginInstaller>();

  std::sort(installers.begin(), installers.end(),
            [](IPluginInstaller* lhs, IPluginInstaller* rhs) {
              return lhs->priority() > rhs->priority();
            });

  InstallationResult installResult(IPluginInstaller::RESULT_NOTATTEMPTED);

  for (IPluginInstaller* installer : installers) {
    // don't use inactive installers (installer can't be null here but vc static code
    // analysis thinks it could)
    if ((installer == nullptr) || !m_PluginContainer->isEnabled(installer)) {
      continue;
    }

    // try only manual installers if that was requested
    if (installResult.result() == IPluginInstaller::RESULT_MANUALREQUESTED) {
      if (!installer->isManualInstaller()) {
        continue;
      }
    } else if (installResult.result() != IPluginInstaller::RESULT_NOTATTEMPTED) {
      break;
    }

    try {
      {  // simple case
        IPluginInstallerSimple* installerSimple =
            dynamic_cast<IPluginInstallerSimple*>(installer);
        if ((installerSimple != nullptr) && (filesTree != nullptr) &&
            (installer->isArchiveSupported(filesTree))) {
          installResult.m_result =
              installerSimple->install(modName, filesTree, version, modID);
          if (installResult) {

            // Downcast to an actual ArchiveFileTree and map to the archive. Test if
            // the tree is still an ArchiveFileTree, otherwize it means the installer
            // did some bad stuff.
            ArchiveFileTree* p = dynamic_cast<ArchiveFileTree*>(filesTree.get());
            if (p == nullptr) {
              throw IncompatibilityException(
                  tr("Invalid file tree returned by plugin."));
            }

            // Detach the file tree (this ensure the parent is null and call to path()
            // stops at this root):
            p->detach();

            // readmes, licenses and documentation folders are not extracted
            if (Settings::instance().interface().skipPointlessFiles()) {
              const QStringList skipped = pointlessfiles::prune(
                  filesTree, pointlessfiles::current(
                                 Settings::instance().interface().pointlessPatterns()));
              if (!skipped.isEmpty()) {
                log::info("not installing {} file(s) no game reads: {}", skipped.size(),
                          skipped.join(", "));
              }
            }

            p->mapToArchive(*m_ArchiveHandler);

            // Clean the created files:
            cleanCreatedFiles(filesTree);

            // the simple installer only prepares the installation, the rest
            // works the same for all installers
            installResult = doInstall(modName, gameName, modID, version, newestVersion,
                                      categoryID, fileCategoryID, repository);
          }
        }
      }

      if (installResult.result() != IPluginInstaller::RESULT_CANCELED) {  // custom case
        IPluginInstallerCustom* installerCustom =
            dynamic_cast<IPluginInstallerCustom*>(installer);
        if ((installerCustom != nullptr) &&
            (((filesTree != nullptr) && installer->isArchiveSupported(filesTree)) ||
             ((filesTree == nullptr) &&
              installerCustom->isArchiveSupported(fileName)))) {
          std::set<QString> installerExt = installerCustom->supportedExtensions();
          if (installerExt.find(fileInfo.suffix()) != installerExt.end()) {
            const QDateTime started = QDateTime::currentDateTime();
            installResult.m_result =
                installerCustom->install(modName, gameName, fileName, version, modID);
            unsigned int idx = ModInfo::getIndex(modName);
            if (idx != UINT_MAX) {
              ModInfo::Ptr info = ModInfo::getByIndex(idx);
              info->setRepository(repository);

              // these installers extract the files themselves: the files no game
              // reads are deleted from the mod folder afterwards
              if (installResult.result() == IPluginInstaller::RESULT_SUCCESS &&
                  Settings::instance().interface().skipPointlessFiles()) {
                const QStringList skipped = pointlessfiles::pruneFolder(
                    info->absolutePath(),
                    pointlessfiles::current(
                        Settings::instance().interface().pointlessPatterns()),
                    started);
                if (!skipped.isEmpty()) {
                  log::info("deleted {} file(s) no game reads: {}", skipped.size(),
                            skipped.join(", "));
                }
              }
            }
          }
        }
      }
    } catch (const IncompatibilityException& e) {
      log::error("plugin \"{}\" incompatible: {}", installer->name(), e.what());
    }

    // act upon the installation result. at this point the files have already been
    // extracted to the correct location
    switch (installResult.result()) {
    case IPluginInstaller::RESULT_FAILED: {
      QMessageBox::information(qApp->activeWindow(), tr("Installation failed"),
                               tr("Something went wrong while installing this mod."),
                               QMessageBox::Ok);
      return installResult;
    } break;
    case IPluginInstaller::RESULT_SUCCESS:
    case IPluginInstaller::RESULT_SUCCESSCANCEL: {
      if (filesTree != nullptr) {
        auto iniTweakEntry = filesTree->find("INI Tweaks", FileTreeEntry::DIRECTORY);
        installResult.m_iniTweaks =
            iniTweakEntry != nullptr && !iniTweakEntry->astree()->empty();
      }
      installResult.m_result = IPluginInstaller::RESULT_SUCCESS;
      return installResult;
    } break;
    case IPluginInstaller::RESULT_NOTATTEMPTED:
    case IPluginInstaller::RESULT_MANUALREQUESTED: {
      continue;
    }
    default:
      return installResult;
    }
  }
  if (installResult.result() == IPluginInstaller::RESULT_NOTATTEMPTED) {
    reportError(
        tr("None of the available installer plugins were able to handle that archive.\n"
           "This is likely due to a corrupted or incompatible download or unrecognized "
           "archive format."));
  }

  return installResult;
}

QString InstallationManager::getErrorString(Archive::Error errorCode)
{
  switch (errorCode) {
  case Archive::Error::ERROR_NONE: {
    return tr("no error");
  } break;
  case Archive::Error::ERROR_LIBRARY_NOT_FOUND: {
    return tr("7z.dll not found");
  } break;
  case Archive::Error::ERROR_LIBRARY_INVALID: {
    return tr("7z.dll isn't valid");
  } break;
  case Archive::Error::ERROR_ARCHIVE_NOT_FOUND: {
    return tr("archive not found");
  } break;
  case Archive::Error::ERROR_FAILED_TO_OPEN_ARCHIVE: {
    return tr("failed to open archive");
  } break;
  case Archive::Error::ERROR_INVALID_ARCHIVE_FORMAT: {
    return tr("unsupported archive type");
  } break;
  case Archive::Error::ERROR_LIBRARY_ERROR: {
    return tr("internal library error");
  } break;
  case Archive::Error::ERROR_ARCHIVE_INVALID: {
    return tr("archive invalid");
  } break;
  default: {
    // this probably means the archiver.dll is newer than this
    return tr("unknown archive error");
  } break;
  }
}

QStringList InstallationManager::getSupportedExtensions() const
{
  std::set<QString, CaseInsensitive> supportedExtensions(
      {"zip", "rar", "7z", "fomod", "001"});
  for (auto* installer : m_PluginContainer->plugins<IPluginInstaller>()) {
    if (m_PluginContainer->isEnabled(installer)) {
      if (auto* installerCustom = dynamic_cast<IPluginInstallerCustom*>(installer)) {
        std::set<QString> extensions = installerCustom->supportedExtensions();
        supportedExtensions.insert(extensions.begin(), extensions.end());
      }
    }
  }
  return QStringList(supportedExtensions.begin(), supportedExtensions.end());
}

void InstallationManager::notifyInstallationStart(QString const& archive,
                                                  bool reinstallation,
                                                  ModInfo::Ptr currentMod)
{
  auto& installers = m_PluginContainer->plugins<IPluginInstaller>();
  for (auto* installer : installers) {
    if (m_PluginContainer->isEnabled(installer)) {
      installer->onInstallationStart(archive, reinstallation, currentMod.get());
    }
  }
}

void InstallationManager::notifyInstallationEnd(const InstallationResult& result,
                                                ModInfo::Ptr newMod)
{
  auto& installers = m_PluginContainer->plugins<IPluginInstaller>();
  for (auto* installer : installers) {
    if (m_PluginContainer->isEnabled(installer)) {
      installer->onInstallationEnd(result.result(), newMod.get());
    }
  }
}
