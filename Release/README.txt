ModListInstaller v0.3.13

Extract the whole ZIP and keep all three EXEs together. Run modlist-packer.exe
to create <selected release parent>\<archive name>.
Use Relative paths. Full-path 7-Zip switches (-spf and -spf2) are not supported.

Full packages contain:
- modlist-installer.exe
- manifest.json
- archive parts

These files are all placed directly in the archive-named folder. The theme,
text, 7-Zip tools, and license are embedded in the installer. On startup, a logs
folder with modlist-installer.log is created beside the executable. Extracted
tools are stored under %LOCALAPPDATA%\ModlistInstaller\<package key>.
None of the executables requires a separate VC++ Redistributable, installed 7-Zip,
WebView2, Edge, .NET, or internet access.
Archive names and manifest file paths are UTF-8, including non-English names.
Split volumes can differ in capitalization and use consistent numbering such
as .01, .001, or .0001. All volumes remain subject to SHA-256 verification.
Cached extraction tools are verified against their embedded originals before use.
Successful installation shows 100% and a themed completion message. Popup text
and backgrounds do not require a GPU render target.

For a slow install, share logs\modlist-installer.log. The INSTALL_PERF rows
record the source revision, manifest SHA-256, archive bytes, phase times, and
extraction counters. Include both the slow and fast runs when comparing speed.
An existing package can use this installer without repacking.

Patch packages contain modlist-patch-installer.exe, manifest.json, and archive
parts. In the packer, select Patch mode and use modlist-relative paths for both
replacement files and the deletion list. Use the patch installer only on the
newer layout where Stock Game, mods, and ModOrganizer.exe share the same root.
Keep the patch package outside that root. Confirm the detected modlist or select
it manually. Confirming the folder does not start the patch. Leave automatic
mode selected and click Update to verify, unpack and apply the patch.
Patch runs write modlist-patch-installer.log in the logs folder or in the
installer cache if the package folder is not writable.

Use manual mode only if automatic installation fails. Resolve any pending
recovery and test the complete archive with 7-Zip first. The manual delete
button permanently removes the listed paths and their contents. There is no
backup or rollback. The patcher does not verify or extract the archive in
this mode. After successful cleanup, extract the archive with 7-Zip (open
the first volume for a split archive). Copy its contents into the folder
containing ModOrganizer.exe, replacing matching files.

The final folder is <selected install root>\<archive_name>. Before extraction,
the installer checks all archive entry paths. If every full destination path
fits within 240 UTF-16 code units, it extracts directly into the final folder.
Otherwise, or when archive metadata cannot be inspected, it uses the install
drive's short Unpacking path and then moves the files into the final folder.
Long paths are supported inside both folders.
Staged installs remove the empty Unpacking folder when possible. If only locked
empty directories remain, the installer logs a warning and keeps its ownership
record for later cleanup. Direct installs leave the unused folder untouched.
The installer refuses to clear staging leftovers it cannot identify as its own.
Do not choose a final install folder that overlaps the downloaded package itself;
choose another installation root or move the package elsewhere first.

If the final <selected install root>\<archive_name> folder is not empty, the
installer asks for confirmation before permanently deleting everything inside
that folder and starting installation again.

The packer builds and verifies replacements before publishing them, so a failed
build does not remove the previous package. Rebuilding an existing package
requires enough free space to hold the replacement while the original is intact.
If the release path is too long, choose a shorter release parent or archive name.

When installation starts, the installer finds the Windows Documents known
folder and creates these folders if they are missing:
- My Games\Skyrim Special Edition
- My Games\Fallout4
