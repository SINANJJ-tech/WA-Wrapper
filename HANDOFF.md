# HANDOFF — WhatsApp Web Wrapper

Native Linux wrapper for WhatsApp Web in **one C file** (GTK 3 + WebKitGTK
4.1 + GIO/GDBus). This document captures architecture, hard-won gotchas, and
where to take it next so you don't have to rediscover anything.

## File map
| File | Role |
|---|---|
| `whatsapp-web-wrapper.c` | Everything: UI, tray, MPRIS2, persistence, policy |
| `Makefile` | pkg-config build; `install`/`uninstall` targets |
| `whatsapp-web-wrapper.desktop` | XDG desktop entry (installed by make) |
| `whatsapp-web-wrapper.svg` | App icon (green disc + speech bubble) |

## Architecture (single file, top to bottom)
1. **Config** — `WHATSAPP_URL`, `PROFILE_DIR` (`~/.local/share/...`), MPRIS
   bus name `org.mpris.MediaPlayer2.WhatsAppWebWrapper` at object path
   `/org/mpris/MediaPlayer2`.
2. **`noise_filter()` / `install_noise_filter()`** — drops only two known
   upstream warning patterns (`g_atomic_ref_count_dec`,
   `gtk_widget_get_scale_factor`); re-emits everything else.
3. **`ensure_profile_dir()`** — creates the profile dir with parents; verifies
   via `stat()`, never trusts `g_mkdir_with_parents`'s return value (see
   Gotchas). Falls back to NULL so WebKit uses XDG defaults.
4. **Tray** — icon pixbuf drawn at runtime with Cairo (`make_tray_pixbuf`),
   shown through legacy `GtkStatusIcon`; close-to-tray via `delete-event` →
   hide unless quitting for real.
5. **MPRIS2** — raw GDBus: full introspection XML string, `GetAll`/`Get`/
   `Set`(denied)/root(Raise/Quit)/Player(Play/Pause/PlayPause/Stop; Next &
   Previous are no-ops) handlers. A 2 s timer runs JS in the page to detect
   actually-playing `<audio>/<video>` and emits `PropertiesChanged`. Owning
   the bus name doubles as a single-instance lock (`WW_MULTI=1` overrides).
6. **UI** — window + header bar (back/fwd/reload/title), WebKit webview with
   persistent `WebKitWebsiteDataManager`, media-friendly settings,
   `decide-policy` sends non-WhatsApp hosts to the system browser, handles
   notification + media permission requests.

## JS injected for media keys
Top-document only: `document.querySelectorAll('audio,video')`, checked via
`evaluate_javascript(...)` → `JSCValue*` → `jsc_value_to_string()` (transfer
full — free it). Toggling calls `.play().catch(()=>{})` / `.pause()`.

## Gotchas that cost real debugging time (do not regress these)
1. **D-Bus method return**: wrapping an `a{sv}` result must be
   `g_variant_new_tuple(&dict, 1)` — NOT `g_variant_new("(@a{sv})", &dict)`.
   The `@` format takes an *open builder*; passing a finished GVariant reads
   garbage and GLib **aborts** (`SIGABRT`, "expected GVariant of type 'a{sv}'").
2. **GLib ≥ 2.90 changed `g_mkdir_with_parents`** from gboolean to gint with
   different success semantics — always verify creation with `stat()`.
3. **WebKitGTK API drift**: there is no `webkit_web_view_new(…, data_manager)`;
   build a `WebKitWebContext` via
   `webkit_web_context_new_with_website_data_manager()` and use
   `webkit_web_view_new_with_context()`. Keep manager + context referenced for
   the process lifetime (early unrefs trigger refcount warnings in some
   builds). Modern JS eval is `webkit_web_view_evaluate_javascript()` with a
   `JSCValue*` result via `..._finish()`.
4. **Don't unref WebKit objects you merely passed to constructors** without
   checking transfer-full annotations; when unsure, leak-for-process-lifetime.
5. `GtkStatusIcon` is deprecated/legacy: fine on X11 and on KDE with an
   AppIndicator host; may not appear in pure GNOME Shell (needs the
   AppIndicator extension) or other hosts without a tray spec.
6. Media control sees only the top document — WhatsApp's voice notes play
   inside iframes that the page JS can't reach, so status can say "Paused"
   during playback. A future fix could hook `load-changed`/frame targets or
   sniff audio focus via PulseAudio/PipeWire instead.

## Build & verify
```bash
make                       # zero warnings under -Wall -Wextra expected
./whatsapp-web-wrapper     # run; log should be silent after startup
# MPRIS smoke test (any session bus):
gdbus call --session --dest org.mpris.MediaPlayer2.WhatsAppWebWrapper \
  --object-path /org/mpris/MediaPlayer2 \
  --method org.freedesktop.DBus.Properties.GetAll org.mpris.MediaPlayer2.Player
```
Tested on: Arch (GLib 2.90, GTK3, WebKitGTK 4.1, KDE Plasma X11/Wayland).

## Changelog
### v2.2 — media folder in the UI
- Folder button (`folder-symbolic`) in the header bar opens a
  `GtkFileChooserDialog` (SELECT_FOLDER) showing the current target above the
  picker; on accept it runs the same `apply_media_dir()` path used by the CLI
  and persists the result.
- Persistence: GKeyFile at `~/.config/whatsapp-web-wrapper/config`, key
  `[core] media_dir`. Startup priority: **CLI flag > WW_MEDIA_DIR env >
  saved config > system default (~/Downloads)**.
- Gotcha: `apply_media_dir()` must `g_free()` the old `media_dir` before
  reassignment — the UI can change it repeatedly at runtime.

### v2.1 — calls + configurable media folder
- **Calls:** `on_permission_request()` now explicitly detects
  `WebKitUserMediaPermissionRequest` (camera/mic/screen via `is_for_audio_device`
  etc.) and grants it, logging the decision. Unhandled user-media requests are
  *denied by default* in WebKitGTK — this is what makes WhatsApp Web voice/video
  calls work. Requires a working GStreamer/PipeWire stack on the host for actual
  audio I/O (that part is not the wrapper's job).
- **Media folder:** new `--media-dir=DIR` / `-M DIR` CLI flag and `WW_MEDIA_DIR`
  env fallback, parsed in `main()` before `gtk_init`. The dir is created with
  `g_mkdir_with_parents(…, 0700)`, exported as `XDG_DOWNLOAD_DIR`, and hooked
  into `WebKitWebContext::"download-started"`: we call
  `webkit_download_set_destination()` with a de-duplicated, percent-decoded
  filename (name (1).ext, name (2).ext …) and `set_allow_overwrite(FALSE)`.
  Note: `WebKitDownload` in webkit2gtk-4.1 has **no** suggested-filename or
  finished signals — filename comes from the request URI basename only.

## Roadmap ideas
- [ ] MPRIS `Metadata` (track title from DOM chat titles) + `Position`/`Length`
- [x] ~~In-app call permission handling~~ (done in v2.1)
- [x] ~~Configurable media download folder~~ (done in v2.1)
- [ ] Global hotkey to toggle the window (e.g. via GNOME/KDE custom shortcuts
      calling `dbus-send` on a new method, or xdg-desktop-portal GlobalShortcuts)
- [ ] Badge/unread count from `document.title` → tray tooltip / `Notify` action
- [ ] Replace `GtkStatusIcon` with raw StatusNotifierItem (frees Wayland GNOME)
- [ ] PipeWire detection for truthful Playing state regardless of iframes
- [ ] `Ctrl+T/New chat`, zoom controls, custom user-agent opt-in
- [ ] Download progress → tray tooltip (WebKitDownload has no finished signal;
      poll `notify::estimated-progress` or compare received-data-length)
- [ ] CI: compile-only job in a WebKitGTK container; shellcheck not needed (C)

## Upstreaming notes
- Bus name, profile dir and desktop file id are all
  `whatsapp-web-wrapper` / `WhatsAppWebWrapper`; rename in three places if the
  project gets a different name (`MPRIS_BUS_NAME`, `PROFILE_DIR`, .desktop).
