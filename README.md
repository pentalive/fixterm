# fixterm

A fixed 80x25 terminal for Linux whose text grows with the window. Easy on old eyes.

Make the window bigger and the letters get bigger. The number of columns and rows never changes, so full-screen programs keep their layout.

## Features

- Fixed grid, 80x25 by default, any size from 20x5 to 400x200
- Two scaling modes: letterbox or fill the window
- Menu bar and right-click menu
- Mouse selection, copy and paste
- 5,000 lines of scrollback
- "Open File Manager Here"
- View settings are remembered

## Requirements

On Debian:

    sudo apt install build-essential pkg-config libsdl2-dev libfreetype-dev \
        libfontconfig-dev libvterm-dev fonts-hack fonts-dejavu-core

## Build and install

    make
    make install-user     # for you only, with icon and menu entry

`install-user` puts the program in `~/.local/bin`.

To install for all users:

    sudo make install

## Usage

    fixterm [--size=COLSxROWS] [-f font] [-m letterbox|fill] [-e command [args...]]

| Option   | Meaning |
|----------|---------|
| `--size` | Grid size, such as `--size=132x43` |
| `-f`     | Font family name or path to a `.ttf` file |
| `-m`     | Scaling mode for this run |
| `-e`     | Run a command instead of your shell (must be last) |

## Keys

| Keys | Action |
|------|--------|
| Shift+PageUp / PageDown | Scroll back and forward |
| Ctrl+Shift+C | Copy selection, or the whole screen |
| Ctrl+Shift+A | Copy everything, including scrollback |
| Ctrl+Shift+V | Paste |
| Ctrl+Shift+F | Switch between letterbox and fill |
| Ctrl+Shift+M | Show or hide the menu bar |
| Ctrl+Shift+Q | Quit |

## Settings

Saved in `~/.config/fixterm/config` (or under `$XDG_CONFIG_HOME` if set).

## License

GPLv3 or later  see the LICENSE file.


# fixterm
