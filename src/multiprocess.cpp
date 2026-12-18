#include "multiprocess.h"
#include "utility.h"
#include <QApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QLocalSocket>
#include <QSettings>
#include <QUrl>
#include <iterator>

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

bool MOMultiProcess::forwardToOtherInstallation(const QString& nxmLink)
{
  // nxm://<game>/mods/...: the Nexus domain, or the short name for most games
  const QString game = QUrl(nxmLink).host().toLower();
  if (game.isEmpty()) {
    return false;
  }
  // the handlers list the short names of the games, as nxmhandler does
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

  const QStringList running = runningInstallations();
  if (running.isEmpty()) {
    return false;
  }

  // registered Mod Organizers of other folders for that game, in the order of the
  // handler lists (downloadhandler.ini of 2.5.3, nxmhandler.ini of 2.5.2)
  const QString self = normalisedDir(QCoreApplication::applicationDirPath());
  const QString base =
      QDir(qEnvironmentVariable("LOCALAPPDATA")).filePath("ModOrganizer");
  QStringList candidates;
  for (const char* file : {"downloadhandler.ini", "nxmhandler.ini"}) {
    QSettings handlers(QDir(base).filePath(QString::fromLatin1(file)),
                       QSettings::IniFormat);
    const int count = handlers.beginReadArray("handlers");
    for (int i = 0; i < count; ++i) {
      handlers.setArrayIndex(i);
      const QVariant value = handlers.value("games");
      QStringList games    = value.typeId() == QMetaType::QStringList
                                 ? value.toStringList()
                                 : value.toString().split(',', Qt::SkipEmptyParts);
      bool forGame         = false;
      for (const QString& g : games) {
        forGame = forGame || names.contains(g.trimmed().toLower());
      }
      const QFileInfo exe(handlers.value("executable").toString());
      if (!forGame ||
          exe.fileName().compare("ModOrganizer.exe", Qt::CaseInsensitive) != 0) {
        continue;
      }
      const QString dir = normalisedDir(exe.absolutePath());
      if (dir != self && running.contains(dir) && !candidates.contains(dir)) {
        candidates.append(dir);
      }
    }
    handlers.endArray();
  }

  // only builds with a primary key per folder can be told apart: an official one
  // listens on the old key shared by every folder, which may be another game's
  for (const QString& dir : candidates) {
    if (sendTo(QString::fromLatin1(s_Key) + "-" + installationIdOf(dir), nxmLink)) {
      MOBase::log::info("nxm link sent to the Mod Organizer open in {}", dir);
      return true;
    }
  }
  return false;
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
