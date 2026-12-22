#pragma once

#include <ntdll_declarations.h>

#include <cstdint>
#include <string>

// Listings of the directories of the virtual file system.
//
// A listing of a virtual directory holds the entries of the real directory the caller
// opened, then the entries the tree maps into it from elsewhere, each name once. The
// whole listing is made on the first query of a handle, reading each source directory
// once, and is then handed out from memory over the following queries. Listings are
// also kept for the next handles of the same directory while the process has changed no
// file, the tree of the instance has not changed and USVFS_DIRCACHE_TTL_MS (30 s by
// default, 0 turns this off) has not passed.
namespace usvfs::listing
{

// the path a directory handle was opened with, when its listing may be virtual
void rememberSearchPath(HANDLE handle, const std::wstring& path);
bool searchPath(HANDLE handle, std::wstring& path);

// A handle that may change files: its opening and its closing make kept listings stale.
// created: opening it made a file or a directory. mayMove: a file can be renamed or
// deleted through it. Only these change which paths the disk has; a program that
// writes into an existing log all the time leaves the missing paths known.
void noteWritableHandle(HANDLE handle, bool created, bool mayMove);

// a file or a directory was created, removed or renamed by this process
void noteChange();

// something else that listings show was changed (attributes)
void noteContentChange();

// Notes the change before and after the call it is around: what another thread works
// out from the disk during the call is not kept as if it came after it.
class ChangeScope
{
public:
  ChangeScope() { noteChange(); }
  ~ChangeScope() { noteChange(); }
  ChangeScope(const ChangeScope&)            = delete;
  ChangeScope& operator=(const ChangeScope&) = delete;
};

// everything kept for a handle that is being closed
void forgetHandle(HANDLE handle);

// The next part of a listing this handle has begun, without looking its path up again.
// Returns false when it has begun none.
bool queryNext(HANDLE fileHandle, PIO_STATUS_BLOCK ioStatusBlock, PVOID fileInformation,
               ULONG length, FILE_INFORMATION_CLASS fileInformationClass,
               bool returnSingleEntry, NTSTATUS& result);

// Answers a directory query on a handle whose path is dirPath (as the caller opened
// it). Returns false when the query is not one this can answer (an asynchronous query,
// an information class without file names); the caller then handles it.
bool query(HANDLE fileHandle, const std::wstring& dirPath, bool hasSearchPath,
           PIO_STATUS_BLOCK ioStatusBlock, PVOID fileInformation, ULONG length,
           FILE_INFORMATION_CLASS fileInformationClass, bool returnSingleEntry,
           PUNICODE_STRING fileName, bool restartScan, NTSTATUS& result);

}  // namespace usvfs::listing
