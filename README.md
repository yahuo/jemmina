# Jemmina

A remote desktop client for Omarchy: one keyboard-driven list of the machines
you connect to, in the desktop's own theme, language and corners.

![The list of connections](.github/assets/screenshot.png)

## Connects to

| Connects to | Through | Copied text |
| --- | --- | --- |
| A Mac | macOS Screen Sharing in High Performance mode (HEVC, with the Mac's sound), via [remmina-plugin-applehp](https://github.com/yahuo/remmina-plugin-applehp) | Both ways, and copied images too |
| A Windows PC, or any RDP server | FreeRDP 3, with H.264, sound, and a desktop that follows the window's size | Both ways |
| Any VNC server | libvncclient | Both ways; Latin-1 only when the server lacks the extended clipboard |
| Another Omarchy machine | [gliff](https://github.com/omacom/gliff), Omarchy's own remote desktop, over SSH with your keys | Both ways |

- Each connection opens in its own window; opening it again brings that
  window forward. Closing the list leaves the desktops running.
- Connections are kept in `~/.config/jemmina/connections.json`, passwords in
  the desktop's keyring. A missing password or an unknown certificate is
  asked about on the way in.
- A Mac's video is decoded on the GPU that draws the window (VA-API) and
  shown from there without a copy, in 4:4:4 where that GPU decodes it and
  4:2:0 elsewhere; where the GPU cannot, the CPU decodes it. Nothing is
  decoded while the window is minimized or out of sight.
- A Mac's sound plays through PipeWire, the pointer takes the shapes the Mac
  gives it, and files dragged onto the window are sent to the Mac, into the
  folder they are dropped on.

## Install

Add the repository to `/etc/pacman.conf` (the packages are not signed):

```
[jemmina]
SigLevel = Optional TrustAll
Server = https://github.com/yahuo/jemmina/releases/latest/download
```

Then install it; later versions come with the usual `pacman -Syu`:

```
sudo pacman -Syu jemmina
```

To build the package yourself, `packaging/PKGBUILD` builds the latest
release; `makepkg -s` installs what the build needs, Go and Rust among them:

```
git clone https://github.com/yahuo/jemmina
cd jemmina/packaging
makepkg -si
```

## A Mac's applications in the app launcher

An application of a Mac can be started from the app launcher here as if it
were installed: press `A` on a Mac in the list, type to narrow its
applications, and `Enter` writes a launcher for the one selected, under the
application's own name and icon. Starting it opens the Mac in a window of its
own, which the compositor shows under that name and icon, and has the Mac
bring the application up once its desktop is. The picture, the keys and the
sound are the Screen Sharing session's as ever, so one application at a time:
a launcher started while its Mac is open already shows that window, and brings
its application up there, as a Mac takes one High Performance session.

The Mac's display is as large as the window here, and an application that
comes up smaller than it is made to fill it, with the keys macOS has for
that (Fn Control F, from macOS 15), typed in the session. A Mac that is
locked brings the application up behind its lock; its window is filled once
the Mac is unlocked, within two minutes. A window that cannot be resized, a
calculator's, stays the size it is.

Nothing is installed on the Mac. Beside the session it is asked over `ssh`,
with what macOS brings: for its applications and an icon (each `Info.plist`,
and `sips`), and to bring one up (`open -b`). So `ssh` has to get in without
a question, or it gives up rather than ask:

- Remote Login is on at the Mac (System Settings > General > Sharing).
- A key of yours is accepted there; a password is never asked for.
- The Mac's host key is known here: `ssh` to it once by hand.

`ssh` goes to the host just as the connection names it, without the port (that
is Screen Sharing's), and as the connection's user. What `~/.ssh/config` and
`known_hosts` say of that name therefore holds: a `Host` entry for it sets the
key, the port or a jump host, and it is that name whose host key must be
known.

When `ssh` fails, the list of applications says why in `ssh`'s words. Started
from a launcher, the Mac's desktop still opens, without the application, and
the log has the reason (`journalctl --user -t jemmina`).

A launcher runs `jemmina --connect <connection id> --app <bundle id>`, so
`jemmina` has to be on the `PATH`, as it is once installed. Without `--app`
that opens any connection right away, in place of the list; the ids are in
`~/.config/jemmina/connections.json`. A launcher is two files, to delete when
it is no longer wanted:
`~/.local/share/applications/jemmina-<connection id>-<bundle id>.desktop` and
the icon of that name in `~/.local/share/applications/icons/`.

## Shortcuts

In the list:

| Key | Does |
| --- | --- |
| `Enter` | Connect |
| `N` / `E` / `D` | Add, edit, or delete (after asking) a connection |
| `A` | Put an application of the selected Mac in the app launcher |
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
- Listing or removing the launchers of a Mac's applications from the window.

## License

The source is under the MIT license. A built `jemmina` links
remmina-plugin-applehp (GPL-3.0-or-later) and libvncclient
(GPL-2.0-or-later), so a binary is distributed under the terms of the GPL.
