# ModListInstaller

Native Windows tools for building and installing local Skyrim modlist release packages.

## Ready Binaries

The checked-in executables below are the `v0.3.13` build.

```text
InstallerApp/dist/modlist-installer.exe
InstallerApp/dist/modlist-patch-installer.exe
PackerApp/dist/modlist-packer.exe
```

`modlist-installer.exe` is self-contained. Ship it beside `manifest.json` and the archive parts, inside a folder named after the archive.

`modlist-packer.exe` is portable from `PackerApp/dist`. Keep the matching full or patch installer beside it. The packer creates `<selected release parent>/<archive name>` and copies the correct installer there.

The [patch installer](InstallerApp/PATCHER.md) is a separate executable for
updating the newer modlist layout. In **Patch** mode, paste plain-text deletion
paths into the packer; it stores them in the package manifest. The patcher
defaults to automatic updates. If an automatic update fails, manual mode can
permanently remove the listed items without extracting the archive or keeping
a backup. Test the archive in 7-Zip before using manual mode.

## Release Package

Ready-to-use versioned release archives are written to:

```text
Release/ModlistInstaller-v0.3.13.zip
```

Download [v0.3.13](https://github.com/wallhead/ModListInstaller/releases/tag/v0.3.13), extract the ZIP, and run `modlist-packer.exe` inside its folder. The archive includes both the full installer and the patch installer, plus a README and the 7-Zip license. Keep all three EXEs together so the packer can select the installer for either package mode. No separate VC++ Redistributable, browser runtime, or external UI files are needed. Published older ZIPs retain their original layout; current releases use the flat layout below.

## Installer Runtime Layout

```text
MyPack/
  modlist-installer.exe
  manifest.json
  MyPack.7z.001
  MyPack.7z.002
```

The installer reads `manifest.json` and archive parts beside its executable. UI text, theme, 7-Zip components, and the license are embedded. On startup it creates `logs\modlist-installer.log` beside the executable. Extraction diagnostics are also saved in `logs`; Open Log opens the main log. Extracted tools remain in `%LOCALAPPDATA%\ModlistInstaller\<package key>`. Older `data\package\manifest.json` and `data\downloads` packages remain supported when no flat manifest exists.

## Current Installer Features

- Native C++20 Win32 executable.
- Native Direct2D/DirectWrite interface with crisp hardware-accelerated rendering.
- No WebView2, Edge, Electron, .NET, dev server, or remote UI assets.
- Embedded CSS theme variables control colors, typography, spacing, and core dimensions.
- Embedded JSON strings control the visible labels, buttons, dialogs, and primary messages.
- Single-screen installer UI with install root, final archive-named path, progress, status, and log output.
- One-read asynchronous SHA256 validation/extraction for chunked packer manifests: a background reader verifies blocks before an embedded 7-Zip SDK decoder can consume them.
- Legacy manifests retain the separate full SHA256 pass and command-line 7-Zip extraction path.
- Archive discovery beside the executable, using the archive filename from `manifest.json`.
- UTF-8 manifest paths support non-English archive names across Windows display languages and code pages.
- Split 7z and ZIP archives support mixed filename casing and consistently numbered volumes such as `.01`, `.001`, or `.0001`.
- Before extraction, archive entry names are checked against the final install path. If every complete path fits within 240 UTF-16 code units, extraction goes directly into `<install root>\<archive_name>` and skips the final move.
- Longer paths or unavailable archive metadata use the short `<drive>:\Unpacking` staging folder on the install volume. Extraction into staging and final placement both support extended Windows paths.
- Unpacked payload size recorded in new manifests for accurate free-space checks.
- Same-volume installs reserve extraction space once; cross-volume installs also check the destination for the full payload.
- Cleanup of installer-owned staging leftovers or an existing final install requires confirmation. Unowned staging, redirected folders and changed folder identities are refused.
- Before installation, the installer uses the Windows Documents known folder and ensures `My Games\Skyrim Special Edition` and `My Games\Fallout4` exist.
- Live validation, extraction, and install progress with status text.
- Same-drive installs use move/cut semantics automatically when possible.
- Staged installs remove the empty `<drive>:\Unpacking` folder when possible. If only locked empty directories remain, the installer logs a warning and keeps the ownership record for later cleanup. Direct installs leave the unused staging folder untouched.
- Embedded 7-Zip command-line and SDK components are cached in Local AppData when needed.
- Cached tools are compared byte-for-byte with their embedded originals before reuse.
- Progress updates are rate-limited to keep the native interface responsive; long paths are handled correctly by access checks.
- Successful installation reaches 100% before the themed completion dialog appears. Popup backgrounds and text remain readable without a GPU render target, and late progress messages cannot restore a stale percentage.
- A `logs` folder is created beside the executable on startup for the main log and extraction diagnostics.

## Quick Use

Use Relative paths when packing. Absolute paths (`-spf` and `-spf2`) are rejected because they cannot be installed safely. The installer also refuses to overlap its own package folder; choose a different installation root when the generated final folder would be the downloaded package itself.

1. Keep the packer and installer executables together.
2. In the packer, select the source folder, release parent, and archive name.
3. Build the package and distribute the generated `<archive name>` folder.
4. Run its `modlist-installer.exe` and select an install root.
5. Press `Install`. The final folder is `<install root>\<archive_name>`; the installer chooses direct extraction or `<drive>:\Unpacking` after checking the archive paths.

If the final `<install root>\<archive_name>` contains files, the installer asks before clearing it. For staged installs it offers to clear only leftovers it can identify as belonging to that package; direct installs leave the unused `<drive>:\Unpacking` folder alone. The packer builds a replacement before publishing it, preserves the existing package on build failure, and rejects overlapping source and release folders.

## Build

Requirements:

- Windows
- Visual Studio C++ build tools
- xmake

Build and refresh `InstallerApp/dist/modlist-installer.exe`:

```powershell
cd InstallerApp
.\scripts\build-release.ps1
```

The release script builds with xmake, embeds the theme and text catalogue, runs tests, and copies the self-contained executable into `dist`. No browser runtime is downloaded or bundled.

## Change Installer Theme And Text

Edit the source stylesheet:

```text
InstallerApp/ui/style.css
```

To change visible text, edit `InstallerApp\ui\strings.json`. Keep placeholder names such as `{path}` unchanged. Both source files are embedded when building the installer; external CSS and JSON files are no longer read or distributed.

For a release build, run:

```powershell
cd InstallerApp
.\scripts\build-release.ps1
```

The native renderer reads supported `:root` variables from its embedded stylesheet. It supports the palette variables plus `--font-family`, `--font-size`, `--header-height`, `--footer-height`, `--control-height`, `--corner-radius`, `--content-padding`, and `--label-width`. Arbitrary browser selectors and animations are intentionally ignored. Rebuild after editing either source asset.

## 7-Zip

This project uses 7-Zip components under the GNU LGPL and BSD 3-clause licenses. The embedded license is written to the Local AppData tools cache at runtime. Source and project information are available from [7-zip.org](https://www.7-zip.org/).

## Repository Layout

```text
InstallerApp/
  dist/       ready self-contained installer exe
  resources/ Windows icon and embedded 7-Zip resource
  scripts/   build and dependency restore helpers
  src/       C++ installer source
  tests/     core tests
  ui/        editable CSS variables for the native Direct2D theme
  xmake.lua  primary build
PackerApp/
  dist/      ready modlist packer exe
  scripts/   build helper
  src/       native packer GUI and manifest writer
  xmake.lua  packer build
```
