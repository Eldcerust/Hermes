# plasma-wayland-protocols (subset)

`fake-input.xml` and `zkde-screencast-unstable-v1.xml` from KDE's
plasma-wayland-protocols v1.23.0 (commit c5ac4db818f4a575a6ccfe0065b73ecfaba6e93e),
unchanged. Licensed LGPL-2.1-or-later (see `LGPL-2.1-or-later.txt`).

The KWin transport generates its protocol code from these files when the
system's plasma-wayland-protocols predates screencast version 6 (Ubuntu 24.04
and 26.04, for example), so every package can include the detached desktop.
A system copy at version 6 or newer is still preferred.
