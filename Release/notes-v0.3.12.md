# ModListInstaller v0.3.12

## Ready-To-Use Setup

Extract `ModlistInstaller-v0.3.12.zip`, keep all three Windows x64 EXEs
together, and run `modlist-packer.exe`. The ZIP contains the full installer,
patch installer, packer, README, and 7-Zip license. No separate VC++
Redistributable, 7-Zip installation, or browser runtime is needed.

Existing full and patch packages can use the matching new EXE beside their
manifest and archive volumes without repacking. Keep the entire patch package
outside the installed modlist and select the modlist root when applying it.

## Changes

- Mixed-case archive volumes are matched without changing the filenames used
  for opening and SHA-256 verification.
- Split archives can use numbering such as `.01`, `.001`, or `.0001`. Missing
  and duplicate volume numbers are still rejected.
- Long paths inside the staging folder work during native extraction and when
  scanning the staged tree before final placement.
- If Windows blocks moving a patch directory as a whole, the patch installer
  tries moving its entries individually while retaining rollback. A blocked
  child entry still stops the patch and is reported by name.

## Verification

Both installers embed source revision `d18595378fa1dc9658a0961f17a6ece38cb06308`.
Seven Windows test targets, 31 unpacking smoke cases, 15 patch-package smoke
cases, and 63 packer tests passed. The packer tests used the installers
extracted from the release ZIP and applied a generated patch to an isolated
modlist. All three shipped EXEs passed the static-runtime import check.
