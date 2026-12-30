# BUILD-NOTES - Flight Guard - Skyrim AE 1.7.104.0 / SKSE 2.3.1 / Address Library format 5

Community rebuild. Not an official author build. Built on a GitHub Actions `windows-latest` runner by the
skyrim-community-rebuild-factory workflow (run 52757334184, 2026-12-30 13:15 UTC).

| Field | Value |
|---|---|
| Source | sources/flight-guard (shazarburnt, original work) |
| CommonLib | alandtse/CommonLibVR branch ng, commit `d13d10a0ccb4945870eb841bf1ad8a6cf5ed84dd` (CommonLibSSE-NG 8.0.1) via OIF 1.6.8's overlay port, patched as in ci/build-oif.ps1 |
| vcpkg | microsoft/vcpkg `2663800717eb0c550c0ca077ef2869d7de0d0da8`, triplet x64-windows-static-md (release only) |
| Build | Visual Studio 17 2022, x64, Release, /MD |
| DLL | `FlightGuard.dll` |
| DLL size | 648192 bytes |
| DLL SHA256 | `351644064543c9a269772b605a984daffe81a1fbcde7ca5afe6739ee1d18ea44` |
| Compiler | MSVC (Visual Studio 2022, v143) on windows-latest; see workflow log for exact `cl.exe` version |
| Smoke test | NOT TESTED by the workflow - shazarburnt must SKSE-boot to main menu + in-game check before this counts |

## Licence note

CommonLibSSE-NG relicensed to GPL-3.0-or-later (with the Modding Exception) on 2026-07-25, before format-5
support was added. Every DLL linked against it is a GPL-3.0-or-later combined work, so the matching source
(this plugin's tree as patched + the CommonLib commit above) ships next to the binary as `*-rebuild-src.zip`.
The plugin's own code keeps its upstream licence (see LICENSE in this folder).

## Caveats

- Own plugin, not a rebuild of someone else's mod.

