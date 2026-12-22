<p align="center"><img src="docs/icon.png" width="128" alt=""></p>

# Monster Hunter Stories 3 port (Android)

By **[klark231](https://github.com/klark231)**.

A native Android port of the Nintendo Switch 2 version of **Monster Hunter Stories 3**, from **your own copy** of the
game. The game's own ARM64 code runs directly on the device's CPU, while this project reimplements the parts of the
console it talks to (the NN SDK, NVN2 graphics on Vulkan, audio, input, file system). It starts from the runtime of my
Persona 3 Reload port (the Switch 2 pieces: NVN2 and Ampere shaders) and will take the RE Engine pieces from my
Monster Hunter Rise port ([klark231/mhrise-recomp](https://github.com/klark231/mhrise-recomp)).

> **Free, unofficial fan project.** Not affiliated with, endorsed or sponsored by the console maker or CAPCOM.
> All trademarks belong to their owners. This repository contains **no game code and no game assets**. To use it you
> need a copy of the game that you bought, with its files extracted on your own console.

## Status

**Version 0.0 — not playable.** The runtime is Persona 3 Reload's with the game identity changed (program ID
`0400D1E0237CC000`, main build `A95373DF`); its Unreal-only settings are removed, and DLSS (NVIDIA NGX,
subsdk1) is answered as unavailable. Still to come: the imports this game's modules need, the RE Engine side
(pak loading, mods, REFramework Lua from the MH Rise port) and whatever its renderer asks of NVN2.

## What you need

- The game's **ExeFS** (`main`, `main.npdm`, `subsdk0`, `subsdk1`, `sdk`), program ID `0400D1E0237CC000`.
- The game's **RomFS** (the folder with `re_chunk_000.pak` in it), with the update applied if there is one.

Pick both on the start screen; the app finds them in the folder you choose.

## Reporting a problem

Settings → Debug → Bug report makes `mhs3-report.zip` (log, settings and the shader cache list). Send that.

## Building

Pushes to `main` and `test` are built by GitHub Actions (`.github/workflows/build.yml`), signed with the
`RELEASE_KEYSTORE_B64` and `RELEASE_KS_PASS` secrets. Locally: `bash tools/setup.sh` then `bash tools/build_apk.sh`.

## License

See [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
