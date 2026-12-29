# Jemmina

A remote desktop client for Omarchy: one keyboard-driven list of the machines
you connect to, in the desktop's own theme, language and corners.

![The list of connections](.github/assets/screenshot.png)

## Connects to

| Connects to | Through | Copied text |
| --- | --- | --- |
| A Mac | macOS Screen Sharing in High Performance mode (HEVC, with the Mac's sound), via [remmina-plugin-applehp](https://github.com/yahuo/remmina-plugin-applehp) | Both ways, and copied images too |
| A Windows PC, a Linux desktop with GNOME Remote Desktop, or any RDP server | FreeRDP 3, with H.264, sound, and a desktop that follows the window's size | Both ways |
| Any VNC server | libvncclient | Both ways; Latin-1 only when the server lacks the extended clipboard |
| Another Omarchy machine | [gliff](https://github.com/omacom/gliff), Omarchy's own remote desktop, over SSH with your keys | Both ways |

- Each connection opens in its own window; opening it again brings that
  window forward. Closing the list leaves the desktops running.
- Connections are kept in `~/.config/jemmina/connections.json`, passwords in
  the desktop's keyring. A missing password or an unknown certificate is
  asked about on the way in.
- GNOME Remote Desktop has a name and password of its own, set on the Linux
  machine; the account's login password works only if it was set to the same.
- A Mac's video is decoded on the GPU that draws the window (VA-API) and
  shown from there without a copy, in 4:4:4 where that GPU decodes it and
  4:2:0 elsewhere; where the GPU cannot, the CPU decodes it. Nothing is
  decoded while the window is minimized or out of sight.
- A Mac's sound plays through PipeWire, the pointer takes the shapes the Mac
  gives it, and files dragged onto the window are sent to the Mac, into the
  folder they are dropped on.

## Install

Add the r12a repository to `/etc/pacman.conf` (the packages are not signed):

```
[r12a]
SigLevel = Optional TrustAll
Server = https://github.com/ssdev-labs/homebrew-tap/releases/download/pacman
```

If you added the older `[jemmina]` repository, replace it with this one.

Then bring the system up to date, which also fetches the new repository's
list, and install it:

```
omarchy update
omarchy pkg add jemmina
```

Later versions come with `omarchy update`. Omarchy turns a direct
`pacman -Syu` down; on plain Arch, `sudo pacman -Syu jemmina` does both.

To build the package yourself, `packaging/PKGBUILD` builds the latest
release; `makepkg -s` installs what the build needs, Go and Rust among them:

```
git clone https://github.com/yahuo/jemmina
cd jemmina/packaging
makepkg -si
```

## Shortcuts

In the list:

| Key | Does |
| --- | --- |
| `Enter` | Connect |
| `N` / `E` / `D` | Add, edit, or delete (after asking) a connection |
| `/` | Search; `Esc` gives the search up |
| `Up` `Down` `Home` `End` | Move through the list |
| `?` | Show or hide the shortcuts |
| `Q` | Quit |

While connecting, `Esc` cancels; after a failure, `R` tries again and `Esc`
goes back.

While a desktop is connected, every key goes to it, compositor shortcuts
included (`Super` is Command on a Mac and the Windows key on Windows). The
window's own keys are held behind **Right Ctrl** (**Right Command** on a Mac
keyboard):

| Key | Does |
| --- | --- |
| `Shift` + `Esc` | Release shortcuts to the local desktop, or capture them again |
| `Right Ctrl` + `F` | Full screen, and back |
| `Right Ctrl` + `D` | Disconnect |
| `Right Ctrl` + `Del` | Send Ctrl+Alt+Del (not to a Mac) |

With shortcuts released, `F`, `D` and `Del` work on their own; clicking the
desktop captures them again. The same actions are in a bar along the top edge
of the window.

## Build for development

Jemmina builds the bridge and decoder of remmina-plugin-applehp from a
checkout beside this one by default:

```
git clone https://github.com/yahuo/remmina-plugin-applehp ../remmina-plugin-applehp
bin/build        # or: cmake -B build -DAPPLEHP_DIR=<checkout> && cmake --build build
bin/test
```

It needs Qt 6 (base, declarative, svg, wayland, with private headers),
FreeRDP 3, libvncserver, libsecret, FFmpeg, libva, libdrm, EGL, PipeWire,
wayland-protocols, Go, and Rust.

## Not built yet

- Images on the shared clipboard of anything but a Mac, and files on any.
- The remote pointer's shape of anything but a Mac; the local arrow is shown
  over those desktops.
- Dragging files out of a Mac, or onto anything but a Mac. How a transfer
  went is only in the log.

## License

The source is under the MIT license. A built `jemmina` links
remmina-plugin-applehp (GPL-3.0-or-later) and libvncclient
(GPL-2.0-or-later), so a binary is distributed under the terms of the GPL.
