# Building SmallCache

SmallCache is a compiled HDK plugin, and there are no prebuilt binaries. A plugin only loads in the Houdini build it was compiled against, so build it for each Houdini version you use. Each build goes into its own folder, such as `builds/houdini22.0.508`, and the package file loads the one that matches the running Houdini, so one checkout can serve several versions. SmallCache was developed and tested with Houdini 22.0.508 on Windows, including Houdini Indie.

If you'd rather have a coding agent do this, see [For agents](#for-agents) at the end, or use the prompt in the [README](README.md#build-smallcache-for-your-houdini-version).

## What you need

- **Houdini** of the version you want to use. The HDK headers and libraries are included in every installation, in `$HFS/toolkit`.
- **Visual Studio 2022 or newer** with the **Desktop development with C++** workload, including the **MSVC v143** x64 build tools. The Community edition works. Houdini 22.0 is built with v143. For other versions, check the HDK documentation for the compiler that version expects.
- **CMake 3.21 or newer**. The one bundled with Visual Studio works.
- **Git**, and an internet connection for the first configure, which downloads [LLNL ZFP 1.0.1](https://github.com/LLNL/zfp/releases/tag/1.0.1).

Everything else (OpenVDB, oneTBB, and C-Blosc with LZ4 and Zstandard) comes from your Houdini installation.

## Steps

Run these in PowerShell. A **Developer PowerShell for Visual Studio** makes sure `cmake` is on your `PATH`.

1. Get the source:

   ```powershell
   git clone https://github.com/handcraftedcc/FastVDB.git SmallCache
   cd SmallCache
   ```

2. Point `$hfs` at the Houdini installation you want to build for:

   ```powershell
   $hfs = 'C:/Program Files/Side Effects Software/Houdini 22.0.508'
   ```

3. Configure and build:

   ```powershell
   cmake -S . -B build -A x64 -T v143 "-DHoudini_DIR=$hfs/toolkit/cmake"
   cmake --build build --config Release
   ```

   The build writes the plugin to `builds/houdini<version>/dso/SmallCache.dll`, for example `builds/houdini22.0.508/dso/SmallCache.dll`, and the command-line tool to `build/Release/smallcache.exe`.

4. Try it in Houdini without installing anything. `HOUDINI_PACKAGE_DIR` makes Houdini read `SmallCache.json` from the repository:

   ```powershell
   $env:HOUDINI_PACKAGE_DIR = (Get-Location).Path.Replace('\', '/')
   & "$hfs/bin/houdini.exe"
   ```

   Use `houdinicore.exe` or `houdinifx.exe` instead if that's what you normally run. **SmallCache VDB** and **SmallCache Geo** appear in the SOP Tab menu.

## Install it permanently

Create a package file in the `packages` folder of your Houdini preferences, for example `Documents/houdini22.0/packages/SmallCache.json`. It only needs to point at your repository, using forward slashes:

```json
{
    "package_path": "C:/path/to/SmallCache"
}
```

Houdini then reads the repository's own [`SmallCache.json`](SmallCache.json). That file adds the repository, which holds `scripts/python/smallcache_jobs.py` for **Save in Background**, and `builds/houdini$HOUDINI_VERSION`, the build for the Houdini version that is starting. Put the same small file in the `packages` folder of each Houdini version you build for. A version without a build simply doesn't show the SmallCache nodes.

## Build notes

- **Several Houdini versions.** Repeat steps 2 and 3 with a separate build folder for each version, because CMake remembers which Houdini a build folder was configured for. For example, use `-B build-21.0.671` in both commands for Houdini 21.0.671. Each version's plugin goes into its own `builds/houdini<version>` folder.
- **Rebuild after updating Houdini.** A plugin built for one Houdini build may warn or fail to load in another, even within the same major version.
- **Close Houdini before rebuilding.** Windows locks `SmallCache.dll` while Houdini has it loaded, and the link step fails. Builds for other Houdini versions aren't affected.
- **Offline builds:** download and extract ZFP 1.0.1 yourself, then add `-DFETCHCONTENT_SOURCE_DIR_SMALLCACHE_ZFP=<path-to-zfp-1.0.1>` to the configure command.
- **Linux and macOS** aren't tested. The CMake project uses Houdini's own `houdini_configure_target`, so the same steps may work with the compiler that Houdini version expects, producing `SmallCache.so` or `.dylib` in the same `builds` folder.
- **Standalone build:** configure with `-DSMALLCACHE_HOUDINI=OFF` and provide OpenVDB, oneTBB, and C-Blosc yourself. This builds the libraries and the VDB command-line tool. Geo encoding, decoding, and benchmarking need the Houdini build, and only Geo cache inspection works without it.

## For agents

This section is for a coding agent that a user has asked to build and install SmallCache. The goal is a working plugin for one Houdini version, installed as a Houdini package, without changes to the source code.

1. **Get the source.** Clone `https://github.com/handcraftedcc/FastVDB.git` unless the current folder is already a checkout. Work from the repository root.
2. **Choose the Houdini version.** Look for installations (on Windows, under `C:/Program Files/Side Effects Software`). If there is more than one, ask the user which to build for.
3. **Check the tools.** Confirm the compiler that version expects (MSVC v143 x64 for Houdini 22.0 on Windows) and CMake 3.21 or newer. If anything is missing, tell the user what to install. Don't install software yourself.
4. **Build.** Follow [Steps](#steps) 2 and 3 in Release. If `build` already exists for a different Houdini version (check `Houdini_DIR` in `build/CMakeCache.txt`), use a build folder named after the version instead, as described under [Several Houdini versions](#build-notes). If Houdini is running, ask the user to close it first, because it locks `SmallCache.dll`. Don't end Houdini processes yourself.
5. **Install.** Write the `package_path` file described in [Install it permanently](#install-it-permanently) into the `packages` folder of the user's preferences for that Houdini version, with the absolute repository path in forward slashes. Don't edit the repository's own `SmallCache.json`. Show the user the file and its location before writing it, and don't overwrite an existing file without asking.
6. **Verify.** Run that version's `hython` and check that the SOP node types `smallcache_vdb` and `smallcache_geo` exist:

   ```python
   import hou
   types = hou.sopNodeTypeCategory().nodeTypes()
   print("smallcache_vdb" in types, "smallcache_geo" in types)
   ```

7. **If the build fails,** don't edit the source code. Show the user the first compiler or CMake error and what you think causes it.

When you finish, report the Houdini version you built for, the paths of the plugin and the package file, and whether the check in step 6 printed `True True`. `hou.sopNodeTypeCategory().nodeTypes()["smallcache_geo"].sourcePath()` shows which plugin file Houdini loaded.
