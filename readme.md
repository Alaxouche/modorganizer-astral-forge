# Mod Organizer 2.5.3 beta 12, Astral Forge Version

This is a fork of [Mod Organizer 2](https://github.com/ModOrganizer2/modorganizer) made for very large modlists. It was built and measured on a Skyrim Special Edition list of about 3,600 mods, 3,500 plugins and 400,000 files, where the official build spends seconds on the UI thread at every refresh, installation and launch. This branch is also used with a Cyberpunk 2077 list.

The fork keeps the behavior and the plugin API of the official build. Most changes make the same work faster. The rest are features and fixes listed below.

## Branches

| Branch | Base | Contents |
|---|---|---|
| `astral-forge-2.5.3` | upstream `master` at `4ba22f0d` (the code of 2.5.3 beta 12) | everything listed in this file |
| `astral-forge-2.5.2` | tag `v2.5.2` (the official 2.5.2 release) | the same changes, and more: right pane tabs (SKSE logs, Updates, Overwrite), author and bug columns, faster mod toggles and installations, lower memory use, more fixes; see the README of that branch |
| `master` | upstream `master` | unchanged |

Most of this branch is ported from the 2.5.2 branch.

## Compatibility

- The fork builds `ModOrganizer.exe` only. It replaces the exe of an official 2.5.3 beta 11 or beta 12 installation and uses the DLLs, Qt runtime and plugins of that build as they are.
- The version resource says 2.5.3 beta 12 with the prerelease flag, as the official beta does, so plugins and the update checks see the official version. The window title, the about dialog, the exe description and the first log line say "Astral Forge Version". The about dialog and the log also give the git revision of the build.
- Nothing changes in uibase or in the plugin API.
- The official usvfs works. Two launch optimizations use functions that the official usvfs does not have (`usvfsVirtualLinkDirectoryListing` and `usvfsVirtualLinkReserve`). MO2 looks them up at run time and, when they are missing, builds the VFS the official way.
- New settings are stored in `ModOrganizer.ini` under `[Settings]`: `install_mod_name`, `window_icon`, `skip_pointless_files`, `ignore_pointless_conflicts`, `pointless_patterns` and `pointless_patterns_rev`.

## Benchmark

The full benchmark of 2026-12-10 (official 2.5.2 and usvfs 0.5.6.1 against Astral Forge and usvfs forge.13, on a copy of a 3,929-mod Skyrim list) is in the [README of the 2.5.2 branch](https://github.com/Alaxouche/modorganizer-astral-forge/tree/astral-forge-2.5.2#benchmark). It was run with the 2.5.2 line, which has every change of this branch and more. The main results:

| Step | Official 2.5.2 | Astral Forge 2.5.2 |
|---|---|---|
| Startup: first refresh done | 9.2 s | 3.3 s |
| Forced refresh (F5) | 7.2 s | 1.3 s |
| Launch, VFS built: click to process start | 7.9 s | 3.8 s |
| Launch, nothing changed: click to process start | 6.5 s | 0.27 s |
| List all of `Data` through the VFS | 27.1 s | 4.2 s |
| Whole scenario | 212 s | 90 s |

## Changes

Times are from the 3,600 mod list on the 2.5.2 branch, where these changes were first made and measured.

### Startup and refresh

- **Download folder.** A refresh no longer parses every `.meta` file of the download folder. What a `.meta` file holds is kept, keyed by the write time and size the folder listing already gives. The creation times used to sort by date are kept with it.
- **Mod `meta.ini` files.** A full refresh no longer parses every `meta.ini`. What a file holds is kept for as long as its write time and size stay the same (about 1.5 s saved for 3,900 mods). QSettings stays the only reader of the file.
- **Unchanged mods.** A refresh reads again only the mods that changed. The listing of each mod folder is kept in memory in a compact form with the write time of every folder in it; when those times are the same, the folder is not listed again (NTFS and ReFS only, where adding, removing or renaming a file changes the time of its folder). The time and size of the plugins are asked again each time. A folder changed less than two seconds before it was read is not trusted. The mods whose `meta.ini` did not change are kept instead of being made again. On a copy of a list of 3,950 mods and 380,000 files, a forced refresh went from 1.8 s to 0.65 s (five refreshes each, measured with the 2.5.2 build), and the processor time of the whole session from 109 s to 69 s. Known limit: when a program rewrites a file in place, other than a plugin, the size shown for it can stay the old one until the next start.
- **First refresh.** The `.meta` and `meta.ini` files are read on `refresh_thread_count` threads instead of one at a time on the UI thread (3 to 6 s saved).
- **Startup prefetch.** While the Python plugins load, another thread reads the `meta.ini` files, the `.meta` files and the plugins, so the first refresh finds them in its caches and in the system cache. It first reads the files of the Python runtime and the `.py`, `.pyc` and `.pyd` files of the plugins, which the imports then find in memory after a cold boot. The Python plugins themselves still load one after the other on the UI thread: the interpreter has one lock, and the Qt objects they create belong to that thread, so they cannot load in parallel or later without changing `plugin_python.dll`.
- **Thread pools.** The pools polled with a 1 ms sleep, which lasts up to 15.6 ms on Windows. They now wait until a thread is freed. A refresh went from about 6.2 s to 1.5 s.
- **Small costs removed from every refresh.** The enabled archives are converted once per refresh instead of once per mod. The mod counter no longer runs the conflict check of every mod. `updateBSAList()` collects the active plugin names once instead of walking every plugin for every archive.

### Plugin list

- **Plugin headers.** A forced refresh no longer opens every plugin. What the headers hold, the blueprint flag and the form and header versions included, is kept for as long as the directory structure shows the same time for the file. ESP::File stays the only parser.
- **Forced refresh.** Each correction of the order read from disk notified the views and every `onPluginMoved` listener. bsplugins sent each move back through `setPriority()`, which made the refresh after a run take seconds. A forced refresh now reports the result once, at the end. The number of moves is logged.
- **Moves.** `setPluginPriority()` and `fixPluginRelationships()` no longer copy every plugin entry to count them, and the moved plugin is looked up in the masters instead of compared with each one.
- **Fewer refreshes.** Enabling a mod with no plugin or archive at its root no longer refreshes the plugin list.

### Launching a program

- **VFS reuse.** MO2 keeps the mapping the VFS was built from and the write time of every folder in it. When nothing changed, the VFS of the last launch is reused. When only the overwrite folder and the mappings after it gained files, as after a game, only those are linked again. Anything else rebuilds as before; the reason is logged at debug level. The folder times are checked on the refresh threads: 370 ms to 150 ms for 50,000 folders.
- **VFS updated in part.** With usvfs astral-forge.20, a change no longer rebuilds the whole VFS. When folders of some mods changed, or mods were enabled, disabled, installed or moved, only the virtual folders they have files in are worked out again, from the mods that share them, and the tree is corrected there (`usvfsVirtualRelinkDirectory`). The result is the tree a full build makes. On the 3,929 mod copy (51,800 folders), adding a file, enabling, disabling or moving a mod: 7.4-9.0 s to 0.5-1.6 s; starting MO2 after a mod changed while it was closed: 6.4 s to 0.7 s. It rebuilds as before when the change is very large (more than 500 mods or 8,000 folders), when a name is a file in one mod and a folder in another, and when programs run on the current tree, which is not changed under them. `MO2_VFS_NO_RELINK` turns it off.
- **Folder reading buffers.** Each thread that reads mod folders kept a 1 MiB buffer per level of depth for as long as MO2 runs, about 100 MB for ten threads. The buffers are 64 KiB; a folder that does not fit is read in more calls.
- **VFS from the walk.** The walk that records the folder times also lists the files, and gives these listings to usvfs (`usvfsVirtualLinkDirectoryListing`) instead of letting usvfs read every mod folder again. The walk runs on up to 8 threads. VFS build: 11.7-12.1 s to 7.9-8.3 s.
- **VFS tree size.** usvfs keeps the tree in shared memory that starts at 4 MiB and is doubled, with a full copy of the tree, each time it is full: six times for 400,000 entries. MO2 now sizes it once before linking, from the file counts of the directory structure (`usvfsVirtualLinkReserve`). The log line of the build says whether the tree was sized ahead.
- **VFS rebuilt while a program runs.** With usvfs astral-forge.14, building the VFS again to start one more program no longer empties the tree under the programs already running. A tool started meanwhile by one of them (LODGen by DynDOLOD) could find none of the mod files and the next build could hang. The new tree is linked apart and taken up by every process when the next program starts. The clear of the old tree, 4.4 s for 450,000 entries, is gone from each rebuild.
- **VFS built ahead.** With usvfs astral-forge.15, a moment after each refresh the VFS of the current profile is built on a pool thread, apart from the tree the running programs use. A launch then finds it built and only checks it (about 0.3 s). A launch that still has to build does it on a pool thread too: the status bar shows the progress instead of a window. `MO2_NO_VFS_PREBUILD` turns the build ahead off. With another usvfs, launches build as before.
- **Overwrite relinked apart.** When programs run in the VFS, the files a game added to overwrite are no longer linked into the tree they read: the VFS is rebuilt apart (ahead, see above) and they move to it when the next program starts.
- **Read ahead.** With usvfs astral-forge.16, when a program starts in the VFS and no other runs there, usvfs lists the mod files its processes open to read, in the order they first open them, each once (up to 65,536 files). When they have all ended, the list is kept in `logs\vfs-trace\<program>.txt`. The next time the same program starts, a thread reads those files in that order at a low I/O priority while it loads, so that it finds them in memory: within half the free memory (8 GiB at most), files over 64 MiB left out (archives the game reads only parts of), five minutes at most, and it stops when the program ends. The list keeps the size of each file: when they do not all fit, the largest are left out, so that the budget reaches the end of the list instead of going to the first large textures. A short run (a quit at the menu, a crash) keeps the files of the runs before after its own. It helps after a reboot or when the files have left the system cache; when they are still cached, it reads them from memory and costs little. `MO2_NO_VFS_PREFETCH` turns it off. With another usvfs, nothing is listed.
- **Run without the VFS.** A per-executable option ("Run without the VFS" in Modify Executables) links the files of the mods into the game folders with hard links before the program starts and removes them when it ends, for heavy tools (DynDOLOD, xLODGen, Synthesis) that read the disk directly then. The files the game has that a mod replaces are moved aside and come back after. A file the program wrote goes to overwrite, or to the mod chosen for its output, as with the VFS; a link it changed in place changed the mod file, as with the VFS. A file the links do not explain and that predates the run (a mod file replaced while the program ran) is never deleted: it goes to `linked-leftovers` in the instance folder. The links stay while a program the tool started still runs. Everything is noted in `linked-deployment.journal` in the instance folder before the folders change: after a crash, the next start undoes it, or waits for the program when it still runs. A second Mod Organizer cannot link into the same game folders meanwhile. The mods and the game must be on the same drive; small single files on another drive (profile files) are copied, and copied back when changed.
- **Before launching.** A program of the game folder (the game, its launchers, the script extender loader) is not started without a question when enabled plugins need a master that is missing or disabled, or when `usvfs_stats.enable` (the usvfs hook counters, which slow the game) is next to the exe.
- **VFS kept on disk.** With usvfs astral-forge.19, the VFS tree is written to `vfs-tree.bin` in the cache folder 45 s after a refresh, by a thread with the lowest disk and processor priority. The next session reads it instead of building it, once every folder it was built from is checked to be unchanged. On the same copy, the VFS is ready 0.3 s after the first refresh instead of 4.2 s; the file takes 38 MB. It is not written when less than 2 GB is free, and `MO2_NO_VFS_CACHE=1` turns it off.
- **Quiet while a program runs.** 20 s after a program starts in the VFS, if Mod Organizer is not the active window, its memory becomes the first Windows takes back and its threads run in efficiency mode. Clicking the window or the end of the program undoes it.

### Status bar and tools

- **Activity in the status bar.** A refresh, a VFS build with its progress, the links of a program run without the VFS and the number of programs running in the VFS show in the status bar. A click lists those programs with their PID.
- **Overwrite sorted by program.** Before a program starts, overwrite is listed on a pool thread; when it ends, the files it added or changed are noted as its own in `overwrite-origins.json` in the instance folder (never in overwrite). Tools > "Sort overwrite by program" lists the files of overwrite by program, with the files no run explains told by their path (DynDOLOD, TexGen, xLODGen, Nemesis, Pandora, behavior engines, Synthesis, PGPatcher, BodySlide), and moves the checked ones each to a mod, "<program> Output" by default. A new mod is enabled at the end of the list; an existing one keeps its place.
- **Download cleanup.** Tools > "Clean up downloads" lists the older versions of a Nexus file (same game, mod and file name in their `.meta`, the newest file id kept) and the files with the same content (same size, then same MD5, computed only for files of the same size). An archive a mod was installed from is listed unchecked. The checked files go to the Recycle Bin with their `.meta`.
- **VFS activity.** Tools > "VFS activity" turns the usvfs counters on or off (`usvfs_stats.enable` next to `usvfs_x64.dll`; it must not be left in a list compiled for Wabbajack) and reads what they wrote in `logs\usvfs-stats`: the time and calls of each hook, of each path, and of each mod the paths belong to, for each program that ran.

### Several Mod Organizer installations

- **One primary process per folder.** The primary process key and the VFS instance name include a hash of the folder of `ModOrganizer.exe`. Mod Organizers installed in different folders (one per game or modlist) can now run at the same time, and each receives its own `nxm` links. The VFS reuse check only counts Mod Organizers of the same folder.
- **Messages from other processes.** They are received on their own thread. When the UI thread was busy for more than 5 s, an `nxm` link was lost with "failed to receive data from secondary process".
- **`nxm` links go to the open Mod Organizer.** The Nexus download handler starts the Mod Organizer registered for the game in `nxmhandler.ini` (or `downloadhandler.ini`), which is not always the one open. When that one is started with an `nxm` link and is not already running, it passes the link to a running Mod Organizer of another folder that is registered for the same game, and closes. The download no longer lands in an instance that was not open. An official build that is open gets the link through its own exe. A Mod Organizer also puts itself first in these lists for its game when its window is used, so that the link reaches it even when the one registered first is an official build, which does not pass links on, and so that with several open the last one used gets it. The other programs (Vortex) and the other games keep their place, and nothing is written when `noregister` is set. The releases up to 2026.12.13 lack all this: with several Mod Organizers for one game, they always open the one registered first.

### Features

- **Size and Files columns.** The size of the files in the folder of each mod and their number, sortable. The refresh counts them as it reads the folders of the enabled mods; the folders of the disabled mods are read on a pool thread after it. An archive counts as one file.
- **Permanent deletion.** Removing mods or downloads asks whether to use the Recycle Bin (the default) or delete them permanently, which is much faster for large mods. The choice is asked every time. `IModList::removeMod` still uses the Recycle Bin.
- **Proposed mod name.** Settings > General > "Name proposed when installing": the mod page title (the default), the file title, or both. The name of an installed mod that a download updates still wins.
- **Window icon.** Settings > General > Window icon sets an `.ico`, `.png` or `.svg` file as the icon of every Mod Organizer window and its taskbar button, to tell installations apart. The file is copied into the instance folder as `window_icon.<ext>`. A button pinned to the taskbar shows the icon of its shortcut, not the one of the window, so the shortcut pinned for this exe gets the icon too (a `.png` or `.svg` is also written as `window_icon.taskbar.ico` for it); "Default" gives it the icon of the exe back. Instances that share one exe share its pinned button.
- **Files no game reads.** Readmes, licences, changelogs, every Markdown (`.md`) file, docs and third-party folders are left out of installations and of the conflict counts; installers that extract the files themselves (such as OMOD) have them deleted from the mod folder afterwards. Settings > General edits the patterns. From the 2.5.2 line.
- **Removing them from the installed mods.** Tools > "Remove Files No Game Reads From the Mods..." looks for them in every mod on several threads, lists them by mod and moves them to the Recycle Bin once confirmed (`meta.ini` stays, and so do mods made of such files only).
- **LOOT button.** Hidden when the game has no sort mechanism.
- **Drag and drop between windows.** Mods and downloads dragged from one Mod Organizer window to another carry their paths, not only their rows. Dropped downloads are installed one after the other in the other instance; dropped mods are copied there, with a progress window, at the drop position and with their enabled state. Mods with a name the other instance already has are skipped and listed. A drag from an official build, which only carries rows (read by the other window as its own rows, which installed the wrong file), is refused.
- **Undo moves.** Ctrl+Z, or "Undo last move" in the context menu, puts the mods of the last move made in the list (drag and drop, send to, Ctrl+Up/Down) back where they were, up to 50 moves back. Moves made by plugins are not undone; changing profile clears the moves.
- **Pause and resume all.** The download list's context menu has "Pause N Downloads" and "Resume N Paused Downloads", shown when some downloads are running or paused.
- **Collection Downloader.** A toolbar button (and File > Collection Downloader, Ctrl+Shift+C) opens a window that lists the Nexus collections of the managed game, as image cards, from the public Nexus GraphQL API: search, sort (endorsements, downloads, update, rating, date), adult filter, more cards as the list scrolls. A card opens the files of the latest revision: mod, file, version, size and a live status for each (not downloaded, asking Nexus, downloading with its progress, paused, failed, downloaded, installed), with the overall progress, speed and time left, and filters. "Download all" goes through the download manager: a premium account downloads 4 files at a time; a free account gets the page of each file in the browser, one after the other, where Nexus wants a click on "Mod Manager Download". "Install downloaded", or "Install each file once downloaded", installs them in the order of the list with the usual installers. Files from outside Nexus are listed apart. An `nxm` link of a collection (the "Download with mod manager" button of the site) opens it in that window. The mod order, installer choices and load order of the collection are not applied: they are in the collection archive, which the public API does not give.
- **Separators inside separators.** A separator can be moved into the one above it with Ctrl+Right, out of it with Ctrl+Left, by drag and drop or from its context menu, which also creates a separator inside another. The level is stored as `separatorLevel` in the `meta.ini` of the separator. `modlist.txt` does not change, so another Mod Organizer reads the same list with the separators side by side.
- **Conflict map.** Tools > "Conflict map..." lists the pairs of mods that overwrite each other, with the files of each pair, filters by name and type, and every mod that has a file. "Make this mod win" hides the file in the mods above the chosen one (`.mohidden`, as the Conflicts tab does), so the order of the mods does not change; "Show the hidden files again" undoes it. The table can be exported to CSV.
- **Export as a collection.** Tools > "Export the list as a collection..." writes a zip with a `collection.json` in the format of the Vortex collections: the mods from Nexus with their exact file, the mods from another site as links, the order of the mods as conflict rules, and the active plugins. It holds no mod files. The options chosen in installers are not in it. "Open a file..." in the Collection Downloader reads such a file. Installing it with Vortex has not been tested.
- **Home tab.** Cards with the active mods, what is left of the plugin limit, the mods behind their Nexus version, the notifications, and the free space of the drives. The folders are read on a pool thread, only when the tab is shown.
- **Archives read by several readers.** A zip of 32 MB or more, or any archive of 300 files or more of less than 1 MiB on average, is extracted by four readers of the archive at once, six for a zip on a processor of 8 threads or more. Each has a contiguous share of the files, by size and number, so that a solid archive is not decoded further than needed. With four readers, a zip of 24 files of 12 MB took 0.4 s instead of 1.3 s, and one of 4,000 small files 1.6 s instead of 3.6 s. Installers that extract silently (FOMOD) use it too. A 7z of large files is read once, as before: several readers would each decode it.
- **Backup of a replaced mod.** It is copied on a pool thread, with a progress window, instead of freezing the main window.
- **Sources of the downloads.** Tools > "Sources of the downloads..." (also in the context menu of the downloads) lists where each archive comes from according to its `.meta` file, and finds the GitHub release behind those without a source. The repository comes from a link already in the `.meta` file, from the address the browser saved with the file, from the web page of the mod installed from it, or from another download of the same mod. A release file matches by its SHA-256, or by its name and size when GitHub has no hash for it. "Search GitHub for selected" looks for the repository by the name of the file and only accepts the same SHA-256, "Set repository of selected..." takes one by hand. "Write checked .meta files" writes the `directURL` that Wabbajack downloads from; nothing is written before. Downloads from Nexus or another site are left alone.
- **New GitHub downloads.** A release file downloaded by Mod Organizer, or saved by a browser in the downloads folder, gets its source by itself (a check box of the same window turns that off). A mod installed from it gets the page of the repository as its web page when it has none. The downloads have "Visit on GitHub".
- **Updates of the mods from GitHub.** "Check for updates" also asks GitHub for the releases of the mods that come from it and not from Nexus. The release a mod was installed from is told by the `.meta` file of its archive, else by the file name and size, else by the version. A newer one shows in the mod list and its filter like an update on Nexus, and can be downloaded from the context menu of the mod. When a repository publishes several mods, only the releases with the same file count; prereleases only count for a mod installed from one. One request is used per repository, and when GitHub's limit is reached the mods left come first in the next check.
- **Download from a link.** In the context menu of the downloads: the link of a file, or the address of a GitHub repository or release, whose files are then listed. A GitHub page dropped on the window does the same.

### Fixes

- **`msvcp140_atomic_wait.dll`.** The thread pools and the VFS walk wait with `WaitOnAddress` from Windows. With `std::atomic::wait`, MO2 needed a DLL that the official build does not ship, and did not start without it.
- **Long paths.** The `longPathAware` setting of the manifest was declared in a namespace Windows does not read, so long paths were never enabled.
- **Second restart.** A restart (another instance, a setting that needs it) runs the event loop again on the same application. Qt 6 `exit()` emits `aboutToQuit`, and Qt WebEngine deletes its shared OpenGL context from that signal without creating it again, so the second restart of a session could crash. A restart no longer emits it; the real quit still does.
- **Downloads waiting for the Nexus login.** The nxm links clicked during the login are started from a copy of the list: a link added during the loop was dropped by the `clear()` after it. A link clicked twice while waiting is downloaded once.
- **Paused downloads.** The end of the network reply of a paused download is no longer checked as a failed download.
- **Plugin list after a program run.** Bethesda Plugin Manager subscribes to the next refresh again each time the plugin list is refreshed. After a run, the plugin list was refreshed from the post refresh callbacks, where a new subscription is dropped with them, and the second refresh was skipped. From the first program run on, plugins added or removed in the list (even with F5) did not show until MO2 was restarted. The second refresh is made again.
- **Virtual file tree after a toggle.** Enabling or disabling mods changes the directory structure in place; the virtual file tree given to plugins (`IOrganizer::virtualFileTree`) was only rebuilt after a full refresh, so plugins that read it saw the files of the previous state.
- **Mod state change after a removal.** A state change queued for a mod index that a removal made invalid is skipped ("invalid mod index" error).
- **Variable refresh rate.** Qt WebEngine ran Chromium with the GPU inside MO2, which can make some monitors switch their variable refresh rate mode (locked at 60 Hz) whenever MO2 is in the foreground. It now renders without the GPU. `MO2_WEB_GPU=1` gives the GPU back.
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
- **Pinned taskbar icon.** Skipped under Wine, which has no Windows taskbar shortcuts; the Linux desktop takes the window icon.
- **Same instance in Fluorine-Manager.** [Fluorine-Manager](https://github.com/SulfurNitride/Fluorine-Manager) is a native Linux port of MO2. It loads no Windows `.dll` plugin, and it replaces the Root Builder plugin with its own, which copies every `Root` folder and reads none of the plugin's settings (exclusions included). An instance used with both should be cleared with Root Builder before switching.

### Fixes from the upstream issue tracker

These bugs are reported on the [MO2 issue tracker](https://github.com/ModOrganizer2/modorganizer/issues) and are not fixed at `4ba22f0d`.

- **Nexus id of hidden mods** (#2414). An update check of a mod hidden or deleted on Nexus no longer sets its id to -1, and a 503 is no longer taken as a sign that the mod is gone.
- **Lists written on a full disk** (#1651). QSaveFile keeps the old modlist, plugin and archive lists, but the failure was silent; it is logged.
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

### Diagnostics

- Plugins that take 100 ms or more to load or initialize are logged, with their name.
- Plugin callbacks that take 100 ms or more are logged, with the plugin name.

### Environment variables

These are for testing and troubleshooting. None is needed in normal use.

| Variable | Effect |
|---|---|
| `GITHUB_TOKEN` | GitHub token, for 5,000 requests an hour instead of 60; only sent to `api.github.com` |
| `MO2_WEB_GPU=1` | let Qt WebEngine use the GPU |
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
| `MO2_NO_REFRESH_CACHE` | list every mod folder again at each refresh |
| `MO2_VERIFY_REFRESH_CACHE=1` | compare the kept listings with the folders at each refresh |
| `MO2_NO_KEPT_MODS` | make every mod again at each full refresh |
| `MO2_VERIFY_META_CACHE` | compare the cached `.meta`, `meta.ini` and plugin header data with a fresh parse |

## Credits

Mod Organizer 2 is the work of its authors and contributors; see the upstream README below. This fork is under the same license (GPL-3.0).

The permanent deletion, proposed install name and hidden LOOT button take ideas from the ModdingLinked and Senjay forks of MO2. They were written again for this fork, and no code was copied. The sources of the downloads from GitHub come from the idea of GitHub Meta for Mod Organizer 2 by CageTV, also written again.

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
- [Fluorine-Manager](https://github.com/SulfurNitride/Fluorine-Manager) by SulfurNitride: restart without `aboutToQuit`, downloads waiting for the Nexus login, paused downloads.

## Building

Build it as upstream Mod Organizer at `4ba22f0d`, with [mob](https://github.com/modorganizer2/mob) and the dependencies of that commit.

---

The upstream README follows.

## Mod Organizer

Mod Organizer (MO) is a tool for managing mod collections of arbitrary size. It is specifically designed for people who like to experiment with mods and thus need an easy and reliable way to install and uninstall them.
Mod Organizer 2 is a mod manager created by Tannin to support 64-bit games like Skyrim Special Edition and Fallout 4 in addition to all the 32-bit games MO1 already supported.

Tannin discontinued the project when he was hired by the Nexus team to develop their new Vortex mod manager.
MO2 was not completed and was left with many issues. LePresidente managed to fix it to a usable state by himself after SkyrimSE came out, adding support for it, and releasing v2.0.8.
The project took up speed again after a few more coders showed up in late 2017, and a lot of progress has been made.

### Help Wanted!
Mod Organizer 2 is an open project in the hands of the community, there are problems that need to be solved and things that could be added. MO2 really needs developers and if you have the programming skills and some free time you can really improve the experience of the modding community.

To have more information, please join the open MO2 Development Discord server: [Mod Organizer 2](https://discord.gg/ewUVAqyrQX)
If you want to help translate MO2 to your language you should join the Discord server too and head to the #translation channel.
To setup a development environment on your machine, there is the [mob project](https://github.com/modorganizer2/mob) that handles that.
If you want to submit your code changes, please use a good formatting style like the default one in Visual Studio.

Through the work of a few people of the community MO2 has come quite far, now it needs some more of those people to go further.

### Reporting Issues:
Issues should be reported to the GitHub page or on the open Discord server: [Mod Organizer 2](https://discord.gg/ewUVAqyrQX). Here is also where dev builds are tested, bugs are reported and investigated, suggestions are discussed and a lot more.

Credits to Tannin, LePresidente, Silarn, erasmux, AL12, LostDragonist, AnyOldName3, isa, Holt59, Project579, przester, Qudix, RJ, Jonathan Feenstra and many others for the development.

### Download Location

* on [GitHub.com](https://github.com/Modorganizer2/modorganizer/releases)
* on [NexusMods.com](https://www.nexusmods.com/site/mods/6)

### Old Download Location

* [TanninOne/modorganizer/releases](https://github.com/TanninOne/modorganizer/releases)

### Building

Please refer to [Modorganizer2/mob](https://github.com/modorganizer2/mob) for build instructions.

### Other Repositories

MO2 consists of multiple repositories on GitHub. The mob project will download them automatically as required. They should however also be buildable individually.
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
* https://github.com/ModOrganizer2/modorganizer-game_starfield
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
