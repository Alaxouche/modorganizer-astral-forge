#ifndef MODORGANIZER_MOMULTIPROCESS_INCLUDED
#define MODORGANIZER_MOMULTIPROCESS_INCLUDED

#include <QLocalServer>
#include <QObject>
#include <QSharedMemory>
#include <QThread>

/**
 * receives the messages of ephemeral processes on its own thread, so they are not

 * * lost while the UI thread is busy for longer than the time a sender waits
 **/
class MOMultiProcessServer : public QObject
{
  Q_OBJECT

public:
  explicit MOMultiProcessServer(const QString& key);

public slots:
  void listen();

signals:
  void messageReceived(const QString& message);

private slots:
  void receiveMessage();

private:
  QString m_Key;
  QLocalServer* m_Server;
};

/**
 * used to ensure only a single process of Mod Organizer is started and to
 * allow
 * ephemeral processes to send messages to the primary (visible) one.
 * This way, other
 * processes can start a download in the primary one
 **/
class MOMultiProcess : public QObject
{
  Q_OBJECT

public:
  // `allowMultiple`: if another process is running, run this one
  // disconnected from the shared memory
  explicit MOMultiProcess(bool allowMultiple, QObject* parent = 0);
  ~MOMultiProcess();

  /**
   * @return true if this process's job is to forward data to the primary
   *
   * process through shared memory
   **/
  bool ephemeral() const { return m_Ephemeral; }

  // returns true if this is not the primary process, but was allowed because
  // of the AllowMultiple flag
  //
  bool secondary() const { return !m_Ephemeral && !m_OwnsSM; }

  /**
   * send a message to the primary process. This can be used to transmit download
   * urls
   *
   * @param message message to send
   **/
  void sendMessage(const QString& message);

  /**
   * a short id of this installation (the folder of ModOrganizer.exe), so
   * Mod
   * Organizers installed in different folders, such as one per game, do
   * not share
   * the primary process key nor the VFS instance name
   **/
  static QString installationId();

  /**
   * a Mod Organizer of another folder registered for the game of this nxm link
   * (in nxmhandler.ini or downloadhandler.ini) and running gets the link: the
   * handler started this one because it was registered first, but the user
   * expects the one already open. Returns true if the link was sent.
   **/
  static bool forwardToOtherInstallation(const QString& nxmLink);

  /**
   * puts this installation before the other Mod Organizers registered for the
   * game in the lists of nxmhandler, which gives a link to the first one: called
   * when the window is used, so that links go to the last Mod Organizer used even
   * when the first one registered is an official build, which does not pass them on
   **/
  static void preferThisInstallation(const QString& gameShortName);

signals:

  /**
   * @brief emitted when an ephemeral process has sent a message (to us)
   *
   *
   * @param message the message we received
   **/
  void messageSent(const QString& message);

private:
  bool m_Ephemeral;
  bool m_OwnsSM;
  QSharedMemory m_SharedMem;
  QThread m_ServerThread;
};

#endif  // MODORGANIZER_MOMULTIPROCESS_INCLUDED
