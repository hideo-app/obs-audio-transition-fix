# Audio Transition Fix (OBS Studio plugin, Windows)

Removes the audio gap when a scene item is hidden or shown with a transition
([obs-studio#4695](https://github.com/obsproject/obs-studio/issues/4695)).

- **Hide**: without the plugin the sound stops for up to 21 ms, comes back and
  then fades out. With it, it only fades out.
- **Show**: without the plugin the sound starts at once at full volume: in OBS
  33.1 there is no fade in. With it, it fades in.

There is nothing to set up. `Tools > Fix the audio of show/hide transitions`
turns it off and on at any time, also on air.

## Install

Requirements: Windows 10 or 11, 64-bit, and **exactly OBS Studio 33.1.0**.

The plugin uses the private structures of libobs, which can change in any
release. With any other version it writes a line in the log, its item in the
Tools menu is greyed out, and it touches nothing: OBS works as without it.

Close OBS, run `audio-transition-fix-<version>-windows-x64-installer.exe` from the
Releases page, then start OBS. The installer is not signed: if SmartScreen
stops it, choose *More info > Run anyway*. To uninstall, use the Windows
*Installed apps* page.

Or by hand, with the zip:

1. Close OBS.
2. Extract `audio-transition-fix-<version>-windows-x64.zip` into
   `%ProgramData%\obs-studio\plugins`. You should end up with
   `%ProgramData%\obs-studio\plugins\audio-transition-fix\bin\64bit\audio-transition-fix.dll`.
3. Start OBS.

To uninstall a zip install, close OBS and delete the `audio-transition-fix` folder.

## How it works

The plugin replaces two functions of the scenes and of the groups, only in the
memory of the running OBS, and puts them back when it is turned off or OBS
closes.

- `audio_render`: OBS applies a hide or a show in the middle of an audio block
  (1024 samples), but its transition enters the audio tree from the next block.
  The plugin holds the change back until the end of the block. It only does so
  for a single change in the block, with its transition running; anything else
  is left to OBS.
- `enum_active_sources`, only while the audio tree is built: during a show
  transition OBS lists the source twice, in the transition and by itself, takes
  it for a source on air in two places and mixes it at full volume, out of the
  transition. The plugin lists it once.

`audio_render` also corrects the end of the transition: when the sound gets
there before the picture, as it happens at 30 fps, OBS plays the source the
transition started from for a block or more. A hidden item is heard again at
full volume; the plugin puts silence there, or the shown source.

In the audio thread there are no allocations and no log.

### To support another OBS version

Read again, in that version, the functions listed at the top of
`src/audio-hook.c`; change the version there and in `CMakeLists.txt`, build with
its headers, run all the tests. One build supports one version.

## Known limitations

- The fade starts at the next audio block, at the point where it should be by
  then: its first step is up to 21 ms of the fade. That is 7% of the level with
  the default 300 ms, 21% with 100 ms.
- A hide and a show within the same block (21 ms) are left to OBS.
- A source that is also on air elsewhere (in another visible scene, or twice in
  the same one) does not fade, as in OBS without the plugin.
- Windows only.

## Build

Requirements:

- Visual Studio 2026 (v18) with the C++ desktop workload, and CMake 4.2 or
  newer (the first one that supports it).
- OBS Studio 33.1.0 installed in `C:\Program Files\obs-studio`: the import
  libraries are generated from its DLLs.
- The [OBS Studio 33.1.0 source code](https://github.com/obsproject/obs-studio/archive/refs/tags/33.1.0.zip)
  (only the headers are used).
- From obs-deps, Qt 6
  ([windows-deps-qt6-2025-07-11-x64.zip](https://github.com/obsproject/obs-deps/releases/download/2025-07-11/windows-deps-qt6-2025-07-11-x64.zip))
  and the libraries, for `uthash.h`
  ([windows-deps-2026-10-23-x64.zip](https://github.com/obsproject/obs-deps/releases/download/2026-10-23/windows-deps-2026-10-23-x64.zip)).

Extract the archives next to this repository, with these folder names:

```
<parent folder>
|-- audio-transition-fix    this repository (any name)
|-- obs-src
|   `-- obs-studio-33.1.0   contains libobs, frontend, ...
|-- obs-deps                contains bin, include, lib, ...
`-- obs-deps-qt6            contains bin, include, lib, ...
```

To use other locations, pass `-DOBS_BIN_DIR=...`, `-DOBS_SRC_DIR=...`,
`-DOBS_DEPS_DIR=...` and `-DQT_DEPS_DIR=...` to the first command.

```
cmake -S . -B build -G "Visual Studio 18 2026" -A x64
cmake --build build --config RelWithDebInfo
cmake --build build --config RelWithDebInfo --target deploy
```

`deploy` copies the plugin to
`%ProgramData%\obs-studio\plugins\audio-transition-fix` (no admin needed).
Restart OBS after deploying. The target `package_zip` builds the
zip to install, `package_installer` also the installer (it needs
[Inno Setup 6](https://jrsoftware.org/isinfo.php)).

## Tests

```
ctest -C RelWithDebInfo --test-dir build -j 6
```

`tests/audio_obs.cpp` loads the plugin in libobs, without the OBS window, and
looks at every sample of the mix while items are hidden and shown: alone, in
groups, in nested and private scenes, in two scenes, off air, during scene
changes, very fast, removed during the transition. It needs a GPU, so GitHub
Actions only builds. Its `soak` test runs for the minutes given.

With `-DATF_BUILD_UI_TEST=ON` a second plugin is built for a portable copy of
OBS: it records a 440 Hz tone in FLAC, that `tests/check_flac.py` analyses.

## License

Copyright (c) 2026 Gabriele C.

[GNU General Public License, version 2 or later](LICENSE), as OBS Studio, whose
internal headers are used.
