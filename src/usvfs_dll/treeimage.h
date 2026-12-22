#pragma once

#include <windows.h>

namespace usvfs
{

class HookContext;

// The tree in a file. Everything in the shared memory block of a tree refers to the rest
// of it by offsets, for it is mapped at another address in each process: a copy of the
// block, put in a new block of the same size, is the same tree. Loading one takes a
// fraction of the time that linking the files again does.
//
// A file is only taken back by the very DLL that wrote it (the layout of the nodes is
// the one of its build), and with the id it was written with, which tells the caller
// what the tree was made from.
namespace treeimage
{

  constexpr size_t IdSize = 16;

  // Writes both trees. Nothing may change them meanwhile: no process of the VFS runs, or
  // the links are not published yet, and the caller links nothing. Stops, and leaves no
  // file, when *cancel is set. The file appears under its name once complete.
  bool save(HookContext& context, const wchar_t* file, const BYTE (&id)[IdSize],
            const volatile LONG* cancel);

  // Replaces the links by those of a file, in new blocks that are published as those
  // linked after a clear are. The links stay as they were when it fails.
  bool load(HookContext& context, const wchar_t* file, const BYTE (&id)[IdSize]);

}  // namespace treeimage

}  // namespace usvfs
