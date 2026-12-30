# BUILD-NOTES - Proving Ground - Skyrim AE 1.7.104.0 / SKSE 2.3.1 / Address Library format 5

Community rebuild. Not an official author build. Built on a GitHub Actions `windows-latest` runner by the
skyrim-community-rebuild-factory workflow (run 52814836230, 2026-12-30 18:39 UTC).

| Field | Value |
|---|---|
| Source | sources/proving-ground (shazarburnt, original work) |
| CommonLib | alandtse/CommonLibVR branch ng, commit `d13d10a0ccb4945870eb841bf1ad8a6cf5ed84dd` (CommonLibSSE-NG 8.0.1) via OIF 1.6.8's overlay port, patched as in ci/build-oif.ps1 |
| vcpkg | microsoft/vcpkg `2286dbe05feeedd2b5b9961eaec3479548343dc2`, triplet x64-windows-static-md (release only) |
| Build | Visual Studio 17 2022, x64, Release, /MD |
| DLL | `ProvingGround.dll` |
| DLL size | 784896 bytes |
| DLL SHA256 | `f3ce101aa1f0e41dd2b933d72449ab9f82dd5e61304a37853447e5998650858d` |
| Compiler | MSVC (Visual Studio 2022, v143) on windows-latest; see workflow log for exact `cl.exe` version |
| Smoke test | NOT TESTED by the workflow - shazarburnt must SKSE-boot to main menu + in-game check before this counts |

## Licence note

CommonLibSSE-NG relicensed to GPL-3.0-or-later (with the Modding Exception) on 2026-07-25, before format-5
support was added. Every DLL linked against it is a GPL-3.0-or-later combined work, so the matching source
(this plugin's tree as patched + the CommonLib commit above) ships next to the binary as `*-rebuild-src.zip`.
The plugin's own code keeps its upstream licence (see LICENSE in this folder).

## Caveats

- Own plugin, not a rebuild of someone else's mod.

