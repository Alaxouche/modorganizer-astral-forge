#ifndef MODORGANIZER_BACKGROUNDMODE_INCLUDED
#define MODORGANIZER_BACKGROUNDMODE_INCLUDED

#include <QObject>

// Leaves the computer to the game: while a program runs in the VFS and MO2 is not the
// active window, its memory is the first Windows takes back and its threads run on the
// efficient cores or at a low clock. Undone as soon as the window is used again or the
// program ends. Without effect where the system has no such calls (Wine, Windows 8).
class BackgroundMode : public QObject
{
public:
  explicit BackgroundMode(QObject* parent = nullptr);

  // to call from time to time with whether a program runs in the VFS
  void update(bool programRuns);

  // to call before a program is started, which could inherit from this process
  void leave();

  bool active() const { return m_active; }

private:
  void enter();

  bool m_active = false;
  int m_quiet   = 0;
};

#endif
