/*
Userspace Virtual Filesystem

Copyright (C) 2015 Sebastian Herbord. All rights reserved.

This file is part of usvfs.

usvfs is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

usvfs is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with usvfs. If not, see <http://www.gnu.org/licenses/>.
*/
#pragma once

#include "dllimport.h"
#include "usvfsparameters.h"

/*
 * Virtual operations:
 *   - link file
 *   - link directory (empty)
 *   - link directory (static)
 *   - link directory (dynamic)
 *   - delete file
 *   - delete directory
 * Maybe:
 *   - rename/move (= copy + delete)
 *   - copy-on-write semantics (changes to files are done in a separate copy of the
 * file, the original is kept on disc but hidden)
 */

static const unsigned int LINKFLAG_FAILIFEXISTS =
    0x00000001;  // if set, linking fails in case of an error
static const unsigned int LINKFLAG_MONITORCHANGES =
    0x00000002;  // if set, changes to the source directory after the link operation
                 // will be updated in the virtual fs. only relevant in static
                 // link directory operations
static const unsigned int LINKFLAG_CREATETARGET =
    0x00000004;  // if set, file creation (including move or copy) operations to
                 // destination will be redirected to the source. Only one createtarget
                 // can be set for a destination folder so this flag will replace
                 // the previous create target.
                 // If there different create-target have been set for an element and
                 // one of its ancestors, the inner-most create-target is used
static const unsigned int LINKFLAG_RECURSIVE =
    0x00000008;  // if set, directories are linked recursively
static const unsigned int LINKFLAG_FAILIFSKIPPED =
    0x00000010;  // if set, linking fails if the file or directory is skipped
                 // files or directories are skipped depending on whats been added to
                 // the skip file suffixes or skip directories list in
                 // the sharedparameters class, those lists are checked during virtual
                 // linking

extern "C"
{

  /**
   * removes all virtual mappings
   */
  DLLEXPORT void WINAPI usvfsClearVirtualMappings();

  /**
   * Makes the mappings linked since the last clear the ones that processes started from
   * now on see. A clear while the tree may be in use starts a new tree in a new block
   * and leaves the old one to the processes that run; that new tree is published by
   * usvfsCreateProcessHooked, or by this call. Nothing happens when there is no new
   * tree. A caller can look this export up to know that clearing and linking leave the
   * running processes alone, and so can be done at any time.
   */
  DLLEXPORT void WINAPI usvfsPublishMappings();

  /**
   * Writes the current links to a file, for usvfsLoadMappings. Nothing may change them
   * meanwhile: call it when no process of the VFS runs, and link nothing until it
   * returns. id tells what they were made from, 16 bytes of the caller's choice. When
   * cancel is given, it is looked at every few milliseconds, and the call stops when it
   * is not 0. FALSE when the file was not written, any file of that name being left as
   * it was then.
   */
  DLLEXPORT BOOL WINAPI usvfsSaveMappings(LPCWSTR file, const BYTE* id,
                                          const volatile LONG* cancel);

  /**
   * Replaces the links by those of a file usvfsSaveMappings wrote with the same id. As
   * for links made after a clear, processes see them once they are published. The caller
   * checks that the files on the disk are still those that were linked. FALSE when the
   * file is not one of this build of the DLL and this id, or is damaged: link again
   * after a clear then.
   */
  DLLEXPORT BOOL WINAPI usvfsLoadMappings(LPCWSTR file, const BYTE* id);

  /**
   * Starts a new list of the files the processes of the VFS open through it to read:
   * the files the VFS rerouted, in the order they were first opened, each once.
   * Processes started from now on note them; processes already running note them only
   * when an earlier call made the list before they started. Empties the list: call it
   * when no process of the VFS runs. FALSE when there is no VFS or the list could not
   * be made.
   */
  DLLEXPORT BOOL WINAPI usvfsTraceStart();

  /**
   * Writes the files noted since the last usvfsTraceStart to a file, one full path per
   * line in UTF-8. Returns the number of paths written, 0 when there were none or the
   * file could not be written.
   */
  DLLEXPORT size_t WINAPI usvfsTraceSave(LPCWSTR file);

  /**
   * link a file virtually
   * @note: the directory the destination file resides in has to exist - at least
   * virtually.
   */
  DLLEXPORT BOOL WINAPI usvfsVirtualLinkFile(LPCWSTR source, LPCWSTR destination,
                                             unsigned int flags);

  /**
   * link a directory virtually. This static variant recursively links all files
   * individually, change notifications are used to update the information.
   * @param failIfExists if true, this call fails if the destination directory exists
   * (virtually or physically)
   */
  DLLEXPORT BOOL WINAPI usvfsVirtualLinkDirectoryStatic(LPCWSTR source,
                                                        LPCWSTR destination,
                                                        unsigned int flags);

  /**
   * link a directory virtually as usvfsVirtualLinkDirectoryStatic does, from a listing
   * of its content that the caller made instead of reading the disk again: a caller
   * that walked the directory already saves the second walk. The tree is the same.
   * @param listing every file and directory below source, relative to it, each ended
   *   with a null character and the whole ended with an empty one; a directory ends
   *   with a backslash ("textures\\", "textures\\a.dds"), and comes before what it
   *   holds. The skipped suffixes and directories apply as in
   *   usvfsVirtualLinkDirectoryStatic. Without LINKFLAG_RECURSIVE or a listing, this is
   *   usvfsVirtualLinkDirectoryStatic.
   */
  DLLEXPORT BOOL WINAPI usvfsVirtualLinkDirectoryListing(LPCWSTR source,
                                                         LPCWSTR destination,
                                                         unsigned int flags,
                                                         LPCWSTR listing);

  /**
   * what one directory gives to a virtual directory: its path, the flags its link was
   * made with, and what it holds itself, without the content of its subdirectories.
   * Each name ends with a null character and the list with an empty name; the name of
   * a directory ends with a backslash.
   */
  typedef struct usvfsDirectorySource
  {
    LPCWSTR path;
    unsigned int flags;
    LPCWSTR listing;
  } usvfsDirectorySource;

  /**
   * Makes a virtual directory what linking these sources one after the other would
   * make it, without linking anything else again: entries no source has are removed
   * with all they hold, others are added or given their new source. Only the directory
   * itself and the entries directly in it are looked at. For a directory that is new
   * in it, call this again with that directory; parents come first.
   *
   * The sources are all those of the directory, in the order they are linked, and no
   * other link may lead into it. The tree is changed where it is: call it when no
   * process of the VFS runs, or while usvfsMappingsUnpublished() is TRUE.
   *
   * FALSE when the result would depend on more than that, a name that is a file in a
   * source and a directory in another for example, or when the directory is not in the
   * VFS. The tree can then be partly changed: clear it and link everything again.
   */
  DLLEXPORT BOOL WINAPI usvfsVirtualRelinkDirectory(LPCWSTR destination,
                                                    const usvfsDirectorySource* sources,
                                                    size_t count);

  /**
   * Forgets that the files below a source directory are seen through the VFS, once
   * usvfsVirtualRelinkDirectory was called for what it was linked to without it.
   */
  DLLEXPORT BOOL WINAPI usvfsVirtualForgetSource(LPCWSTR source);

  /**
   * TRUE when the current links were made since the last clear and not published yet:
   * no other process sees them, and changing them disturbs none
   */
  DLLEXPORT BOOL WINAPI usvfsMappingsUnpublished();

  /**
   * make room in the tree, before linking, for entries more files and directories
   * whose full source paths take chars characters in all. The tree lives in a shared
   * memory block that is otherwise doubled, and copied, each time it is full while
   * links are added; this makes one block of the size needed instead. Nothing else
   * changes: a wrong estimate only means more doublings, or memory left unused.
   */
  DLLEXPORT BOOL WINAPI usvfsVirtualLinkReserve(size_t entries, size_t chars);

  /**
   * the size of the shared memory block that holds the tree, and how much of it is
   * free
   */
  DLLEXPORT BOOL WINAPI usvfsGetTreeMemory(size_t* size, size_t* freeBytes);

  /**
   * connect to a virtual filesystem as a controller, without hooking the calling
   * process. Please note that you can only be connected to one vfs, so this will
   * silently disconnect from a previous vfs.
   */
  DLLEXPORT BOOL WINAPI usvfsConnectVFS(const usvfsParameters* p);

  /**
   * @brief create a new VFS. This is similar to ConnectVFS except it guarantees
   *   the vfs is reset before use.
   */
  DLLEXPORT BOOL WINAPI usvfsCreateVFS(const usvfsParameters* p);

  /**
   * disconnect from a virtual filesystem. This removes hooks if necessary
   */
  DLLEXPORT void WINAPI usvfsDisconnectVFS();

  DLLEXPORT void WINAPI usvfsGetCurrentVFSName(char* buffer, size_t size);

  /**
   * retrieve a list of all processes connected to the vfs
   */
  DLLEXPORT BOOL WINAPI usvfsGetVFSProcessList(size_t* count, LPDWORD processIDs);

  // retrieve a list of all processes connected to the vfs, stores an array
  // of `count` elements in `*buffer`
  //
  // if this returns TRUE and `count` is not 0, the caller must release the buffer
  // with `free(*buffer)`
  //
  // return values:
  //   - ERROR_INVALID_PARAMETERS:  either `count` or `buffer` is NULL
  //   - ERROR_TOO_MANY_OPEN_FILES: there seems to be way too many usvfs processes
  //                                running, probably some internal error
  //   - ERROR_NOT_ENOUGH_MEMORY:   malloc() failed
  //
  DLLEXPORT BOOL WINAPI usvfsGetVFSProcessList2(size_t* count, DWORD** buffer);

  /**
   * spawn a new process that can see the virtual file system. The signature is
   * identical to CreateProcess
   */
  DLLEXPORT BOOL WINAPI usvfsCreateProcessHooked(
      LPCWSTR lpApplicationName, LPWSTR lpCommandLine,
      LPSECURITY_ATTRIBUTES lpProcessAttributes,
      LPSECURITY_ATTRIBUTES lpThreadAttributes, BOOL bInheritHandles,
      DWORD dwCreationFlags, LPVOID lpEnvironment, LPCWSTR lpCurrentDirectory,
      LPSTARTUPINFOW lpStartupInfo, LPPROCESS_INFORMATION lpProcessInformation);

  /**
   * retrieve a single log message.
   * FIXME There is currently no way to unblock from the caller side
   * FIXME retrieves log messages from all instances, the logging queue is not separated
   */
  DLLEXPORT bool WINAPI usvfsGetLogMessages(LPSTR buffer, size_t size,
                                            bool blocking = false);

  /**
   * retrieves a readable representation of the vfs tree
   * @param buffer the buffer to write to. this may be null if you only want to
   * determine the required buffer size
   * @param size   pointer to a variable that contains the buffer. After the call
   *               this value will have been updated to contain the required size,
   *               even if this is bigger than the buffer size
   */
  DLLEXPORT BOOL WINAPI usvfsCreateVFSDump(LPSTR buffer, size_t* size);

  /**
   * adds an executable to the blacklist so it doesn't get exposed to the virtual
   * file system
   * @param executableName  name of the executable
   */
  DLLEXPORT VOID WINAPI usvfsBlacklistExecutable(LPCWSTR executableName);

  /**
   * clears the executable blacklist
   */
  DLLEXPORT VOID WINAPI usvfsClearExecutableBlacklist();

  /**
   * adds a file suffix to a list to skip during file linking
   * .txt and some_file.txt are both valid file suffixes,
   * not to be confused with file extensions
   * @param fileSuffix  a valid file suffix
   */
  DLLEXPORT VOID WINAPI usvfsAddSkipFileSuffix(LPCWSTR fileSuffix);

  /**
   * clears the file suffix skip-list
   */
  DLLEXPORT VOID WINAPI usvfsClearSkipFileSuffixes();

  /**
   * adds a directory name that will be skipped during directory linking.
   * Not a path. Any directory matching the name will be skipped,
   * regardless of it's path, for example if .git is added,
   * any sub-path or root-path containing a .git directory
   * will have the .git directory skipped during directory linking
   * @param directory  name of the directory
   */
  DLLEXPORT VOID WINAPI usvfsAddSkipDirectory(LPCWSTR directory);

  /**
   * clears the directory skip-list
   */
  DLLEXPORT VOID WINAPI usvfsClearSkipDirectories();

  /**
   * adds a library to be force loaded when the given process is injected
   * @param
   */
  DLLEXPORT VOID WINAPI usvfsForceLoadLibrary(LPCWSTR processName, LPCWSTR libraryPath);

  /**
   * clears all previous calls to ForceLoadLibrary
   */
  DLLEXPORT VOID WINAPI usvfsClearLibraryForceLoads();

  /**
   * print debugging info about the vfs. The format is currently not fixed and may
   * change between usvfs versions
   */
  DLLEXPORT VOID WINAPI usvfsPrintDebugInfo();

  // #if defined(UNITTEST) || defined(_WINDLL)
  DLLEXPORT void WINAPI usvfsInitLogging(bool toLocal = false);
  // #endif

  /**
   * used internally to initialize a process at startup-time as a "slave". Don't call
   * directly
   */
  DLLEXPORT void __cdecl InitHooks(LPVOID userData, size_t userDataSize);

  // the instance and shm names are not updated
  //
  DLLEXPORT void WINAPI usvfsUpdateParameters(usvfsParameters* p);

  DLLEXPORT int WINAPI usvfsCreateMiniDump(PEXCEPTION_POINTERS exceptionPtrs,
                                           CrashDumpsType type,
                                           const wchar_t* dumpPath);

  DLLEXPORT const char* WINAPI usvfsVersionString();
}
