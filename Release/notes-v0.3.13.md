# ModListInstaller v0.3.13

## Ready-To-Use Setup

Download and extract `ModlistInstaller-v0.3.13.zip`. Keep the three Windows
x64 executables together and run `modlist-packer.exe` to build a full or
patch package. The ZIP includes the full installer, patch installer, packer,
README, and 7-Zip license.

Existing patch packages can use the new `modlist-patch-installer.exe`
without repacking. Put it beside the manifest and archive volumes, outside
the installed modlist.

## Patch Installer

- **Automatic** is still the default. Confirming a modlist folder no longer
  starts the patch. Click Update to verify, unpack and install it with rollback.
- **Manual** is a fallback if automatic installation fails. You can switch
  modes without restarting the patcher. Confirm the selected folder and
  resolve any pending recovery before continuing.
- **Manual cleanup permanently deletes the listed files and directories.
  There is no backup or rollback.** Test the complete archive with 7-Zip
  first. The patcher checks the deletion list and file access, skips missing
  paths, and does not verify or extract the archive in this mode.
- After cleanup, extract the archive manually with 7-Zip. For a split
  archive, open the first volume. Copy the contents to the folder containing
  `ModOrganizer.exe`, replacing matching files.

## Verification

Both installers embed source revision `c4c95feb75c2d9edbd7283f6da4deea78eb0317c`.
Seven Windows test suites, 31 full-install smoke cases, 21 patch smoke
cases, and 63 packer tests passed. The packer tests used the installers
extracted from the ZIP and applied a generated patch to an isolated modlist.
All three EXEs passed the static-runtime import check.
