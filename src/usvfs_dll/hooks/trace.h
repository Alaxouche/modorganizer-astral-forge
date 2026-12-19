#pragma once

#include <windows.h>

#include <dllimport.h>

#include <cstddef>

// The files the processes of an instance open through the VFS, in the order they first
// open them.
//
// The controller makes a block named after the instance (start) before it starts a
// program; the processes of the instance that find the block note there each file the
// VFS rerouted that they open to read, once per file. The controller writes the list to
// a file once the program ended (save), and can read those files ahead of the next
// launch so the program finds them in memory. A process that finds no block notes
// nothing: the controller asked for no list.
namespace usvfs::trace
{

// Maps the block of the instance when there is one (called once by the hook context).
void attach(const char* instanceName);

// An open the VFS rerouted that succeeded: the NT path ("\??\C:\...") of the file the
// process opened, the access it asked for, the disposition the disk got and the open
// options. Opens of directories and opens that do not read are left out.
void noteOpen(const wchar_t* ntPath, size_t length, ACCESS_MASK access,
              ULONG disposition, ULONG options);

// Controller: makes the block when there is none and empties it. False when it could
// not be made.
DLLEXPORT bool start(const char* instanceName);

// Controller: writes the paths noted since the last start to a file, one per line in
// UTF-8, the first opened first, each once. The number of paths written; 0 when there
// were none or the file could not be written.
// (start and save are exported for the tests; programs call usvfsTraceStart and
// usvfsTraceSave)
DLLEXPORT size_t save(const wchar_t* file);

}  // namespace usvfs::trace
