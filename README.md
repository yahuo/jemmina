# Jemmina

A remote desktop client for Omarchy: one keyboard-driven list of the machines
you connect to, in the desktop's own theme, language and corners.

![The list of connections](.github/assets/screenshot.png)

Each connection opens in its own Jemmina window. Open another connection
from the list to work on both at once. Opening the same connection again
activates its window. Closing the list leaves the remote desktops running.

| Connects to | Through | Shown | Copied text |
| --- | --- | --- | --- |
| A Mac | macOS Screen Sharing in High Performance mode (HEVC), with the bridge and decoder of [remmina-plugin-applehp](https://github.com/yahuo/remmina-plugin-applehp) | In the window | Not shared |
| A Windows PC, or any RDP server | FreeRDP 3: the graphics pipeline with H.264, sound, and a desktop that follows the size of the window | In the window | Both ways |
| Any VNC server | libvncclient | In the window | Both ways; only what Latin-1 can spell when the server lacks the extended clipboard |
| Another Omarchy machine | [gliff](https://github.com/omacom/gliff), Omarchy's own remote desktop, over SSH with your keys | In the window | Both ways |

Passwords are kept in the desktop's keyring, never in the connections file
(`~/.config/jemmina/connections.json`). A server that wants a password that
isn't saved is asked for it on the way in, and so is a certificate nobody
vouches for.

## Shortcuts

| Key | Does |
| --- | --- |
| `Enter` | Connect to the selected connection |
| `N` | Add a connection |
| `E` | Edit the connection |
| `D` | Delete the connection, after asking |
| `/` | Search the connections; `Esc` gives the search up |
| `Up` `Down` `Home` `End` | Move through the list |
| `?` | Show or hide the shortcuts |
| `Q` | Quit |
| `Esc` | Cancel a connection that is still being made, or leave one that failed |
| `R` | Try a failed connection again |

While a desktop is connected, every key goes to it, the compositor's own
shortcuts included (`Super` is Command on a Mac and the Windows key on
Windows). Press **Shift+Esc** to hand shortcuts back to the local desktop (so
compositor shortcuts such as `Super+F` work again, and single keys `F`, `D`,
and `Del` trigger the bar's actions directly), and click the remote desktop or
press **Shift+Esc** again to recapture them. On keyboards with a **Right Ctrl**
(or **Right Command** on a Mac), holding it also accesses the window's own keys
directly.

| Key | Does |
| --- | --- |
| `Shift` + `Esc` | Release or capture local shortcuts |
| `Right Ctrl` + `F` | Full screen, and back |
| `Right Ctrl` + `D` | Disconnect |
| `Right Ctrl` + `Del` | Send Ctrl+Alt+Del |

The same three are in a bar that shows while the pointer rests on the top
edge of the window, where a click does what the key would.

## Install on Arch Linux

`packaging/PKGBUILD` builds the latest release into a package pacman manages;
`makepkg -s` installs what the build needs, Go and Rust among them:

```
git clone https://github.com/yahuo/jemmina
cd jemmina/packaging
makepkg -si
```

## Build

Jemmina builds the Go bridge and the decoder of remmina-plugin-applehp from a
checkout of it, beside this one by default:

```
git clone https://github.com/yahuo/remmina-plugin-applehp ../remmina-plugin-applehp
bin/build        # or: cmake -B build -DAPPLEHP_DIR=<checkout> && cmake --build build
bin/test
cmake --install build --prefix ~/.local    # puts it in the app launcher
```

It needs Qt 6 (base, declarative, svg, wayland, with their private headers),
FreeRDP 3, libvncserver (for libvncclient, and the tests' VNC server),
libsecret, FFmpeg, libva, libdrm, wayland-protocols, Go, and Rust (Cargo).

## Not built yet

- A shared clipboard with a Mac: the plugin's bridge turns the Mac's
  clipboard off and has no way to hand text in or out.
- Images and files on the shared clipboard; only text is shared.
- Ordering copies made on both sides at nearly the same moment: text copied
  here while the remote's copy is still on its way can be replaced by the
  remote's. Copying again puts it back.
- The remote pointer's shape (a text cursor, a resize arrow): the local
  arrow is shown over every desktop.
- Drawing the Mac's video straight from the GPU. The plugin's VA-API decoder
  hands out DMA-BUFs for a GL texture; here the video is decoded on the CPU.

## License

The source is under the MIT license. A built `jemmina` links
remmina-plugin-applehp (GPL-3.0-or-later) and libvncclient
(GPL-2.0-or-later), so a binary is distributed under the terms of the GPL.
