#include "multiprocess.h"
#include "utility.h"
#include <QApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QLocalSocket>
#include <QMap>
#include <QProcess>
#include <QProcessEnvironment>
#include <QSettings>
#include <QUrl>
#include <algorithm>
#include <iterator>
#include <mutex>
#include <optional>
#include <vector>

#include <log.h>
#include <report.h>
#include <tlhelp32.h>

static const char s_Key[]  = "mo-43d1a3ad-eeb0-4818-97c9-eda5216c29b5";
static const int s_Timeout = 5000;

using MOBase::reportError;

static QString normalisedDir(const QString& dir)
{
  return QDir::toNativeSeparators(QDir::cleanPath(dir)).toLower();
}

static QString installationIdOf(const QString& dir)
{
  return QString::fromLatin1(
      QCryptographicHash::hash(normalisedDir(dir).toUtf8(), QCryptographicHash::Sha1)
          .toHex()
          .left(16));
}

QString MOMultiProcess::installationId()
{
  static const QString id = installationIdOf(QCoreApplication::applicationDirPath());
  return id;
}

static QString primaryKey()
{
  return QString::fromLatin1(s_Key) + "-" + MOMultiProcess::installationId();
}

// sends `message` to the primary process listening on `key`; false if nobody listens
static bool sendTo(const QString& key, const QString& message)
{
  QLocalSocket socket;
  socket.connectToServer(key, QIODevice::WriteOnly);
  if (!socket.waitForConnected(s_Timeout)) {
    return false;
  }
  socket.write(message.toUtf8());
  const bool written = socket.waitForBytesWritten(s_Timeout) || !socket.bytesToWrite();
  socket.disconnectFromServer();
  if (socket.state() != QLocalSocket::UnconnectedState) {
    socket.waitForDisconnected();
  }
  return written;
}

// folders of the running ModOrganizer.exe processes, normalised
static QStringList runningInstallations()
{
  QStringList dirs;
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) {
    return dirs;
  }
  PROCESSENTRY32W entry = {};
  entry.dwSize          = sizeof(entry);
  for (BOOL ok = Process32FirstW(snapshot, &entry); ok;
       ok      = Process32NextW(snapshot, &entry)) {
    if (_wcsicmp(entry.szExeFile, L"ModOrganizer.exe") != 0 ||
        entry.th32ProcessID == GetCurrentProcessId()) {
      continue;
    }
    HANDLE process =
        OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID);
    if (process == nullptr) {
      continue;
    }
    wchar_t path[MAX_PATH * 4];
    DWORD size = static_cast<DWORD>(std::size(path));
    if (QueryFullProcessImageNameW(process, 0, path, &size)) {
      dirs.append(
          normalisedDir(QFileInfo(QString::fromWCharArray(path, size)).absolutePath()));
    }
    CloseHandle(process);
  }
  CloseHandle(snapshot);
  return dirs;
}

// an entry of the lists of nxmhandler, with every value it has
using Handler = QMap<QString, QVariant>;

// the names a game has in these lists, from its Nexus domain or its short name; the
// lists have the short names, as in nxmhandler
static QStringList handlerNames(const QString& game)
{
  static const std::pair<const char*, const char*> nexusToShort[] = {
      {"skyrimspecialedition", "skyrimse"},
      {"enderalspecialedition", "enderalse"},
      {"newvegas", "falloutnv"}};
  QStringList names = {game};
  for (const auto& [nexus, shortName] : nexusToShort) {
    if (game == QLatin1String(nexus)) {
      names.append(QString::fromLatin1(shortName));
    }
  }
  return names;
}

// the lists that exist: downloadhandler.ini of 2.5.3, nxmhandler.ini of 2.5.2
static QStringList handlerLists()
{
  const QString appData = qEnvironmentVariable("LOCALAPPDATA");
  QStringList files;
  if (!appData.isEmpty()) {
    for (const char* name : {"downloadhandler.ini", "nxmhandler.ini"}) {
      const QString file =
          QDir(appData).filePath("ModOrganizer/" + QString::fromLatin1(name));
      if (QFileInfo::exists(file)) {
        files.append(file);
      }
    }
  }
  return files;
}

static std::vector<Handler> readHandlers(const QSettings& list)
{
  std::vector<Handler> handlers;
  const int count = list.value("handlers/size", 0).toInt();
  for (int i = 1; i <= count; ++i) {
    Handler handler;
    for (const char* key : {"games", "schema", "executable", "arguments"}) {
      const QVariant value =
          list.value(QString("handlers/%1/%2").arg(i).arg(QLatin1String(key)));
      if (value.isValid()) {
        handler[QString::fromLatin1(key)] = value;
      }
    }
    handlers.push_back(handler);
  }
  return handlers;
}

static void writeHandlers(QSettings& list, const std::vector<Handler>& handlers)
{
  list.remove("handlers");
  list.beginWriteArray("handlers", static_cast<int>(handlers.size()));
  for (int i = 0; i < static_cast<int>(handlers.size()); ++i) {
    list.setArrayIndex(i);
    for (auto it = handlers[i].begin(); it != handlers[i].end(); ++it) {
      list.setValue(it.key(), it.value());
    }
  }
  list.endArray();
  list.sync();
}

static QString handlerDir(const Handler& handler)
{
  return normalisedDir(
      QFileInfo(handler.value("executable").toString()).absolutePath());
}

static bool isModOrganizerFor(const Handler& handler, const QStringList& names)
{
  const QFileInfo exe(handler.value("executable").toString());
  if (exe.fileName().compare("ModOrganizer.exe", Qt::CaseInsensitive) != 0) {
    return false;
  }
  const QVariant value    = handler.value("games");
  const QStringList games = value.typeId() == QMetaType::QStringList
                                ? value.toStringList()
                                : value.toString().split(',', Qt::SkipEmptyParts);
  return std::any_of(games.begin(), games.end(), [&](const QString& g) {
    return names.contains(g.trimmed().toLower());
  });
}

// starts the Mod Organizer of `dir` with the link, without the dlls folder of this
// one that MOApplication put in PATH
static bool startWithLink(const QString& dir, const QString& nxmLink)
{
  const QString dlls = normalisedDir(QCoreApplication::applicationDirPath() + "/dlls");
  auto environment   = QProcessEnvironment::systemEnvironment();
  QStringList path   = environment.value("PATH").split(';');
  path.removeIf([&](const QString& p) {
    return !p.isEmpty() && normalisedDir(p) == dlls;
  });
  environment.insert("PATH", path.join(';'));

  QProcess process;
  process.setProgram(QDir(dir).filePath("ModOrganizer.exe"));
  process.setArguments({nxmLink});
  process.setWorkingDirectory(dir);
  process.setProcessEnvironment(environment);
  return process.startDetached();
}

bool MOMultiProcess::forwardToOtherInstallation(const QString& nxmLink)
{
  // nxm://<game>/mods/...: the Nexus domain, or the short name for most games
  const QString game = QUrl(nxmLink).host().toLower();
  if (game.isEmpty()) {
    return false;
  }
  const QStringList names = handlerNames(game);

  const QStringList running = runningInstallations();
  if (running.isEmpty()) {
    return false;
  }

  // registered Mod Organizers of other folders for that game, in the order of the
  // handler lists: the last one used first, see preferThisInstallation()
  const QString self = normalisedDir(QCoreApplication::applicationDirPath());
  QStringList candidates;
  for (const QString& file : handlerLists()) {
    const QSettings list(file, QSettings::IniFormat);
    for (const Handler& handler : readHandlers(list)) {
      if (!isModOrganizerFor(handler, names)) {
        continue;
      }
      const QString dir = handlerDir(handler);
      if (dir != self && running.contains(dir) && !candidates.contains(dir)) {
        candidates.append(dir);
      }
    }
  }

  for (const QString& dir : candidates) {
    if (sendTo(QString::fromLatin1(s_Key) + "-" + installationIdOf(dir), nxmLink)) {
      MOBase::log::info("nxm link sent to the Mod Organizer open in {}", dir);
      return true;
    }
  }

  // an official build listens on the old key, shared by every folder: its own exe
  // knows how to reach it, and closes once the link is sent
  for (const QString& dir : candidates) {
    if (startWithLink(dir, nxmLink)) {
      MOBase::log::info("nxm link given to the exe of the Mod Organizer open in {}",
                        dir);
      return true;
    }
  }
  return false;
}

void MOMultiProcess::preferThisInstallation(const QString& gameShortName)
{
  // one at a time: this runs on pool threads
  static std::mutex mutex;
  const std::scoped_lock lock(mutex);

  const QString exe = QDir::toNativeSeparators(QCoreApplication::applicationFilePath());
  const QString self      = normalisedDir(QCoreApplication::applicationDirPath());
  const QStringList names = handlerNames(gameShortName.toLower());

  for (const QString& file : handlerLists()) {
    QSettings list(file, QSettings::IniFormat);
    if (list.status() != QSettings::NoError ||
        list.value("noregister", false).toBool()) {
      continue;
    }
    std::vector<Handler> handlers = readHandlers(list);
    bool changed                  = false;

    // the links of each protocol are looked up on their own ("modl" since 2.5.3)
    for (const QString& schema : {QStringLiteral("nxm"), QStringLiteral("modl")}) {
      // the places of the Mod Organizers of this game: only these are exchanged, so
      // another program (Vortex) or another game keeps its place
      std::vector<std::size_t> places;
      std::optional<std::size_t> mine;
      for (std::size_t i = 0; i < handlers.size(); ++i) {
        if (handlers[i].value("schema", "nxm").toString() == schema &&
            isModOrganizerFor(handlers[i], names)) {
          if (!mine && handlerDir(handlers[i]) == self) {
            mine = places.size();
          }
          places.push_back(i);
        }
      }
      if (places.empty()) {
        continue;
      }
      if (!mine) {
        // the list of the other version of nxmhandler, which only the Mod Organizers
        // of that version register in; "modl" links need arguments only they know
        if (schema == "nxm") {
          Handler added       = handlers[places.front()];
          added["games"]      = gameShortName.toLower();
          added["executable"] = exe;
          added["arguments"]  = QString();
          handlers.insert(handlers.begin() + places.front(), added);
          changed = true;
        }
        continue;
      }
      for (std::size_t i = *mine; i > 0; --i) {
        std::swap(handlers[places[i]], handlers[places[i - 1]]);
        changed = true;
      }
    }

    if (changed) {
      writeHandlers(list, handlers);
      MOBase::log::debug("nxm links for {} go to this Mod Organizer first in {}",
                         gameShortName, file);
    }
  }
}

MOMultiProcess::MOMultiProcess(bool allowMultiple, QObject* parent)
    : QObject(parent), m_Ephemeral(false), m_OwnsSM(false)
{
  m_SharedMem.setKey(primaryKey());

  if (!m_SharedMem.create(1)) {
    if (m_SharedMem.error() == QSharedMemory::AlreadyExists) {
      if (!allowMultiple) {
        m_SharedMem.attach();
        m_Ephemeral = true;
      }
    }

    if ((m_SharedMem.error() != QSharedMemory::NoError) &&
        (m_SharedMem.error() != QSharedMemory::AlreadyExists)) {
      throw MOBase::MyException(tr("SHM error: %1").arg(m_SharedMem.errorString()));
    }
  } else {
    m_OwnsSM = true;
  }

  if (m_OwnsSM) {
    auto* server = new MOMultiProcessServer(primaryKey());
    server->moveToThread(&m_ServerThread);
    connect(&m_ServerThread, &QThread::finished, server, &QObject::deleteLater);
    connect(server, &MOMultiProcessServer::messageReceived, this,
            &MOMultiProcess::messageSent, Qt::QueuedConnection);

    m_ServerThread.setObjectName("multiprocess server");
    m_ServerThread.start();

    // listening when the constructor returns, as before
    QMetaObject::invokeMethod(server, &MOMultiProcessServer::listen,
                              Qt::BlockingQueuedConnection);
  }
}

MOMultiProcess::~MOMultiProcess()
{
  m_ServerThread.quit();
  m_ServerThread.wait();
}

void MOMultiProcess::sendMessage(const QString& message)
{
  if (m_OwnsSM) {
    // nobody there to receive the message
    return;
  }
  QLocalSocket socket(this);

  bool connected = false;
  for (int i = 0; i < 2 && !connected; ++i) {
    if (i > 0) {
      Sleep(250);
    }

    // other process may be just starting up
    socket.connectToServer(primaryKey(), QIODevice::WriteOnly);
    connected = socket.waitForConnected(s_Timeout);
  }

  if (!connected) {
    reportError(
        tr("failed to connect to running process: %1").arg(socket.errorString()));
    return;
  }

  socket.write(message.toUtf8());
  if (!socket.waitForBytesWritten(s_Timeout)) {
    if (socket.bytesToWrite()) {
      reportError(tr("failed to communicate with running process: %1")
                      .arg(socket.errorString()));
    }
  }

  socket.disconnectFromServer();
  socket.waitForDisconnected();
}

MOMultiProcessServer::MOMultiProcessServer(const QString& key)
    : m_Key(key), m_Server(nullptr)
{}

void MOMultiProcessServer::listen()
{
  m_Server = new QLocalServer(this);
  connect(m_Server, &QLocalServer::newConnection, this,
          &MOMultiProcessServer::receiveMessage);

  // has to be called before listen
  m_Server->setSocketOptions(QLocalServer::WorldAccessOption);
  if (!m_Server->listen(m_Key)) {
    MOBase::log::error("failed to listen for other processes: {}",
                       m_Server->errorString());
  }
}

void MOMultiProcessServer::receiveMessage()
{
  QLocalSocket* socket = m_Server->nextPendingConnection();
  if (!socket) {
    return;
  }

  connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);

  if (!socket->waitForReadyRead(s_Timeout)) {
    // check if there are bytes available; if so, it probably means the data was
    // already received by the time waitForReadyRead() was called and the
    // connection has been closed
    const auto av = socket->bytesAvailable();

    if (av <= 0) {
      const QString error = socket->errorString();
      MOBase::log::error("failed to receive data from secondary process: {}", error);

      // this is not the UI thread
      QMetaObject::invokeMethod(qApp, [error] {
        reportError(QObject::tr("failed to receive data from secondary process: %1")
                        .arg(error));
      });

      socket->disconnectFromServer();
      return;
    }
  }

  QString message = QString::fromUtf8(socket->readAll().constData());
  emit messageReceived(message);
  socket->disconnectFromServer();
}
