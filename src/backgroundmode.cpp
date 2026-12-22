#include "backgroundmode.h"
#include <QGuiApplication>
#include <log.h>

#include <Windows.h>
#include <array>

using namespace MOBase;

namespace
{

// calls of update() with a program running and MO2 not in use before it goes quiet: the
// first seconds of a launch still have work to do
constexpr int QuietCalls = 40;

using SetProcessInformationFunction = BOOL(WINAPI*)(HANDLE, PROCESS_INFORMATION_CLASS,
                                                    LPVOID, DWORD);

bool setInformation(PROCESS_INFORMATION_CLASS what, void* data, DWORD size)
{
  static const auto set =
      reinterpret_cast<SetProcessInformationFunction>(reinterpret_cast<void*>(
          GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetProcessInformation")));
  return set != nullptr && set(GetCurrentProcess(), what, data, size);
}

bool setQuiet(bool quiet)
{
  MEMORY_PRIORITY_INFORMATION memory{};
  memory.MemoryPriority = quiet ? MEMORY_PRIORITY_VERY_LOW : MEMORY_PRIORITY_NORMAL;
  const bool a = setInformation(ProcessMemoryPriority, &memory, sizeof(memory));

  // a mask of 0 gives the choice back to Windows
  PROCESS_POWER_THROTTLING_STATE power{};
  power.Version     = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
  power.ControlMask = quiet ? PROCESS_POWER_THROTTLING_EXECUTION_SPEED : 0;
  power.StateMask   = power.ControlMask;
  const bool b      = setInformation(ProcessPowerThrottling, &power, sizeof(power));

  return a || b;
}

// whether a window of MO2 is the one in front; Qt keeps the application active when its
// window was activated behind the one of another program
bool isInFront()
{
  DWORD process = 0;
  GetWindowThreadProcessId(GetForegroundWindow(), &process);
  return process == GetCurrentProcessId();
}

}  // namespace

BackgroundMode::BackgroundMode(QObject* parent) : QObject(parent)
{
  connect(qGuiApp, &QGuiApplication::applicationStateChanged, this,
          [this](Qt::ApplicationState state) {
            if (state == Qt::ApplicationActive) {
              leave();
            }
          });
}

void BackgroundMode::update(bool programRuns)
{
  if (!programRuns || isInFront()) {
    leave();
  } else if (!m_active && ++m_quiet >= QuietCalls) {
    enter();
  }
}

void BackgroundMode::enter()
{
  m_active = true;
  if (!setQuiet(true)) {
    return;
  }

  // the freed blocks the heaps keep, after the refresh and the VFS build
  std::array<HANDLE, 64> heaps{};
  const DWORD count = GetProcessHeaps(static_cast<DWORD>(heaps.size()), heaps.data());
  for (DWORD i = 0; i < count && i < heaps.size(); ++i) {
    HeapCompact(heaps[i], 0);
  }
  log::debug("a program runs, Mod Organizer leaves it the memory and the processor");
}

void BackgroundMode::leave()
{
  m_quiet = 0;
  if (m_active) {
    m_active = false;
    setQuiet(false);
  }
}
