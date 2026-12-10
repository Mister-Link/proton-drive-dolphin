# kio-protondrive

Browse Proton Drive in Dolphin and in any KDE file dialog at `protondrive:/`. It's a KIO worker
that drives the official [`proton-drive` CLI](https://proton.me/download/drive/cli/index.html).

| Path | What |
|---|---|
| `protondrive:/my-files` | My files (read/write) |
| `protondrive:/devices` | Computers backed up by the desktop app |
| `protondrive:/shared-with-me` | Shared with you |
| `protondrive:/shared-by-me` | Items you've shared |
| `protondrive:/trash` | Trash. Deleting here is permanent |

- Delete anywhere else moves the item to Proton Drive's trash, so it can be restored.
- Right-click → **Proton Drive** offers Copy/Remove Public Link, Restore from Trash, Leave Share
  and Empty Trash (`protondrive-helper`).
- Sign in once with `proton-drive auth login`, or with Drive Desk.

## Build / install

    makepkg -si          # or: cmake -B build -DCMAKE_INSTALL_PREFIX=/usr && cmake --build build && sudo cmake --install build

To test without installing, run `QT_PLUGIN_PATH=$PWD/build/bin kioclient ls protondrive:/my-files`.

## Limits

- Every operation is a CLI call (about 2–4 s on the network). Listings are cached per worker for 30 s.
- Uploads show progress while KIO hands over the data, then wait while the CLI uploads.
- The CLI addresses trash items by name, so trash entries with duplicate names (shown as `name (2)`)
  can't be restored or deleted individually.
- Proton Docs/Sheets can't be downloaded through the CLI.
