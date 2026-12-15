# Modlist Patch Installer

`modlist-patch-installer.exe` is a separate portable Windows x64 app. Use it
for the newer layout, where `Stock Game`, `mods`, and `ModOrganizer.exe` share
the modlist root. It does not support the old MO2-inside-game layout.

## Make a Patch Package

1. Keep `modlist-patch-installer.exe` beside `modlist-packer.exe`. In the packer,
   select **Package mode > Patch** and choose the **Patch files folder**. Put
   new or replacement files directly in their modlist-relative locations, such
   as `mods\Example Mod\file.dds` or `Stock Game\Data\Patch.esp`, with no wrapper
   folder. A single archive or split volumes both work.
2. Under **Deletion paths**, paste one path per line. Keep quotes from Explorer
   if present, but remove the drive and old modlist folder prefix. For example:

   ```text
   "\mods\Some Retired Mod"
   "\Stock Game\Data\obsolete.ini"
   \oldfile.exe
   ```

   A listed directory includes its contents. Missing items are skipped.
   Leave the field blank if the patch only adds or replaces files.
3. Choose a release folder and archive name, then click **Build Patch**. Ship the
   resulting archive-named folder with `modlist-patch-installer.exe`,
   `manifest.json`, and the archive file(s). The manifest carries the deletion
   paths in `delete_paths`; no separate text file or packaging script is needed.

## Apply

Close Skyrim, MO2, and other apps that write to the modlist. Keep the patch
package outside the modlist. Confirm the modlist found through the Skyrim
registry or browse to its root. Confirming the folder or changing the mode
does not start the update.

### Automatic update (default)

Leave **Автоматически** selected and click **Обновить**.

Listed items are removed from the modlist first. Then the archive is verified
and unpacked into a private staging folder, and the files are moved into place
with replacement. Unlisted files are not removed unless they are inside an
explicitly listed directory. Leave enough space for the unpacked patch while
the moved originals are retained.

If Windows won't move a folder as one unit, the patcher can move its entries
individually into the rollback folder. It still stops before extraction if an
entry cannot be moved, reports its path, and restores originals already moved.

The log pane shows the manifest, archive volumes, free-space check, deletion
counts, and verification, extraction, replacement, and rollback stages.
After the modlist is confirmed, the installer appends a timestamped run to
`logs\modlist-patch-installer.log` next to the patch EXE. The saved log adds
the build and manifest IDs, 7-Zip timings and counters, the final result,
and any recovery path. **Открыть лог** opens the file. If the package
folder cannot be written to safely, the log goes to the user's installer
cache instead; the log pane shows its actual path.

The Russian status line shows elapsed time and counts actual replacement files,
not backup moves or directory creation. After success, **Открыть папку сборки**
opens the updated modlist and **Закрыть** exits. The time shown is for this run.

After a failure the patcher attempts to restore the originals. A successful
rollback is reported explicitly. For access errors, close the game and MO2,
check write permissions, then choose **Повторить**. When available, **Вручную**
only switches modes; it does not delete anything. **Открыть лог** shows details.

### Interrupted automatic updates

Reopen the patcher and confirm the same modlist. If `.modlist-patch` exists,
the patcher checks its recovery journal before allowing another update.
**Восстановить** is offered only when the recorded file identities and paths
can be reconciled with the files on disk. Cancelling the prompt makes no changes.

Restoration rechecks the plan, restores missing originals without overwriting
existing files, and retains the journal and staging data in a separate
`.modlist-patch-restored-<id>` folder. Confirm the modlist again before updating.
An interrupted restore can be checked again. If files were partially published,
the journal is damaged, or a path conflicts, keep the workspace and send the
log to the maintainer. Never restore old backups over a committed update.

### Manual fallback

Only use **Вручную** if automatic installation fails. Resolve any pending
recovery first. Make sure the complete archive is available and test it in
7-Zip before deleting anything. Manual mode reads the manifest and deletion
list, but does not check the archive, unpack it, or copy replacement files.

1. Check the confirmed modlist path and select **Вручную**.
2. Click **Удалить по списку**. This permanently deletes the listed files
   and directories, including their contents, without backup or rollback.
   Missing paths are skipped. If cleanup stops, already deleted items stay
   deleted. Fix the reported problem and retry cleanup before continuing.
3. After successful cleanup, use 7-Zip to extract the archive (open the
   first volume for a split archive). Copy the extracted contents into the
   folder containing `ModOrganizer.exe`, replacing matching files. Do not
   introduce another top-level folder.

The completion dialog keeps the instructions visible while **Открыть папку с архивом**
and **Открыть папку сборки** open the two folders in Explorer.

## Build and Test

From `InstallerApp`, run:

```powershell
.\scripts\build-patch-installer.ps1
.\scripts\test-patch-package.ps1
```

The patch EXE is built into `dist` without replacing the full installer.
The smoke script uses small generated directories and archives, including a
damaged copy. It never writes to the actual Skyrim installation or registry.
