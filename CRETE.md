# Moonlight for CreteOS (branch `crete`)

This fork of [moonlight-qt](https://github.com/moonlight-stream/moonlight-qt) is the Moonlight
client built into CreteOS on Windows, as Moonlight V+ is on Android. Without `--crete-ipc` it is
upstream Moonlight, unchanged.

## CreteOS mode

CreteOS starts `Moonlight.exe stream <host> <app> … --crete-ipc <pipe>`. In this mode:

- **Hidden until the first frame.**
  - Moonlight's Qt window is never shown.
  - The SDL stream window is created hidden and DWM-cloaked (still composed, so timing is real).
  - The first rendered frame (`Pacer::renderFrame`) uncloaks it and tells CreteOS. Until then
    CreteOS's launch cover stays up.
- **No dialogs.**
  - Connection errors go to CreteOS over the channel, and the process exits.
  - "Another app is running on the PC" is reported, never answered here.
- **No pad combos.** Start+Select+L1+R1 (quit) and Select+L1+R1+X (stats) are off: CreteOS's
  game menu does both and the combos steal game input. The keyboard combos stay as an escape
  hatch.
- **Pairing is shared** with an installed official Moonlight: same settings key, same client
  identity, so no new pairing.

The protocol is newline-delimited JSON over a named pipe that CreteOS creates (see
`app/crete/creteipc.h`). The channel runs on its own thread, because `Session::exec` takes the
main thread for SDL's loop and Qt's loop stops for the whole stream.

- **Client → CreteOS:** `hello`, `stage`, `connected`, `first-frame`, `error`, `setting`,
  `ended`.
- **CreteOS → client:** `cancel`, `disconnect {quitHost}`, `set {key, value}`, `get`.

## Building

- GitHub Actions `crete-windows.yml` builds Windows x64 on every push to `crete` (Qt 6.12.1,
  `scripts/build-arch.bat`). Upstream's all-platform `build.yml` skips this branch.
- The artifact is the deploy folder (Moonlight.exe with its Qt and FFmpeg DLLs). CreteOS installs
  it to `%LOCALAPPDATA%\CreteOS\clients\moonlight\`.

## Upstream

- Based on upstream `master` at `c8b3e891` (v6.2.0 + 111).
- Check upstream monthly (CreteOS vault: `creteos-streaming-clients-monthly-upstream-check.md`).
- Keep the CreteOS changes small and marked `CreteOS mode`, so rebases stay easy.

Licence: GPL-3.0, as upstream. CreteOS is private and does not distribute this build.
