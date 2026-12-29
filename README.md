# usvfs, Astral Forge build

A build of [usvfs](https://github.com/ModOrganizer2/usvfs), the virtual file system of
Mod Organizer 2, made faster for very large mod lists and fixed for Wine and Proton. It
starts from the official usvfs 0.5.7.2 (`master` at `57f1ea5`, by Sebastian Herbord and
the ModOrganizer2 team) and only changes what the commits of the `usvfs-astral-forge`
branch of [modorganizer-astral-forge](https://github.com/Alaxouche/modorganizer-astral-forge)
describe.

usvfs is free software under the GNU General Public License, version 3 or later (see
`LICENSE`); so is this build. The source of every binary distributed is that branch at
the commit given in the release notes of its version.

Version string: `0.5.7.2-astral-forge.N`. The DLL keeps the official API, so any MO2 2.5.x
can load it; the MO2 Astral Forge executable also uses the functions it adds.

## What changes

1. **Directory listings made once, from memory.** The official build lists a virtual
   directory one mapped entry at a time: an open of the entry's source directory, a query
   for that one name and a close, with one source per call. The root of a data folder
   that 3,600 mods add to took 5,600 opens on every listing, and the game's script
   extender plugins list it again and again while it starts. A listing is now made whole
   on the first query of a handle, each source directory read once (on threads of the
   process pool when there are many), then handed out from memory. It is kept for the
   next handles of the same directory while the process has changed no file, no process
   of the instance has created, removed or renamed one, the tree of the instance has not
   changed and `USVFS_DIRCACHE_TTL_MS` (30 s by default, `0` turns this off) has not
   passed. The further parts of a listing are handed out without looking the path of the
   directory up again. The threads that help reading the sources are waited for only once
   they run: a program that kept every thread of its pool busy could wait for them
   without end before forge.18.
2. **A shared lock for readers.** The hook context was taken exclusively for reading
   too, so the threads of a game ran their file calls one at a time. Readers now share
   it; closing a handle no longer takes it at all.
3. **Lighter opens.** Opening an existing file no longer asks its attributes through the
   hooked `GetFileAttributesW` first; plain drive-letter paths are looked up in the tree
   without boost path normalisation or a conversion per component; the handle map is
   split in shards and keeps only the handles that need their path; the hook stack of a
   thread is a `thread_local`. A stream opened relative to a file's handle
   (`:Zone.Identifier`, which CopyFile copies with a downloaded file) is passed on as it
   is: the handle already names the real file. Before forge.17, with no path kept for
   that handle, the stream name was taken relative to the current directory, and a
   program started in Data had its copies fail with `ERROR_INVALID_NAME`.
4. **`usvfsVirtualLinkDirectoryListing`**, which links a directory from a listing its
   caller already made (MO2 walks its mods to refresh them) instead of reading the disk
   again. The tree is the same, node for node. **`usvfsVirtualLinkReserve`** sizes the
   shared memory of the tree once before linking, from a count of entries and path
   characters: it was doubled, and the whole tree copied, each time it was full (six
   times for 400,000 entries in 256 MiB), which took a third of the linking.
5. **An INI cache.** `GetPrivateProfileString` makes Windows open, read and scan the
   whole file for every key. The hooks answer from a parsed copy while the file is
   unchanged, as Windows would, and leave anything else to Windows.
   `USVFS_INICACHE=0` turns it off.
6. **Fixes:**
   - source folders of 260 characters or more were read as empty (forward slashes after
     a `\\?\` prefix);
   - the files of a mod directory that MO2 leaves out of the tree (`.mohidden`) showed
     in listings of that directory;
   - under Wine, `NtQueryObject` gave rerouted handles a `\Device\` name that Wine's
     `GetFinalPathNameByHandleW` rejects (Streamline could not find its plugins), and
     8.3 names were made up through `GetShortPathNameW`, which is slow there. Virtual
     entries carry no 8.3 name on any system: the name was the alias of the source
     directory;
   - every thread that went through a hook leaked an Event handle when it ended (the
     barrier's per-thread state was a `boost::thread_specific_ptr`, which Boost tore
     down by closing a handle through a hook, which made it again): 2,000 short threads
     left 2,000 handles. The state is now a plain thread-local pointer freed on
     `DLL_THREAD_DETACH`;
   - a path that reaches the VFS through an 8.3 alias of one of its folders
     (`C:\GAMES~1\Skyrim\Data\...`) is looked up by its long names; it missed the tree
     and went to the disk as it was. The renamed entries of the older listing path no
     longer get an alias made up through `GetShortPathNameW` on their bare name;
   - a process ending itself (`ExitProcess`, or `NtTerminateProcess` on itself) removed
     the hooks and freed the hook context while its other threads could still be inside
     a hook. It now leaves the process list, writes its counters and lets every hook
     pass its calls through, and leaves the rest to Windows;
   - processes that crashed or were killed stayed in the shared process list; they are
     dropped once seen ended, before their id goes to another process that would then
     pass for one of the VFS. Connecting and disconnecting are serialized. Each entry
     carries the process's creation time, so a later process given the same id no
     longer passes for it;
   - `FindFirstFileExW` searches a `\\?\` path as it was given (no length limit, names
     ending in a dot or a space), and no longer makes a failed search a second time in
     the folder the tree reroutes the parent to. The first search already lists the
     virtual folder through the hooks; the second went to the mod's folder on the disk
     and found what the VFS leaves out (`dir`, `if exist` on a `.mohidden` file).
   - `usvfsClearVirtualMappings` emptied the tree in place, freeing its nodes while the
     processes already running read it (a tool started from another, as LODGen from
     DynDOLOD, when MO2 rebuilt the VFS to start one more program). They copied freed
     nodes and freed them again, which broke the allocator of the tree's shared memory:
     the next clear looped forever and the processes started since saw an empty tree
     (LODGen: "file not found" for every LOD mesh, exit code 194). The links made after
     a clear now go to a new block of shared memory, which the other processes take up
     only once it is complete, when the next program is started hooked; until then they
     keep the previous tree, whole. A block left by its last process is no longer
     destroyed node by node (4.4 s for 450,000 entries, in whichever process left it
     last): its memory goes with it.
     `usvfsPublishMappings` publishes the new tree without starting a program; a caller
     can also look this export up to know that clearing and linking leave the running
     processes alone, and so can build the VFS ahead of a launch (MO2 Astral Forge
     does after each refresh).

   The last five come from bug reports by Illustar0 (author of Faster USVFS); the code
   here is our own.
7. **Hook counters (diagnostic, off by default).** With an empty file
   `usvfs_stats.enable` next to `usvfs_x64.dll` (the MO2 folder), every hooked process
   writes every 5 s, in `<MO2>\logs\usvfs-stats\`, `<exe>-<pid>.txt` (per hook: calls,
   time the program waited, of which in the real call, calls made from inside another
   hook, rerouted, failed, failures that are a missing path outside the VFS, and calls
   answered by item 8), `<exe>-<pid>.csv` (the same, cumulative, per snapshot) and,
   every minute and at exit, `<exe>-<pid>.paths.tsv`: for the file hooks, the calls
   and time per path, with how each call ended and, when item 8 could not answer it,
   why. The `.txt` also gives the time of the calls made from inside another hook, and
   `phase:` rows time parts of the listing code. Without the file nothing is counted or
   written; with it, a hook costs a few µs more.
8. **Files that are in no mod, answered from the tree.** A game asks for many files
   that no mod has (a texture variant, a loose file before its archive). The path is
   not in the tree, so the hooks asked the disk for it at its own path, below a folder
   that exists only in the VFS (no `textures` folder in the game's real Data folder),
   and the disk said "path not found"; for `GetFileAttributes(Ex)` the hooks then asked
   the disk about the parent folder too, to turn that into "file not found" as Windows
   does when only the last name is missing. That folder is now checked on the disk once
   and the answer given without a system call: `NtQueryAttributesFile`,
   `NtQueryFullAttributesFile`, `GetFileAttributesW` and `GetFileAttributesExW` (and the
   ANSI ones over them) return the same status and error as before. `NtOpenFile`, and
   `NtCreateFile` opening an existing file (`FILE_OPEN`, `FILE_OVERWRITE`), give "path
   not found" the same way below such a folder; creates still go to the disk. A search
   for one such name (`FindFirstFileEx` without wildcards) goes straight to the one
   folder that can have it instead of building a listing of the virtual folder first, and a search
   for one name the tree has no longer reads the folder's own entries, which the tree's
   entry replaces. What is known of a folder is kept while no process of the
   instance has created, removed or renamed a file or a folder, the tree has not changed
   and `USVFS_MISSING_TTL_MS` (30 s by default, `0` turns this off) has not passed.
   Before forge.18 a process forgot it each time it wrote into a file, a log for
   instance. The same answer is given under a folder of the tree
   that is on the disk when the next name is on neither and more names follow: the game
   asks for `Interface\...`, `meshes\...` or `SKSE\...` in its own folder before its
   data folder, and its own folder has none of them; that folder is checked on the disk
   once in the same way. Names that end in a space or a dot, or hold
   wildcards or a stream, and paths given relative to a directory handle, go to the
   disk as before.
   The folders found missing are shared by the processes of the instance, in a table
   of named shared memory (`usvfs_missing_<instance>`, 16,384 entries, the same for the
   32-bit and the 64-bit DLL): a program started from another (LODGen from DynDOLOD,
   the game from its loader) finds there what the others already checked instead of
   asking the disk again. An entry holds while no process of the instance has created,
   removed or renamed a file or a folder through the hooks (a counter they share), the
   tree has not changed and `USVFS_MISSING_TTL_MS` has not passed. Since forge.18 the
   counter moves when a file is really created, or when a handle that can delete or
   rename is closed, and no longer each time an existing file is opened for writing.
9. **One name looked up, not every name compared.** The tree matched a search pattern
   against every entry of the directory, even a pattern without wildcards: a search for
   one texture in a folder of 20,000 compared 20,000 names (4 to 7 ms). A plain ASCII
   name is now looked up directly, with the folders whose names begin it, which the
   official matching also searches; a folder holding names that begin with a dot, or a
   name past ASCII, is matched as before.
10. **A mod folder read once per listing.** A search of a folder that comes from a mod
    opens the mod's folder, which the listing then read again for the entries of the
    tree; those are now taken from the first read when the open handle is that folder
    (checked with the file system). A folder below one already known to be missing from
    the disk is not asked for again, and the folder is found in the tree without boost.
    An animation framework that walks its 7,000 folders at start lists each in 160 µs
    instead of 240 µs.
11. **The files a program read, for reading them ahead.** `usvfsTraceStart` (new
    export) makes a block of named shared memory (`usvfs_trace_<instance>`, 65,536
    entries of 512 bytes, the same for the 32-bit and the 64-bit DLL) and empties it.
    The processes of the instance that find it note there each file the VFS rerouted
    that they open to read, once per file, in the order they first open it; a process
    that finds no block notes nothing. `usvfsTraceSave` writes the list to a file, one
    path per line. Mod Organizer Astral Forge keeps the list of each program and reads
    those files ahead the next time it starts.
12. **The tree kept in a file.** `usvfsSaveMappings` (new export, forge.19) writes the
    trees of the instance to a file, and `usvfsLoadMappings` puts them back instead of
    linking everything again. The blocks are compressed and read by four threads. The
    file holds a checksum, the build of the DLL that wrote it and an identifier the
    caller gives: another DLL, another identifier or a damaged file is refused and the
    current tree stays as it was. The caller has to check that the folders the tree was
    built from have not changed.
13. **A part of the tree linked again.** `usvfsVirtualRelinkDirectory` (new export,
    forge.20) makes one virtual directory what linking its sources one after the other
    would make it, from their listings, and leaves the rest of the tree alone. A change
    in one mod of 3,700 then costs the directories it touches instead of a new tree.
    `usvfsVirtualForgetSource` drops the way back from the files of a source that is no
    longer linked, and `usvfsMappingsUnpublished` tells that no other process sees the
    current tree, so that it can be changed. A test compares the result with a new tree
    over 200 random changes.

## Measured

### Against the usvfs of MO2 2.5.2 (2026-12-10, forge.13)

The usvfs that ships with the official Mod Organizer 2.5.2 is 0.5.6.1. Measured against
it, on a copy of a 3,929-mod Skyrim list (414,652 files; 310,561 entries in Data), with
the probe launched by MO2 through the VFS (five runs of each, in a rotated order,
medians; the MO2 side of the same runs is in the README of the `astral-forge-2.5.2`
branch):

| | official 0.5.6.1 | forge.13 | no VFS (merged folder of hard links) |
|---|---|---|---|
| list all of Data, recursively | 27.1 s | 4.2 s | 1.4 s |
| list the root of Data ×10 | 3,287 ms | 40 ms | 13 ms |
| search `*_DISTR.ini` ×10 | 302 ms | 12 ms | 9 ms |
| list SKSE\Plugins ×10 | 693 ms | 11 ms | 2 ms |
| attributes of every file | 18.6 s | 11.9 s | 3.2 s |
| as many missing files tested | 11.7 s | 2.3 s | 1.9 s |
| open and close every file | 26.5 s | 18.6 s | 12.6 s |
| attributes + open, 8 threads | 2.9 s | 0.8 s | 0.6 s |
| MO2 2.5.2 Astral Forge: VFS build at a launch | 7.9 s | 3.7 s | |

Without MO2 (`vfshost`), on the copy of the same list made in November (3,599 mappings):

| | official 0.5.6.1 | forge.13 | no VFS |
|---|---|---|---|
| open and close one mapped file, 50,000 files, 3 rounds | 79-100 µs | 56-76 µs | 44-59 µs |

What Open Animation Replacer does at game start, run without MO2 (`vfshost`) on the real
files of the list (3,650 mappings; 60,533 entries in 4,386 folders, 26,219 `.hkx`, 996 MB read and hashed
with the same result through each build), median of 3 runs:

| | official 0.5.6.1 | forge.13 | no VFS |
|---|---|---|---|
| walk the animation folders | 6.6 s | 1.1 s | 0.6 s |
| list the `.hkx` files | 4.5 s | 0.8 s | 0.6 s |
| read and hash them | 7.7 s | 3.1 s | 2.6 s |
| whole program | 25.5 s | 5.2 s | |

The two builds give the same answers, with two exceptions where 0.5.6.1 is wrong:

- A second listing of Data, made right after the first, missed 1,312 files of
  OpenAnimationReplacer folders with 0.5.6.1. Both listings of forge.13 hold every file,
  and its first listing is byte for byte the one of 0.5.6.1 (sizes, attributes, times).
- `GetFinalPathNameByHandle` on a file opened through the VFS gives the path in the mod
  folder with 0.5.6.1, and the virtual path (in Data) with forge.13, as with the official
  0.5.7.2.

### Earlier builds

A copy of a 3,600-mod Skyrim list (310,000 files in Data) through the VFS, without MO2
(`vfshost` and `vfsprobe`, alternated, medians):

| | official 0.5.7.2 | this build |
|---|---|---|
| link the VFS from the listings | 8.2 s (from the disk) | 4.7 s |
| list the root of Data ×10 | 3.8 s | 52 ms |
| list SKSE\Plugins ×10 | 0.7 s | 16 ms |
| walk all of Data | 30.5 s | 6.3 s |
| open 50,000 files on 8 threads | 3.4 s | 0.8 s |
| open and close one mapped file | 80.7 µs | 58.3 µs |
| read one INI key | 110 µs | 10 µs |

Paths that are in no mod (20,882 names a mesh patcher looks for, 3 rounds, through
`misscheck`), forge.2 then forge.3:

| | forge.2 | forge.3 |
|---|---|---|
| `GetFileAttributesExW` | 70 µs | 12 µs |
| `GetFileAttributesW` | 68 µs | 4.7 µs |
| `NtQueryFullAttributesFile` | 34 µs | 3.5 µs |
| `FindFirstFileExW` one name | 188 µs | 60 µs |

Paths a game asked for in its own folder before its data folder (56,991 names below
folders the game folder does not have, 3 rounds), forge.5 then forge.6:
`GetFileAttributesExA` 23.7 µs then 5.6 µs, `NtQueryFullAttributesFile` 18.5 µs then
3.8 µs.

All 49,612 paths of the check below (in mods, in no mod, folders, patterns), one round,
forge.3 then forge.5: `FindFirstFileExW` 157 µs then 84 µs.

A full listing of Data, with every size, attribute and time, and a dump of the whole
tree are byte for byte the same as the official build's. The official test suite passes.
Every attribute and search call on 49,612 paths (in mods, in no mod, real files of
Data, folders, wildcards, 8.3 forms, streams, trailing dots and spaces, `.` and `..`)
answers byte for byte as forge.2 did.

## Credits

usvfs is the work of Sebastian Herbord and the ModOrganizer2 team.

Illustar0, author of [Faster USVFS](https://github.com/Illustar0/usvfs), found and
reported the bugs fixed by the last five items of point 6: the Event handle leaked by
each thread, paths through 8.3 aliases, a process ending itself, dead processes left in
the process list, and `FindFirstFileExW` on `\\?\` paths. The fixes here were written
from those reports; no code of Faster USVFS is in this build. The earlier Astral usvfs
builds (astral.3 to astral.10, November 2026) were based on Faster USVFS; this build
replaced them and starts from the official usvfs only.

## Build

As the official usvfs: `cmake`, vcpkg, Visual Studio 2022. For example:

```
cmake -S . -B vsbuild64 -A x64 -DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake -DVCPKG_TARGET_TRIPLET=x64-windows-static-md -DVCPKG_MANIFEST_NO_DEFAULT_FEATURES=ON
cmake --build vsbuild64 --config RelWithDebInfo --target usvfs_dll usvfs_proxy
```

and the same with `-A Win32`, `x86-windows-static-md` and `vsbuild32` for the 32-bit DLL
and proxy, which MO2 also needs.
