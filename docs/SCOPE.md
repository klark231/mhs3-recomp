# Monster Hunter Stories 3 port: scope

| | |
|---|---|
| Program ID | `0400D1E0237CC000` (a Switch 2 title: `04…`) |
| Engine | RE Engine (`main.moduleconfig`: VIA_MODULE_* list, Wwise 2022.1, IL2CPP-style RDS "Mint") |
| ExeFS | `main` (105 MB NSO), `subsdk0`, `subsdk1` (carries NVIDIA's `dlss.nss`), `sdk`, `rtld` |
| Main build ID | `A95373DFB518A0879DBBFD34C89DF87A481706A4` |
| Graphics | NVN2 (Switch 2): the Persona 3 Reload runtime's NVN2 → Vulkan executor and Ampere shader translator |

## Where the pieces come from

1. **Persona 3 Reload port** (this repository's start): loader, NN SDK, NVN2 executor, Switch 2 shader translation,
   app, CI. Its Unreal-only parts are removed (the Unreal quality settings and `ue_cvars.cpp`). subsdk1 is NVIDIA
   NGX (DLSS through Vulkan): not loaded, `nnsdk/ngx.cpp` answers that DLSS isn't available.
2. **Monster Hunter Rise port** (klark231/mhrise-recomp), to bring over as the game needs them: RE Engine pak
   reading and mod paks (KPKA), loose PC natives, the REFramework-style Lua runtime, the MH Rise renderer fixes.

## Plan

1. Load the modules: resolve what `main`, `subsdk0`, `subsdk1` import from `sdk` and the system (first log).
2. Get to the first frame: the SDK services this game calls that P3R never did.
3. Graphics: RE Engine's NVN2 use (compute-heavy, bindless) against the executor.
4. RE Engine side from the MH Rise port: paks, mods, saves, Lua.
