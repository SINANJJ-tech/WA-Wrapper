# WhatsApp Web Wrapper

A small, dependency-light native Linux wrapper for WhatsApp Web — a single
C file using **GTK 3 + WebKitGTK 4.1**. No Electron, no Node.js.

## Features
- Persistent profile (`~/.local/share/whatsapp-web-wrapper`) — stays logged in
- Header bar with Back / Forward / Reload and live page-title sync
- Opens external links (wa.me, api.whatsapp.com …) in the system browser
- Notification & media permission requests handled natively
- **In-app voice & video calls** — camera/microphone (`getUserMedia`/WebRTC)
  permission requests are recognised and granted, so WhatsApp Web calling works
- **Configurable saved-media folder** — pick it live with the 📁 button in the
  header bar (saved to `~/.config/whatsapp-web-wrapper/config`), or override
  per-run with `--media-dir=DIR` / `WW_MEDIA_DIR`. All downloads land there
  with automatic `(1)`, `(2)` de-duplication
- **System tray icon** (drawn at runtime with Cairo, no image assets needed) —
  close-to-tray, click to toggle, right-click menu
- **MPRIS2 over D-Bus** — keyboard media keys work; playback status reflects
  the page's actual `<audio>/<video>` elements; Play/Pause really controls them
- Single-instance via the MPRIS bus name (`WW_MULTI=1` overrides)

## Build
```bash
make            # or: make clean && make
sudo make install PREFIX=/usr    # system-wide (optional)
make install PREFIX=$HOME/.local # per-user  (installs .desktop + icon too)
```
Requires `pkg-config gtk+-3.0 webkit2gtk-4.1` and a C compiler.

## Run / test the media interface
```bash
./whatsapp-web-wrapper                          # downloads go to ~/Downloads
./whatsapp-web-wrapper --media-dir=~/Pictures/WhatsApp   # override for this run
WW_MEDIA_DIR=~/Vault/wa-media ./whatsapp-web-wrapper     # override via env
# or click the 📁 folder button in the header bar to choose permanently
gdbus call --session --dest org.mpris.MediaPlayer2.WhatsAppWebWrapper \
  --object-path /org/mpris/MediaPlayer2 \
  --method org.freedesktop.DBus.Properties.GetAll org.mpris.MediaPlayer2.Player
```

## Known limitations
- Media-key control inspects the top document only; media inside WhatsApp's
  iframes may not be visible to it (status can read "Paused" during a note).
- Tray icon uses `GtkStatusIcon`, which needs a StatusNotifier/AppIndicator
  host on Wayland shells.

See **HANDOFF.md** for architecture notes and development context.

## License
MIT — see LICENSE.
# WA-Wrapper
