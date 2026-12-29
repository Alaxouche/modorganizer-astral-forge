# Mod Organizer 2.5.2, Astral Forge Version

This is a fork of [Mod Organizer 2](https://github.com/ModOrganizer2/modorganizer) made for very large modlists. It was built and measured on a Skyrim Special Edition list of about 3,600 mods, 3,500 plugins and 400,000 files, where the official build spends seconds on the UI thread at every refresh, toggle, installation and launch.

The fork keeps the behavior and the plugin API of the official release. Most changes make the same work faster. The rest are features and fixes listed below.

## Branches

| Branch | Base | Contents |
|---|---|---|
| `astral-forge-2.5.2` | tag `v2.5.2` (the official 2.5.2 release) | everything listed in this file |
| `astral-forge-2.5.3` | upstream `master` at `4ba22f0d` (the code of 2.5.3 beta 12) | the performance work, the multi-instance changes, the deletion and install name options and the window icon; see the README of that branch |
| `master` | upstream `master` | unchanged |

## Compatibility

- The fork builds `ModOrganizer.exe` only. It replaces the exe of an official 2.5.2 installation and uses the DLLs, Qt runtime and plugins of that release as they are.
- The version numbers stay 2.5.2, so plugins and the Nexus update checks see the official version. The window title, the about dialog, the exe description and the first log line say "Astral Forge Version". The about dialog and the log also give the git revision of the build.
- Nothing changes in uibase or in the plugin API.
- The official usvfs works. Two launch optimizations use functions that the official usvfs does not have (`usvfsVirtualLinkDirectoryListing` and `usvfsVirtualLinkReserve`). MO2 looks them up at run time and, when they are missing, builds the VFS the official way.
- New settings are stored in `ModOrganizer.ini` under `[Settings]`. New mod data is stored in the mod's `meta.ini`. Both are listed at the end of the changes.

## Benchmark

Measured on 2026-12-10, official Mod Organizer 2.5.2 with its usvfs 0.5.6.1 against this build with usvfs 0.5.7.2-astral-forge.13 (branch `usvfs-astral-forge`).

**Setup.** A throwaway copy of a Skyrim Special Edition list: 3,929 mods (3,649 enabled), 414,652 files, 3,855 plugins. The copy has every folder and file name of the mods, overwrite, downloads and game folder, the real `meta.ini` and `.meta` files, and the first 256 KB of every plugin; the other files are empty. Both builds ran with the same official 2.5.2 DLLs, plugins and settings, minimized, on the same PC, with nothing else running. Each run follows the same scenario, driven by a Python plugin: startup, five forced refreshes, three launches of a test program through the VFS (the first one probes the whole `Data` folder; a file is added to a mod between the second and the third), then a mod enabled and disabled. Five repetitions of each configuration in a rotated order, after a warm-up run. The crossed configurations (official exe with the new usvfs, and the reverse) show which part each gain comes from.

Median of the five runs, with the range in parentheses.

| Step | Official 2.5.2 | Astral Forge | Gain |
|---|---|---|---|
| Startup: plugins loaded | 1.0 s (0.9-1.2) | 1.2 s (0.8-1.4) | 13 % slower |
| Startup: window ready | 8.9 s (7.9-10.9) | 5.2 s (3.8-6.6) | 1.7x |
| Startup: first refresh done | 9.2 s (8.0-10.5) | 3.3 s (2.4-5.8) | 2.8x |
| Forced refresh (F5), all 25 | 7.2 s (2.4-7.6) | 1.3 s (1.0-1.6) | 5.4x |
| Enable a mod, until the refresh is done | 2.3 s (one run) | 20 ms (16-23) | 115x |
| Disable that mod | 1.2 s (one run) | 5 ms (5-6) | 240x |
| Launch 1 (VFS built), click to process start | 7.9 s (7.0-10.2) | 3.8 s (3.8-4.2) | 2.1x |
| Launch 2 (nothing changed), click to process start | 6.5 s (6.4-6.9) | 0.27 s (0.23-0.47) | 24x |
| Launch 3 (a mod gained a file), click to process start | 7.0 s (6.4-8.7) | 4.6 s (4.4-5.1) | 1.5x |
| Launch 1, until the probe of `Data` ends | 110 s (102-169) | 52 s (42-62) | 2.1x |
| Launch 2 + the refresh after it | 14.3 s (9.7-14.6) | 2.3 s (2.0-2.4) | 6.1x |
| Whole scenario | 212 s (194-276) | 90 s (74-98) | 2.4x |
| Peak private memory of MO2 | 1,137 MB | 917 MB | -19 % |
| Peak working set of MO2 | 1,411 MB | 1,096 MB | -22 % |
| CPU time of MO2 | 111 s | 96 s | -13 % |

What the test program measured inside the VFS (first launch):

| Step | Official usvfs 0.5.6.1 | usvfs Astral Forge | No VFS (merged folder of hard links) |
|---|---|---|---|
| List all of `Data`, recursively | 27.1 s | 4.2 s | 1.4 s |
| List the root of `Data`, 10 times | 3,287 ms | 40 ms | 13 ms |
| Search `*_DISTR.ini`, 10 times | 302 ms | 12 ms | 9 ms |
| List `SKSE\Plugins`, 10 times | 693 ms | 11 ms | 2 ms |
| Attributes of every file | 18.6 s | 11.9 s | 3.2 s |
| As many missing files tested | 11.7 s | 2.3 s | 1.9 s |
| Open and close every file | 26.5 s | 18.6 s | 12.6 s |
| Attributes + open, 1 thread | 5.1 s | 3.6 s | 2.2 s |
| Same, 4 threads | 3.0 s | 1.1 s | 0.7 s |
| Same, 8 threads | 2.9 s | 0.8 s | 0.6 s |

**Where the gains come from.** With the official exe and the new usvfs, refreshes and toggles stay those of the official build, the start of a launch is slower (first launch 10.5 s against 7.9 s, unchanged relaunch 7.8 s against 6.5 s), and file access inside the VFS gets the new usvfs speed. With this exe and the official usvfs, refreshes and toggles get the new speed and file access stays official. The reuse of an unchanged VFS works with either usvfs (0.31 s to the process start with the official usvfs). Building the VFS from the walk's listings and sizing its tree need the new usvfs: the VFS build takes 7.9 s with the official usvfs and 3.7 s with the new one.

**Same result.** After the last step, every configuration has the same mods, priorities, enabled states and plugins (load order, flags, masters) as the official build. The only difference is wanted: 38 mods whose only folder is a framework configuration folder (`BaseObjectSwapper`, `KeywordItemDistributor`, see `extra_data_folders`) are reported as valid instead of "no valid game data".

**Stability.** The official 2.5.2 exe crashed 7 times in 11 runs of the scenario, always after the third launch, with a heap corruption (`0xc0000374` in `ntdll.dll`); the toggle times of the official build come from the one run that reached that step. The Astral Forge exe did not crash.

**In the game.** The game and its SKSE plugins make the calls of the second table. As an example, the work Open Animation Replacer does at game start (walk its folders, list 26,219 `.hkx` files, read and hash 996 MB), run through the VFS on the real files of the list, takes 25.5 s with the official usvfs and 5.2 s with the new one (median of 3). The [README of the `usvfs-astral-forge` branch](https://github.com/Alaxouche/modorganizer-astral-forge/tree/usvfs-astral-forge#measured) has these runs and the answers that differ: the official 0.5.6.1 missed 1,312 files in a second listing of `Data`, and gave the path in the mod folder to `GetFinalPathNameByHandle` instead of the virtual path.

**Limits.** The numbers come from one PC and one list. A full game launch was not timed. Peak handles are higher with this build (3,289 against 2,527). One official run had two forced refreshes of 2.4-2.7 s instead of about 7 s; the others did not.

## Changes

Times are from the 3,600 mod list unless stated otherwise.

### Startup and refresh

- **Download folder.** A refresh no longer parses every `.meta` file of the download folder. What a `.meta` file holds is kept, keyed by the write time and size the folder listing already gives (about 1 s saved for 4,700 downloads). With hidden downloads shown, the parsed versions and creation times are kept too.
- **Mod `meta.ini` files.** A full refresh no longer parses every `meta.ini`. What a file holds is kept for as long as its write time and size stay the same (about 1.5 s saved for 3,900 mods). QSettings stays the only reader of the file.
- **Plugin headers.** A forced refresh no longer opens every plugin. What the headers hold is kept for as long as the directory structure shows the same time for the file. This took 5.5 s for 3,500 plugins after a while of inactivity. ESP::File stays the only parser.
- **Unchanged mods.** A refresh reads again only the mods that changed. The listing of each mod folder is kept in memory in a compact form with the write time of every folder in it; when those times are the same, the folder is not listed again (NTFS and ReFS only, where adding, removing or renaming a file changes the time of its folder). The time and size of the plugins are asked again each time. A folder changed less than two seconds before it was read is not trusted. The mods whose `meta.ini` did not change are kept instead of being made again. On a copy of a list of 3,950 mods and 380,000 files, a forced refresh went from 1.8 s to 0.65 s (five refreshes each), and the processor time of the whole session from 109 s to 69 s. Known limit: when a program rewrites a file in place, other than a plugin, the size shown for it can stay the old one until the next start.
- **First refresh.** The `.meta` and `meta.ini` files are read on `refresh_thread_count` threads instead of one at a time on the UI thread (3 to 6 s saved).
- **Startup prefetch.** While the Python plugins load, another thread reads the `meta.ini` files, the `.meta` files and the plugins, so the first refresh finds them in its caches and in the system cache. It first reads the files of the Python runtime and the `.py`, `.pyc` and `.pyd` files of the plugins, which the imports then find in memory after a cold boot. The Python plugins themselves still load one after the other on the UI thread: the interpreter has one lock, and the Qt objects they create belong to that thread, so they cannot load in parallel or later without changing `plugin_python.dll`.
- **Thread pools.** The pools polled with a 1 ms sleep, which lasts up to 15.6 ms on Windows. They now wait until a thread is freed. A refresh went from about 6.2 s to 1.5 s.
- **Small costs removed from every refresh.** The enabled archives are converted once per refresh instead of once per mod. The mod counter no longer runs the conflict check of every mod. `updateBSAList()` collects the active plugin names once instead of walking every plugin for every archive.
- **Expanded separators.** Restoring them laid the mod list out once per separator: 6 to 8 s on the UI thread after the window was shown, with 133 separators. It is now laid out once. The same applies when the filter changes.
- **Less work on the UI thread.** The check for another running Mod Organizer runs on a pool thread instead of every 2 s on the UI thread. Mod list marker colors and scroll bar marks are cached until the model or the view changes. Whether a mod is empty is cached until its folder changes.

### Plugin list

- **Forced refresh.** Each correction of the order read from disk rebuilt the plugin indexes and notified the views and every `onPluginMoved` listener. bsplugins sent each move back through `setPriority()`, which froze the UI for 7 to 25 s after a game. A forced refresh now reports the result once, at the end. The number of moves is logged.
- **Moves.** `setPluginPriority()` no longer copies every plugin entry to count them, and looks the moved plugin up in the masters instead of comparing it with each one.
- **Name lookups.** The game plugins sort the list by calling `priority(name)` in their comparator, about 90,000 lookups per file written. An index of the exact names answers them first. Writing the plugin lists after a toggle went from 140 ms to 29 ms.
- **Fewer refreshes.** Enabling a mod with no plugin or archive at its root no longer refreshes the plugin list.
- **Toggling a mod.** Only what the toggle changes is redone. A mod with no plugin, archive or plugin `.ini` at its root does not rebuild the plugin and archive lists. Only the files of the toggled mods are sorted again. Plugins are activated once, after the origins are sorted. A mod without plugins: 290-390 ms to 25-70 ms. A mod with an ESP: 660-810 ms to 290-360 ms.

### Launching a program

- **VFS reuse.** MO2 keeps the mapping the VFS was built from and the write time of every folder in it. When nothing changed, the VFS of the last launch is reused. When only the overwrite folder and the mappings after it gained files, as after a game, only those are linked again. Anything else rebuilds as before. The log says why a launch rebuilds. The folder times are checked on the refresh threads: 370 ms to 150 ms for 50,000 folders.
- **VFS updated in part.** With usvfs astral-forge.20, a change no longer rebuilds the whole VFS. When folders of some mods changed, or mods were enabled, disabled, installed or moved, only the virtual folders they have files in are worked out again, from the mods that share them, and the tree is corrected there (`usvfsVirtualRelinkDirectory`). The result is the tree a full build makes. On the 3,929 mod copy (51,800 folders), adding a file, enabling, disabling or moving a mod: 7.4-9.0 s to 0.5-1.6 s; starting MO2 after a mod changed while it was closed: 6.4 s to 0.7 s. It rebuilds as before when the change is very large (more than 500 mods or 8,000 folders), when a name is a file in one mod and a folder in another, and when programs run on the current tree, which is not changed under them. `MO2_VFS_NO_RELINK` turns it off.
- **VFS from the walk.** The walk that records the folder times also lists the files, and gives these listings to usvfs (`usvfsVirtualLinkDirectoryListing`) instead of letting usvfs read every mod folder again. The walk runs on up to 8 threads. VFS build: 11.7-12.1 s to 7.9-8.3 s.
- **VFS tree size.** usvfs keeps the tree in shared memory that starts at 4 MiB and is doubled, with a full copy of the tree, each time it is full: six times for 400,000 entries. MO2 now sizes it once before linking, from the file counts of the directory structure (`usvfsVirtualLinkReserve`). VFS build: 5.4-5.9 s to 3.6-3.9 s on the benchmark copy.
- **VFS rebuilt while a program runs.** With usvfs astral-forge.14, building the VFS again to start one more program no longer empties the tree under the programs already running. A tool started meanwhile by one of them (LODGen by DynDOLOD) could find none of the mod files and the next build could hang. The new tree is linked apart and taken up by every process when the next program starts. The clear of the old tree, 4.4 s for 450,000 entries, is gone from each rebuild.
- **VFS built ahead.** With usvfs astral-forge.15, a moment after each refresh the VFS of the current profile is built on a pool thread, apart from the tree the running programs use. A launch then finds it built and only checks it (about 0.3 s). A launch that still has to build does it on a pool thread too: the status bar shows the progress instead of a window. `MO2_NO_VFS_PREBUILD` turns the build ahead off. With another usvfs, launches build as before.
- **Overwrite relinked apart.** When programs run in the VFS, the files a game added to overwrite are no longer linked into the tree they read: the VFS is rebuilt apart (ahead, see above) and they move to it when the next program starts.
- **Read ahead.** With usvfs astral-forge.16, when a program starts in the VFS and no other runs there, usvfs lists the mod files its processes open to read, in the order they first open them, each once (up to 65,536 files). When they have all ended, the list is kept in `logs\vfs-trace\<program>.txt`. The next time the same program starts, a thread reads those files in that order at a low I/O priority while it loads, so that it finds them in memory: within half the free memory (8 GiB at most), files over 64 MiB left out (archives the game reads only parts of), five minutes at most, and it stops when the program ends. The list keeps the size of each file: when they do not all fit, the largest are left out, so that the budget reaches the end of the list instead of going to the first large textures. A short run (a quit at the menu, a crash) keeps the files of the runs before after its own. It helps after a reboot or when the files have left the system cache; when they are still cached, it reads them from memory and costs little. `MO2_NO_VFS_PREFETCH` turns it off. With another usvfs, nothing is listed.
- **Run without the VFS.** A per-executable option ("Run without the VFS" in Modify Executables) links the files of the mods into the game folders with hard links before the program starts and removes them when it ends, for heavy tools (DynDOLOD, xLODGen, Synthesis) that read the disk directly then. The files the game has that a mod replaces are moved aside and come back after. A file the program wrote goes to overwrite, or to the mod chosen for its output, as with the VFS; a link it changed in place changed the mod file, as with the VFS. A file the links do not explain and that predates the run (a mod file replaced while the program ran) is never deleted: it goes to `linked-leftovers` in the instance folder. The links stay while a program the tool started still runs. Everything is noted in `linked-deployment.journal` in the instance folder before the folders change: after a crash, the next start undoes it, or waits for the program when it still runs. A second Mod Organizer cannot link into the same game folders meanwhile. The mods and the game must be on the same drive; small single files on another drive (profile files) are copied, and copied back when changed.
- **INI tweaks.** `initweaks.ini` is rebuilt at every launch, and each mod's `meta.ini` was parsed again for its tweaks (2 to 5 s per launch). The tweaks now come from the `meta.ini` cache.
- **Responsiveness.** The window keeps processing events every 50 ms while the VFS is linked, instead of every 10 mappings.
- **Before launching.** A program of the game folder (the game, its launchers, the script extender loader) is not started without a question when enabled plugins need a master that is missing or disabled, or when `usvfs_stats.enable` (the usvfs hook counters, which slow the game) is next to the exe.
- **VFS kept on disk.** With usvfs astral-forge.19, the VFS tree is written to `vfs-tree.bin` in the cache folder 45 s after a refresh, by a thread with the lowest disk and processor priority. The next session reads it instead of building it, once every folder it was built from is checked to be unchanged. On the same copy, the VFS is ready 0.3 s after the first refresh instead of 4.2 s; the file takes 38 MB. It is not written when less than 2 GB is free, and `MO2_NO_VFS_CACHE=1` turns it off.
- **Quiet while a program runs.** 20 s after a program starts in the VFS, if Mod Organizer is not the active window, its memory becomes the first Windows takes back and its threads run in efficiency mode. Clicking the window or the end of the program undoes it.

### Status bar and tools

- **Activity in the status bar.** A refresh, a VFS build with its progress, the links of a program run without the VFS and the number of programs running in the VFS show in the status bar. A click lists those programs with their PID.
- **Overwrite sorted by program.** Before a program starts, overwrite is listed on a pool thread; when it ends, the files it added or changed are noted as its own in `overwrite-origins.json` in the instance folder (never in overwrite). Tools > "Sort overwrite by program" lists the files of overwrite by program, with the files no run explains told by their path (DynDOLOD, TexGen, xLODGen, Nemesis, Pandora, behavior engines, Synthesis, PGPatcher, BodySlide), and moves the checked ones each to a mod, "<program> Output" by default. A new mod is enabled at the end of the list; an existing one keeps its place.
- **Download cleanup.** Tools > "Clean up downloads" lists the older versions of a Nexus file (same game, mod and file name in their `.meta`, the newest file id kept) and the files with the same content (same size, then same MD5, computed only for files of the same size). An archive a mod was installed from is listed unchecked. The checked files go to the Recycle Bin with their `.meta`.
- **VFS activity.** Tools > "VFS activity" turns the usvfs counters on or off (`usvfs_stats.enable` next to `usvfs_x64.dll`; it must not be left in a list compiled for Wabbajack) and reads what they wrote in `logs\usvfs-stats`: the time and calls of each hook, of each path, and of each mod the paths belong to, for each program that ran.

### Installing and removing mods

- **Refresh after an installation.** Only the installed mod, new folders, foreign mods and overwrite are read again, instead of every mod (1.8-2.9 s on the UI thread).
- **Replacing a mod.** The old folder is moved at once into `mo2-deleting`, next to the mods folder, and deleted on another thread. A large mod took 3.7 s on the UI thread.
- **Silent extraction.** It runs on a pool thread while the window keeps painting. Before, `QFuture::waitForFinished` ran it on the UI thread (11 s for one installer).
- **`meta.ini` writes.** Plugin settings, Nexus dates and file status no longer write `meta.ini` at once (each write syncs the file to disk). The mod is marked changed and the periodic save writes it within 5 s.
- **Archives read by several readers.** A zip of 32 MB or more, or any archive of 300 files or more of less than 1 MiB on average, is extracted by four readers of the archive at once, six for a zip on a processor of 8 threads or more. Each has a contiguous share of the files, by size and number, so that a solid archive is not decoded further than needed. With four readers, a zip of 24 files of 12 MB took 0.4 s instead of 1.3 s, and one of 4,000 small files 1.6 s instead of 3.6 s. Installers that extract silently (FOMOD) use it too. A 7z of large files is read once, as before: several readers would each decode it.
- **Backup of a replaced mod.** It is copied on a pool thread, with a progress window, instead of freezing the main window.

### Memory

- **Directory structure.** Archive names are stored once per archive instead of once per file. File entries share a pool of 64 mutexes instead of one each. The file lookup of a directory refers to the names its map holds instead of a second copy. About 80 MB less private memory (800 MB to 720 MB). The virtual tree is unchanged.
- **Folder reading buffers.** Each thread that reads mod folders kept a 1 MiB buffer per level of depth for as long as MO2 runs, about 100 MB for ten threads. The buffers are 64 KiB; a folder that does not fit is read in more calls. The live heap after a refresh of a 310,000-file setup goes from about 490-550 MB to 380-390 MB.

### Several Mod Organizer installations

- **One primary process per folder.** The primary process key and the VFS instance name include a hash of the folder of `ModOrganizer.exe`. Mod Organizers installed in different folders (one per game or modlist) can now run at the same time, and each receives its own `nxm` links. The VFS reuse check only counts Mod Organizers of the same folder.
- **Messages from other processes.** They are received on their own thread. When the UI thread was busy for more than 5 s, an `nxm` link was lost with "failed to receive data from secondary process".
- **`nxm` links go to the open Mod Organizer.** The Nexus download handler starts the Mod Organizer registered for the game in `nxmhandler.ini` (or `downloadhandler.ini`), which is not always the one open. When that one is started with an `nxm` link and is not already running, it passes the link to a running Mod Organizer of another folder that is registered for the same game, and closes. The download no longer lands in an instance that was not open. An official build that is open gets the link through its own exe. A Mod Organizer also puts itself first in these lists for its game when its window is used, so that the link reaches it even when the one registered first is an official build, which does not pass links on, and so that with several open the last one used gets it. The other programs (Vortex) and the other games keep their place, and nothing is written when `noregister` is set. The releases up to 2026.12.13 lack all this: with several Mod Organizers for one game, they always open the one registered first.

### Mod list

- **Author column.** A sortable column with the Nexus author, or the uploader when there is none. The filter searches it when it is shown. The data comes from the public Nexus GraphQL API (no API key, no quota used), once per session and after each installation. Settings > Nexus turns the queries off. The context menu shows the mods of an author, opens the uploader's profile and asks Nexus again.
- **Bugs column.** The count of open bug reports of each mod, read from the Nexus pages in a hidden browser page. It is checked on request for the selected mods, or in the background when turned on. A dash means bug reports are disabled or private.
- **Size and Files columns.** The size of the files in the folder of each mod and their number, sortable. The refresh counts them as it reads the folders of the enabled mods; the folders of the disabled mods are read on a pool thread after it. An archive counts as one file.
- **Bug reports link.** "Open Bug Reports on Nexus" next to "Visit on Nexus".
- **Removing mods.** Delete, or Remove in the context menu, sends the mods to the Recycle Bin without a confirmation. Holding Shift deletes them permanently, as in the Windows Explorer.
- **Drag and drop between windows.** Mods and downloads dragged from one Mod Organizer window to another carry their paths, not only their rows. Dropped downloads are installed one after the other in the other instance; dropped mods are copied there, with a progress window, at the drop position and with their enabled state. Mods with a name the other instance already has are skipped and listed. A drag from an official build, which only carries rows (read by the other window as its own rows, which installed the wrong file), is refused.
- **Undo moves.** Ctrl+Z, or "Undo last move" in the context menu, puts the mods of the last move made in the list (drag and drop, send to, Ctrl+Up/Down) back where they were, up to 50 moves back. Moves made by plugins are not undone; changing profile clears the moves.
- **Separators inside separators.** A separator can be moved into the one above it with Ctrl+Right, out of it with Ctrl+Left, by drag and drop or from its context menu, which also creates a separator inside another. The level is stored as `separatorLevel` in the `meta.ini` of the separator. `modlist.txt` does not change, so another Mod Organizer reads the same list with the separators side by side.
- **Conflict map.** Tools > "Conflict map..." lists the pairs of mods that overwrite each other, with the files of each pair, filters by name and type, and every mod that has a file. "Make this mod win" hides the file in the mods above the chosen one (`.mohidden`, as the Conflicts tab does), so the order of the mods does not change; "Show the hidden files again" undoes it. The table can be exported to CSV.
- **Export as a collection.** Tools > "Export the list as a collection..." writes a zip with a `collection.json` in the format of the Vortex collections: the mods from Nexus with their exact file, the mods from another site as links, the order of the mods as conflict rules, and the active plugins. It holds no mod files. The options chosen in installers are not in it. "Open a file..." in the Collection Downloader reads such a file. Installing it with Vortex has not been tested.

### Downloads

- **Collection Downloader.** A toolbar button (and File > Collection Downloader, Ctrl+Shift+C) opens a window that lists the Nexus collections of the managed game, as image cards, from the public Nexus GraphQL API: search, sort (endorsements, downloads, update, rating, date), adult filter, more cards as the list scrolls. A card opens the files of the latest revision: mod, file, version, size and a live status for each (not downloaded, asking Nexus, downloading with its progress, paused, failed, downloaded, installed), with the overall progress, speed and time left, and filters. "Download all" goes through the download manager: a premium account downloads 4 files at a time; a free account gets the page of each file in the browser, one after the other, where Nexus wants a click on "Mod Manager Download". "Install downloaded", or "Install each file once downloaded", installs them in the order of the list with the usual installers. Files from outside Nexus are listed apart. An `nxm` link of a collection (the "Download with mod manager" button of the site) opens it in that window. The mod order, installer choices and load order of the collection are not applied: they are in the collection archive, which the public API does not give. With a theme that draws its own toolbar icons and has none for this button, the icon takes the shape and color of the others; a theme can give its own with `#actionCollections { qproperty-icon: url(...); }`.
- **Sources of the downloads.** Tools > "Sources of the downloads..." (also in the context menu of the downloads) lists where each archive comes from according to its `.meta` file, and finds the GitHub release behind those without a source. The repository comes from a link already in the `.meta` file, from the address the browser saved with the file, from the web page of the mod installed from it, or from another download of the same mod. A release file matches by its SHA-256, or by its name and size when GitHub has no hash for it. "Search GitHub for selected" looks for the repository by the name of the file and only accepts the same SHA-256, "Set repository of selected..." takes one by hand. "Write checked .meta files" writes the `directURL` that Wabbajack downloads from; nothing is written before. Downloads from Nexus or another site are left alone.
- **New GitHub downloads.** A release file downloaded by Mod Organizer, or saved by a browser in the downloads folder, gets its source by itself (a check box of the same window turns that off). A mod installed from it gets the page of the repository as its web page when it has none. The downloads have "Visit on GitHub".
- **Updates of the mods from GitHub.** "Check for updates" also asks GitHub for the releases of the mods that come from it and not from Nexus. The release a mod was installed from is told by the `.meta` file of its archive, else by the file name and size, else by the version. A newer one shows in the mod list, its filter and the Updates tab like an update on Nexus, and can be downloaded from there. When a repository publishes several mods, only the releases with the same file count; prereleases only count for a mod installed from one. One request is used per repository, and when GitHub's limit is reached the mods left come first in the next check.
- **Download from a link.** In the context menu of the downloads: the link of a file, or the address of a GitHub repository or release, whose files are then listed. A GitHub page dropped on the window does the same.
- **Permanent deletion.** Removing downloads asks whether to use the Recycle Bin (the default) or delete them permanently, which is much faster for large files.
- **Several downloads at once.** With several downloads selected, the context menu deletes, hides, un-hides or installs all of them, in one shell operation and one refresh. Delete deletes them. "Query Info for N Selected" queries Nexus for those whose info is incomplete.
- **Pause and resume all.** All Downloads > "Pause N Downloads" and "Resume N Paused Downloads", shown when some downloads are running or paused.
- **Status chips.** Buttons with counts filter the list by status. "Old versions" lists the downloads of a Nexus file whose newer file is also downloaded.
- **Other additions.** A summary line, "Show in Mod List", and a context menu grouped by purpose.
- **Mark unused downloads.** Downloads > "Mark Unused Downloads as Uninstalled..." finds the downloads marked installed that no mod comes from. Each candidate archive is listed (not extracted) and kept when one of its files is installed in a mod, in the Mod Organizer folder or in the game folder. The rest is marked uninstalled after confirmation, so "Delete Uninstalled Downloads" can remove it.

### Right pane

- **Tab order.** Settings > General chooses which right pane tabs are shown and in what order, plugin tabs included.
- **SKSE logs tab.** The script extender logs as cards: name, time, owning mod or crash cause, error and warning counts. Filters: last game session, problems, crashes and freezes, all. A crash log shows the exception and the first module of the call stack with its mod. The viewer colors problem lines, marks them on the scroll bar, steps between them with F8 and Shift+F8, searches with Ctrl+F and follows a log being written. Optional: a report after a game session, and a clean-up of logs left by plugins that are no longer installed.
- **Updates tab.** The mods behind their version on Nexus or GitHub, from the data of the last check, with age filters, visit, show in mod list and ignore.
- **Overwrite tab.** The files in overwrite grouped by origin. A group can be moved to a new mod or deleted.
- **Home tab.** Cards with the active mods, what is left of the plugin limit, the mods behind their Nexus version, the notifications, the last crashes and the free space of the drives. The folders are read on a pool thread, only when the tab is shown.

### Installation

- **Proposed mod name.** Settings > General > "Name proposed when installing": the mod page title (the default), the file title, or both. The name of an installed mod that a download updates still wins.
- **Files no game reads.** Readmes, licences, changelogs, every Markdown (`.md`) file, docs and third-party folders are left out of installations and of the conflict counts. Installers that extract the files themselves (such as OMOD) have them deleted from the mod folder afterwards. The patterns can be edited; `*.md` is added once to a list already written in the settings.
- **Removing them from the installed mods.** Tools > "Remove Files No Game Reads From the Mods..." looks for them in every mod on several threads, lists them by mod and moves them to the Recycle Bin once confirmed (`meta.ini` stays, and so do mods made of such files only).
- **po3 configuration folders.** `BaseObjectSwapper`, `KeywordItemDistributor`, `AnimObjectSwapper` and `CraftingRecipeDistributor` count as game data for the Skyrim games, so a mod holding only such a folder is no longer flagged.
- **Never hooked.** `nvngx_update.exe` is always in the executable blacklist, so the VFS is never injected into it.

### Look

- **Themed title bars.** Every top-level window of the process, plugin windows included, gets a title bar in its palette's colors (Windows 11; Windows 10 only turns it dark).
- **Readable dialog buttons.** The command link buttons of task dialogs use the theme's text color on dark themes, instead of a dark blue.
- **Window icon.** Settings > General > Window icon sets an `.ico`, `.png` or `.svg` file as the icon of every Mod Organizer window and its taskbar button, to tell installations apart. The file is copied into the instance folder as `window_icon.<ext>`. A button pinned to the taskbar shows the icon of its shortcut, not the one of the window, so the shortcut pinned for this exe gets the icon too (a `.png` or `.svg` is also written as `window_icon.taskbar.ico` for it); "Default" gives it the icon of the exe back. Instances that share one exe share its pinned button.
- **LOOT button.** Hidden when the game has no sort mechanism.

Settings > Theme turns the themed title bars and dialog buttons off.

### Fixes

- **Plugins and their masters.** One refresh now places every plugin after its masters. A plugin seen before its master was left above it until the next refresh.
- **Merged mods.** A mod installed from several archives with "Merge" now releases all of them when it is removed or replaced, so "Delete Uninstalled Downloads" can remove them. The merge flag of `InstallationManager::doInstall` was never set, which cleared the installed Nexus files of a merged mod; it now follows the choice of the "Mod Exists" dialog.
- **`msvcp140_atomic_wait.dll`.** The thread pools wait with `WaitOnAddress` from Windows. With `std::atomic::wait`, MO2 needed a DLL that the official release does not ship, and did not start without it.
- **Dark title bar.** It no longer turns light when Qt replaces the main window's native window (QtWebEngine, OpenGL).
- **Long paths.** The `longPathAware` setting of the manifest was declared in a namespace Windows does not read, so long paths were never enabled.
- **Second restart.** A restart (another instance, a setting that needs it) runs the event loop again on the same application. Qt 6 `exit()` emits `aboutToQuit`, and Qt WebEngine deletes its shared OpenGL context from that signal without creating it again, so the second restart of a session could crash. A restart no longer emits it; the real quit still does.
- **Downloads waiting for the Nexus login.** The nxm links clicked during the login are started from a copy of the list: a link added during the loop was dropped by the `clear()` after it. A link clicked twice while waiting is downloaded once.
- **Paused downloads.** The end of the network reply of a paused download is no longer checked as a failed download.
- **Removing a download by an invalid index.** The download list is no longer left in a model reset.
- **Plugin list after a program run.** Bethesda Plugin Manager subscribes to the next refresh again each time the plugin list is refreshed. After a run, the plugin list was refreshed from the post refresh callbacks, where a new subscription is dropped with them, and the second refresh was skipped. From the first program run on, plugins added or removed in the list (even with F5) did not show until MO2 was restarted. The second refresh is made again.
- **Virtual file tree after a toggle.** Enabling or disabling mods changes the directory structure in place; the virtual file tree given to plugins (`IOrganizer::virtualFileTree`) was only rebuilt after a full refresh, so plugins that read it saw the files of the previous state.
- **Mod state change after a removal.** A state change queued for a mod index that a removal made invalid is skipped ("invalid mod index" error).
- **Variable refresh rate.** The hidden browser page of the Bugs column and the Nexus pages ran Chromium with the GPU inside MO2, which made some monitors switch their variable refresh rate mode (locked at 60 Hz) whenever MO2 was in the foreground. Qt WebEngine now renders without the GPU. `MO2_WEB_GPU=1` gives the GPU back.
- **Run without the VFS, second removal of the links.** When the removal failed on one file (still open, for instance), trying again took the game files already put back for files the program wrote, and moved them to overwrite. A game file whose backup is gone is now never touched. A backup left by an earlier run stops the deployment with a message instead of being used for this one.
- **Download list menus.** The download list can change while a menu or a question is open (a download ends, another starts). The action then applied to the row, so to another download, deletion included. It now applies to the file it was opened on. Space pauses the selected download; it paused the one at row 32.
- **Hidden folders in the conflicts.** Of a folder hidden as a whole (`.mohidden`), only the first file counted as hidden.
- **Files no game reads, on a merge.** After an installer that extracts the files itself, only what this installation created is deleted, not the files the mod already had, and links are not followed.
- **Overwrite sorted by program.** It asks before files of existing mods are replaced.
- **`meta.ini` writes.** Their content is taken on the UI thread and only the file is written on the pool; a mod renamed meanwhile keeps its changes.
- **Sizes of disabled mods.** Their folders are walked again only when they changed or after 10 minutes, not at each refresh.
- **Crash when Nexus gives the endorsements.** The list of the endorsements was read for each game whose mods the managed game can use (Skyrim and Skyrim VR for Skyrim Special Edition), without checking that the plugin of that game is there. Without it, checking for updates or logging in to Nexus crashed.
- **Crash on exit.** Closing Mod Organizer while the check of the diagnose plugins (notifications) still ran on its thread, as in the seconds after a refresh, used freed plugins and crashed. The check now stops at the plugin it is at, and the exit waits for it.
- **Launching.** A refresh that ends while a program is being launched no longer starts another build of the VFS before the program has started. The files of a program started right after another ended are listed for the read ahead too. The program of `ModOrganizer.exe run` given by a relative path is looked for in the folder the command was typed in.
- **Downloads whose file cannot be created.** The entry no longer stays pending, so the same link can be tried again.
- **Collection Downloader.** An installer closed with Cancel no longer opens again in a loop when files install once downloaded. The window redraws only the rows that change, does nothing while hidden and idle, and opens only web links.

### Linux (Wine, Proton)

- **Detection.** MO2 knows it runs under Wine or Proton when `ntdll.dll` exports `wine_get_version`.
- **Removing mods.** Under Wine the Recycle Bin is the Linux trash, which Wine fills by moving the folder. A mod on another file system than the home folder cannot move there, and Wine then deletes it permanently, without a word since the removal asks for no confirmation. So under Wine, removing mods without Shift asks first and says so.
- **Pinned taskbar icon.** Skipped under Wine, which has no Windows taskbar shortcuts; the Linux desktop takes the window icon.
- **Same instance in Fluorine-Manager.** [Fluorine-Manager](https://github.com/SulfurNitride/Fluorine-Manager) is a native Linux port of MO2. It loads no Windows `.dll` plugin, and it replaces the Root Builder plugin with its own, which copies every `Root` folder and reads none of the plugin's settings (exclusions included). An instance used with both should be cleared with Root Builder before switching.

### Fixes from the upstream issue tracker

These bugs are reported on the [MO2 issue tracker](https://github.com/ModOrganizer2/modorganizer/issues) and are not fixed in 2.5.2.

- **Lists written on a full disk** (#1651, #2311, #2445). The modlist, plugin and archive lists are written through QSaveFile, which keeps the old file when the write fails. The uibase of 2.5.2 deleted the old file first.
- **Mods lost from `modlist.txt`** (#1598, #1945). The internal name of a mod is written, not its display name.
- **Problems check during a plugin refresh** (#1535). The refresh waits up to 3 s for a running diagnose plugin instead of rebuilding the list under it.
- **Installed state lost by a query** (#1452, #1851). Querying Nexus info for an installed download kept it marked installed.
- **Crash when a download is removed during a query** (#1231). The download is looked up again after each dialog and after hashing.
- **Wrong download marked installed** (#1590). Downloads added or removed during an installation shifted the index.
- **Downloads on network paths** (#1653). Opening a download or its meta file works on UNC paths.
- **Redirected downloads** (#2298). A download from an url without a file name takes the name of the url it ended on instead of "unknown".
- **Restore of the plugin list** (#2448). A plugin list save queued behind a refresh no longer writes the old list over the restored files.
- **`onFinishedRun` callbacks** (#2280). They run after the refresh that follows a program, so they see its files.
- **Saves of another profile** (#1681). `startApplication()` with a profile maps the local saves of that profile.
- **Primary category** (#1481). Setting categories on several mods keeps their primary category unless one is picked.
- **Forced libraries** (#1768). The switch of an executable is kept when its list is empty.
- **Data tab sizes** (#1454). Loose files no longer show the size of the archive entry they replace.
- **Moving several plugins** (#1999, #1991). A master moved with its child stays above it, the selection keeps its order, and a plugin stopped by the master rules is logged.
- **Mod names from plugins** (#2336). `createMod()` applies the rules of the create mod dialog; a `/` made a mod that could not be removed.
- **Relative base directory** (#1971). It is relative to the instance folder, not to the working directory.
- **Update after a canceled one** (#2124). The new installer gets another name when the old one is still in use.
- **Tutorial tooltips** (#2160). No more Qt warning for the injected `mouse` parameter.

### Backported from 2.5.3

Upstream commits made after 2.5.2 that apply without a uibase or plugin API change: notifications window columns (#2128), NXM link before an instance is selected (#2144), instance selection message (#2154), byte order mark kept by the text editor (#2213, the BOM is detected in MO2 since the 2.5.2 uibase cannot report it), category table speed (#2229, #2230), archive parsing refresh speed (#2239), conflicts between hidden files (#2148), CombinedModDataContent (#2278), high DPI attribute (#2283), category tooltips (#2339), header guards (#2364), working directory crash (#2379), `-i ""` (#2341), icon painting (#2362), mod update check accuracy (#2385), LOOT order applied only on "Apply" (#2382), text file reading, local saves sent to the Recycle Bin (#2401), modlist comment line endings (#2439) and the long path manifest.

### Diagnostics

- Plugins that take 100 ms or more to load or initialize are logged, with their name.
- Plugin callbacks that take 100 ms or more are logged, with the plugin name.
- The log says why the VFS is rebuilt instead of reused, how long linking took, and whether the tree was sized ahead.

### Settings and data added

`ModOrganizer.ini`, section `[Settings]`: `install_mod_name`, `window_icon`, `main_tabs_order`, `main_tabs_hidden`, `download_status_filter`, `skse_logs_scope`, `last_game_launch`, `game_session_report`, `skip_pointless_files`, `ignore_pointless_conflicts`, `pointless_patterns`, `pointless_patterns_rev`, `extra_data_folders`, `author_queries`, `bug_checks`, `github_sources`, `themed_title_bars`, `themed_command_links`.

Mod `meta.ini`: `author`, `uploader`, `uploaderId`, `authorsChecked`, `bugReports`, `bugsChecked`, `mergedInstallationFiles`.

### Environment variables

These are for testing and troubleshooting. None is needed in normal use.

| Variable | Effect |
|---|---|
| `GITHUB_TOKEN` | GitHub token, for 5,000 requests an hour instead of 60; only sent to `api.github.com` |
| `MO2_WEB_GPU=1` | let Qt WebEngine (Bugs column, Nexus pages) use the GPU |
| `MO2_VFS_NO_LISTING` | link the VFS from disk, without the listings of the walk |
| `MO2_VFS_NO_RESERVE` | do not size the VFS tree before linking |
| `MO2_VFS_NO_RELINK` | rebuild the whole VFS for any change instead of updating it |
| `MO2_NO_VFS_PREBUILD` | do not build the VFS ahead of a launch |
| `MO2_NO_VFS_CACHE` | do not keep the VFS tree on disk between two sessions |
| `MO2_VFS_CACHE_DELAY` | seconds between a refresh and the writing of the VFS tree (45) |
| `MO2_NO_VFS_PREFETCH` | do not list the files a program reads in the VFS nor read them ahead at its next launch |
| `MO2_VFS_REUSE_IGNORE_OTHERS` | ignore other Mod Organizers in the VFS reuse check (for test copies with their own VFS name) |
| `MO2_VERIFY_VFS_REUSE=1` | build a new tree at each reuse and compare it with the reused one |
| `MO2_VERIFY_VFS_LISTING=1` | link everything from disk again and compare the trees |
| `MO2_VERIFY_INSTALL_REFRESH=1` | compare the partial refresh after an installation with a full one |
| `MO2_VERIFY_TOGGLE_SORT=1` | compare the partial sort after a toggle with a full one |
| `MO2_NO_REFRESH_CACHE` | list every mod folder again at each refresh |
| `MO2_VERIFY_REFRESH_CACHE=1` | compare the kept listings with the folders at each refresh |
| `MO2_NO_KEPT_MODS` | make every mod again at each full refresh |
| `MO2_VERIFY_META_CACHE` | compare the cached `.meta`, `meta.ini` and plugin header data with a fresh parse |
| `MO2_HEAP_REPORT` | log the use of every heap over 1 MB, five seconds after each refresh |

## Credits

Mod Organizer 2 is the work of its authors and contributors; see the upstream README below. This fork is under the same license (GPL-3.0).

Some features take ideas from other projects. They were written again for this fork, and no code was copied:

- the ModdingLinked and Senjay forks of MO2 (permanent deletion, proposed install name, hidden LOOT button);
- three plugins by Arisinka on Nexus Mods (themed title bars, readable dialog buttons, removing several downloads);
- MO2 Author Column by MaskPlague (author column);
- MO2 Improved and Hide Pointless Files (right pane tab order, SKSE logs tab, files no game reads);
- GitHub Meta for Mod Organizer 2 by CageTV (sources of the downloads from GitHub).

The [usvfs build](https://github.com/Alaxouche/modorganizer-astral-forge/tree/usvfs-astral-forge) shipped with this fork fixes five bugs reported by Illustar0, author of [Faster USVFS](https://github.com/Illustar0/usvfs): the Event handle leaked by each thread, paths through 8.3 aliases, a process ending itself, dead processes left in the process list, and `\\?\` searches. The fixes were written again from those reports; no code was copied.

Code taken from other forks and pull requests, under the same license:

- [ModOrganizer2/modorganizer#2450](https://github.com/ModOrganizer2/modorganizer/pull/2450): disabled locked plugins are not placed;
- [#2444](https://github.com/ModOrganizer2/modorganizer/pull/2444): plugin author and description decoded as UTF-8, with windows-1252 as the fallback;
- [#2288](https://github.com/ModOrganizer2/modorganizer/pull/2288): the file list of a mod pointed to destroyed objects (fixed here without the leak of the pull request);
- [#2406](https://github.com/ModOrganizer2/modorganizer/pull/2406): pending download rows guarded, downloads folder watcher debounced;
- [#2454](https://github.com/ModOrganizer2/modorganizer/pull/2454): counters that overflowed, plugin rows removed in the mod info dialog, file tree renames and deletions;
- [#2417](https://github.com/ModOrganizer2/modorganizer/pull/2417), in part: settings and icons cached for painting, cheaper conflict checks, plugin stems computed once per mod;
- the daescha fork: one change notification for a selection of mods;
- the iarna fork: size and date of symbolic links in the downloads folder;
- the mo2-modern fork: one timer for game feature updates;
- [Fluorine-Manager](https://github.com/SulfurNitride/Fluorine-Manager) by SulfurNitride: restart without `aboutToQuit`, downloads waiting for the Nexus login, paused downloads, the download list reset after a failed removal.

## Building

Build it as upstream Mod Organizer 2.5.2, with [mob](https://github.com/modorganizer2/mob) and the dependencies of the 2.5.2 release. The revision shown in the about dialog comes from a header generated at configure time.

---

The upstream README follows.

[![Build status](https://ci.appveyor.com/api/projects/status/hxenwxmpaob5xung?svg=true)](https://ci.appveyor.com/project/ModOrganizer2/modorganizer-736bd)

## Mod Organizer

Mod Organizer (MO) is a tool for managing mod collections of arbitrary size. It is specifically designed for people who like to experiment with mods and thus need an easy and reliable way to install and uninstall them.
Mod Organizer 2 is a mod manager created by Tannin to support 64-bit games like Skyrim Special Edition and Fallout 4 in addition to all the 32-bit games MO1 already supported.

Tannin discontinued the project when he was hired by the Nexus team to develop their new Vortex mod manager.
MO2 was not completed and was left with many issues. LePresidente managed to fix it to a usable state by himself after SkyrimSE came out, adding support for it, and releasing v2.0.8.
The project took up speed again after a few more coders showed up in late 2017, and a lot of progress has been made.

### Help Wanted!
Mod Organizer 2 is an open project in the hands of the community, there are problems that need to be solved and things that could be added. MO2 really needs developers and if you have the programming skills and some free time you can really improve the experience of the modding community.

To have more information, please join the open MO2 Development discord server: [Mod Organizer 2](https://discord.gg/ewUVAqyrQX)
If you want to help translate MO2 to your language you should join the discord server too and head to the #translation channel.
To setup a development environment on your machine, there is the [mob project](https://github.com/modorganizer2/mob) that handles that.
If you want to submit your code changes, please use a good formatting style like the default one in Visual Studio.

Through the work of a few people of the community MO2 has come quite far, now it needs some more of those people to go further.

### Reporting Issues:
Issues should be reported to the GitHub page or on the open discord server: [Mod Organizer 2](https://discord.gg/ewUVAqyrQX). Here is also where dev builds are tested, bugs are reported and investigated, suggestions are discussed and a lot more.

Credits to Tannin, LePresidente, Silarn, erasmux, AL12, LostDragonist, AnyOldName3, isa, Holt59 and many others for the development.

### Download Location

* on [GitHub.com](https://github.com/Modorganizer2/modorganizer/releases)
* on [NexusMods.com](https://www.nexusmods.com/skyrimspecialedition/mods/6194)

### Old Download Location

* [TanninOne/modorganizer/releases](https://github.com/TanninOne/modorganizer/releases)

### Building

Please refer to [Modorganizer2/mob](https://github.com/modorganizer2/mob) for build instructions.

### Other Repositories

MO2 consists of multiple repositories on github. The mob project will download them automatically as required. They should however also be buildable individually.
Here is a complete list:

* https://github.com/LePresidente/cpython-1
* https://github.com/ModOrganizer2/cmake_common
* https://github.com/ModOrganizer2/githubpp
* https://github.com/ModOrganizer2/modorganizer
* https://github.com/ModOrganizer2/modorganizer-archive
* https://github.com/ModOrganizer2/modorganizer-basic_games
* https://github.com/ModOrganizer2/modorganizer-bsatk
* https://github.com/ModOrganizer2/modorganizer-bsa_extractor
* https://github.com/ModOrganizer2/modorganizer-check_fnis
* https://github.com/ModOrganizer2/modorganizer-diagnose_basic
* https://github.com/ModOrganizer2/modorganizer-esptk
* https://github.com/ModOrganizer2/modorganizer-fnistool
* https://github.com/ModOrganizer2/modorganizer-helper
* https://github.com/ModOrganizer2/modorganizer-game_enderal
* https://github.com/ModOrganizer2/modorganizer-game_fallout3
* https://github.com/ModOrganizer2/modorganizer-game_fallout4
* https://github.com/ModOrganizer2/modorganizer-game_fallout4vr
* https://github.com/ModOrganizer2/modorganizer-game_falloutnv
* https://github.com/ModOrganizer2/modorganizer-game_features
* https://github.com/ModOrganizer2/modorganizer-game_gamebryo
* https://github.com/ModOrganizer2/modorganizer-game_morrowind
* https://github.com/ModOrganizer2/modorganizer-game_oblivion
* https://github.com/ModOrganizer2/modorganizer-game_skyrim
* https://github.com/ModOrganizer2/modorganizer-game_skyrimSE
* https://github.com/ModOrganizer2/modorganizer-game_skyrimVR
* https://github.com/ModOrganizer2/modorganizer-game_ttw
* https://github.com/ModOrganizer2/modorganizer-installer_bain
* https://github.com/ModOrganizer2/modorganizer-installer_wizard
* https://github.com/ModOrganizer2/modorganizer-installer_bundle
* https://github.com/ModOrganizer2/modorganizer-installer_fomod
* https://github.com/ModOrganizer2/modorganizer-installer_fomod_csharp
* https://github.com/ModOrganizer2/modorganizer-installer_manual
* https://github.com/ModOrganizer2/modorganizer-installer_ncc
* https://github.com/ModOrganizer2/modorganizer-installer_omod
* https://github.com/ModOrganizer2/modorganizer-installer_quick
* https://github.com/ModOrganizer2/modorganizer-lootcli
* https://github.com/ModOrganizer2/modorganizer-NCC
* https://github.com/ModOrganizer2/modorganizer-nxmhandler
* https://github.com/ModOrganizer2/modorganizer-plugin_python
* https://github.com/ModOrganizer2/modorganizer-preview_base
* https://github.com/ModOrganizer2/modorganizer-preview_dds
* https://github.com/ModOrganizer2/modorganizer-form43_checker
* https://github.com/ModOrganizer2/modorganizer-script_extender_plugin_checker
* https://github.com/ModOrganizer2/modorganizer-tool_configurator
* https://github.com/ModOrganizer2/modorganizer-tool_inibakery
* https://github.com/ModOrganizer2/modorganizer-uibase
* https://github.com/ModOrganizer2/usvfs

#### Unused Repositories
* https://github.com/ModOrganizer2/modorganizer-hookdll
* https://github.com/TanninOne/modorganizer-tool_nmmimport
