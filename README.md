# Warrior Within (reWW) web installer

A page that turns the player's own *Prince of Persia: Warrior Within* (original Xbox)
disc image into one zip for the Nintendo Switch SD card, in the browser. Modelled on
[nfsmw-nx-installer](https://github.com/StevensND/nfsmw-nx-installer) by StevensND.

What it does:

1. Reads the disc image (`.iso`: XISO, or a full redump image of XGD1/2/3) with a
   small XDVDFS reader (`lib/xdvdfs.js`). Nothing is uploaded.
2. Checks `default.xbe` against the supported retail build (SHA-256).
3. Writes `WarriorWithin-switch.zip` (`lib/zip.js`, stored, ZIP64 when needed):
   - `switch/reWW/WarriorWithin.nro`: the prebuilt port (`payload/`, SHA-256 checked)
   - `switch/reWW/shadercache/`: the renderer's surface shaders, already compiled for
     the Switch (`shaders.pack`). The game's own vertex shaders are not included: the
     first start prepares them from the player's own game files, once, with a progress bar
   - `switch/reWW/game/`: every file from the player's disc
4. Saves with the File System Access API (Chrome, Edge) or a service-worker
   download (`sw.js`: Firefox, Safari).

No game files are on the site or in this repository. This branch (`gh-pages`) is the site itself; the source
of the port and all credits are on the [`main`](../../tree/main) branch.

## Look

`style.css`, with the game's cover in `art/`. The cover artwork and logo are © Ubisoft Entertainment and are not covered by
this repository's licence.

## Making a release payload

```
python3 tools/make-payload.py --nro <the .nro build> --fresh <shadercache of a first run of that build> --version <v>
```

## Testing

`node tests/node-test.mjs <image.iso> <out.zip>` builds the game part of the zip
without a browser; unzip it and compare with an extracted copy of the disc.
Locally: `python3 -m http.server 8765 --bind 127.0.0.1` in this folder.
