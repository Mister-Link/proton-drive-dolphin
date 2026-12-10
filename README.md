# Proton Drive on Dolphin

Browse and manage your Proton Drive straight from **Dolphin**, and from any KDE app's open/save dialog, at `protondrive:/`.

It's a KIO worker, the same kind of plugin KDE uses for `sftp:/` and `smb:/`. It drives the official
[Proton Drive CLI](https://proton.me/blog/proton-drive-cli). There's no FUSE mount, so a stalled
network can't hang your session or block suspend.

> Unofficial community project. Not affiliated with or endorsed by Proton AG.

| Location | What's there |
|---|---|
| `protondrive:/my-files` | My files (read/write) |
| `protondrive:/devices` | Computers backed up by the Proton Drive desktop app |
| `protondrive:/shared-with-me` | Items others have shared with you |
| `protondrive:/shared-by-me` | Items you've shared |
| `protondrive:/trash` | Trash |

**You can:**
- browse folders
- open files (they download, then open in your usual app)
- drag and drop or copy/paste in both directions
- upload whole folders
- rename, move, copy (server-side), and create folders
- overwrite, with Dolphin's normal conflict prompts

**Delete is safe:** outside Trash, deleting moves the item to Proton Drive's trash. Deleting inside
`protondrive:/trash` is permanent.

## Read only unless you say otherwise

Opening Proton Drive in Dolphin asks how you want to open it:

> **How do you want to open Proton Drive?** [Read only] [Read and write] [Cancel]

- **Read only:** browse, open and copy files out. Every change is refused. You're asked again
  after a while (1 hour by default).
- **Read and write:** changes are allowed for a limited time (15 minutes by default), then it goes
  back to asking.
- **Cancel:** you don't enter Proton Drive.

Write access can only be granted from that dialog:
- Scripts, `kioclient` and agents have no window to show it in, so they always get read only.
- Every change is checked against the current choice at the moment it happens.
- Right-click → **Proton Drive → Change access…** asks again, e.g. to switch from read only to
  read and write.

Your Drive isn't mounted and nothing is mirrored locally, so `rm -rf` (even with `sudo`) can't
reach it.

**Settings** live inside Dolphin too, at **Proton Drive → Settings**:
- how long Read and write lasts
- how soon to ask again after Read only
- the status-bar message
- the current access (open it to choose again)

Click an option, then click the value you want.

### Optional: guard the CLI as well

The `proton-drive` CLI talks to your Drive directly, so a script calling it would bypass Dolphin.
To give it the same rule, run:

```sh
protondrive-helper install-guard     # undo with: protondrive-helper uninstall-guard
```

This puts a guard in front of `proton-drive`:
- Read-only commands (list, info, download, sharing status…) always work.
- Everything else, including abbreviations, the interactive shell and unknown commands, is
  refused unless you've chosen Read and write in Dolphin.
- Check the current state with `protondrive-helper status`.

The guard stops accidents, not someone determined: the real binary is moved to
`~/.local/lib/proton-drive/`, and anything that calls it there directly isn't checked.

**Right-click → Proton Drive** adds:
- Change Access…
- Copy Public Link (creates a viewer link if there isn't one)
- Remove Public Link
- Restore from Trash
- Leave Share
- Empty Trash (asks for confirmation first)

## Install

### 1. Install and sign in to the Proton Drive CLI

Download `proton-drive` for your platform from <https://proton.me/download/drive/cli/index.html>.
Check it against the SHA-512 checksum on that page, then put it on your `PATH`:

```sh
install -m755 proton-drive ~/.local/bin/proton-drive
proton-drive version
proton-drive auth login      # opens your browser; the session is stored in your system keyring
```

If the binary crashes with `Illegal instruction` (older CPUs without AVX2), use the
`linux-x64-baseline` build.

The plugin looks for the CLI on `PATH`, then in `~/.local/bin`, `~/bin` and `/usr/local/bin`.
To use a different location, set `PROTON_DRIVE_CLI=/path/to/proton-drive`.

### 2. Build and install the plugin

**Arch / Manjaro / EndeavourOS**

```sh
git clone https://github.com/Mister-Link/proton-drive-dolphin.git
cd proton-drive-dolphin
makepkg -si
```

To uninstall: `sudo pacman -R kio-protondrive`

**Fedora**

```sh
sudo dnf install cmake gcc-c++ extra-cmake-modules kf6-kio-devel kf6-kconfig-devel qt6-qtbase-devel python3 libnotify
git clone https://github.com/Mister-Link/proton-drive-dolphin.git && cd proton-drive-dolphin
cmake -B build -DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_BUILD_TYPE=Release
cmake --build build
sudo cmake --install build
```

**Debian / Ubuntu / KDE neon** (needs KF6, e.g. Debian 13+, Kubuntu 25.04+)

```sh
sudo apt install cmake g++ extra-cmake-modules libkf6kio-dev libkf6config-dev qt6-base-dev python3 libnotify-bin
git clone https://github.com/Mister-Link/proton-drive-dolphin.git && cd proton-drive-dolphin
cmake -B build -DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_BUILD_TYPE=Release
cmake --build build
sudo cmake --install build
```

**openSUSE**

```sh
sudo zypper install cmake gcc-c++ kf6-extra-cmake-modules kf6-kio-devel kf6-kconfig-devel qt6-base-devel python3 libnotify-tools
```

Then build with the same three `cmake` commands as Fedora.

To uninstall a CMake install: `sudo xargs rm < build/install_manifest.txt`

Optional extras for the right-click actions: `wl-clipboard` (copying links on Wayland, or `xclip`
on X11) and `zenity` or `kdialog` (confirmation dialogs).

Optionally, run `protondrive-helper install-guard` to put the CLI under the same read-only rule
(see above).

### 3. Open it

Type `protondrive:/` in Dolphin's address bar. To add it to the sidebar, right-click the
**Places** panel → **Add Entry…** and use URL `protondrive:/` with the name *Proton Drive*.
It also appears under **Network**.

You may need to open a new Dolphin window (or log out and back in) before the new right-click
menu shows up.

## How it works

```
Dolphin ──KIO──▶ kio_protondrive.so ──spawns──▶ proton-drive <cmd> --json ──▶ Proton Drive API
                  (listing cache)
```

- Each operation runs one CLI command with `--json` and parses the result.
- Folder listings are cached in the worker for 30 s, so navigating back and forth is instant.
- Nodes are addressed as `/my-files/<nodeUID>`, so the CLI can jump straight to a deep folder
  instead of walking the tree by name.
- Uploads and downloads go through a temporary local file. Uploads keep the original
  modification time.
- Duplicate names (common in Trash) are shown as `name (2)` so every entry stays unique.

Files:

| Path | Purpose |
|---|---|
| `src/protondrive.cpp` | the KIO worker |
| `src/protondrive.json` | protocol metadata |
| `data/protondrive-helper` | right-click actions, `change-access`, `status`, `install-guard` (Python) |
| `data/proton-drive-guard` | optional read-only guard in front of the CLI |
| `data/protondrive-actions.desktop` | Dolphin service menu |
| `data/protondrive.desktop` | **Network** (`remote:/`) entry |

## Limits

- **Speed:** each operation is a CLI call, roughly 1–4 s on the network. Browsing feels fine;
  copying thousands of small files is slow.
- **Upload progress:** the bar fills while Dolphin hands the data over, then waits while the
  CLI uploads.
- **Trash:** the CLI addresses trash items by name. Items with duplicate names can't be restored
  or deleted one at a time; use the Proton Drive web app for those. You can't browse inside
  trashed folders.
- **Proton Docs/Sheets** can't be downloaded through the CLI.
- **Photos and albums** aren't exposed yet.

## Development

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Debug && cmake --build build
QT_PLUGIN_PATH=$PWD/build/bin kioclient ls protondrive:/my-files   # test without installing
```

Worker debug output goes to the journal: `journalctl --user -f`.

## License

GPL-2.0-or-later. See [LICENSE](LICENSE).
